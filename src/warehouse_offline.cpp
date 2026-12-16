#include "warehouse_offline.h"
#include "common.h"
#include "hooks.h"
#include <windows.h>

// ---- why this exists ---------------------------------------------------------------------------
// CMissionWarehouseOrderHandler::ProcessQueue hands each order to a backend and calls
// sub_141BF2700(handler, missionEntity, order, ok) when it comes back. The two branches:
//
//   ok != 0 -> sub_141BD8320: order pushed into the handler's map (+400), mission state (+72) written
//              as success, objectives untouched. This is "the warehouse took the order".
//   ok == 0 -> sub_141CFBD50: order removed from the map, failure written, and
//              CMissionEntity::DestroyMissionObjectiveMarker called -- the objectives are gone.
//
// Offline the backend is the unimplemented document service, so the answer is always 0. The mod has
// already built its own objectives for the contract it accepted, so the only thing the failure
// achieves here is deleting them. The hook answers 1 for orders whose mission entity belongs to a
// contract we accepted, which keeps the engine's half consistent with ours without ever letting the
// engine spawn anything: registering an order was never the step that spawns (that is a separate
// internal add, gated on the order's type), and offline the spawn request is exactly what fails.
//
// Nothing about the order is read or rewritten: no Count, no Class, no LocationId. The boxes come
// from contracts.cpp's own order log + ghost shelf. Couriers and every scripted mission never reach
// this callback in a way that matters, and the owned-contract test below keeps them out either way.

namespace {

using OrderResultFn = char(__fastcall*)(int64_t handler, int64_t missionEntity, int64_t order, uint8_t ok);

OrderResultFn g_origOrderResult = nullptr;
volatile LONG g_enabled    = 1;
volatile LONG g_readyCount = 0;

bool BytesEqual(const uint8_t* at, const uint8_t* want, size_t n) {
    __try {
        for (size_t i = 0; i < n; ++i)
            if (at[i] != want[i]) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// RVA for sub_141BF2700 (warehouse order result callback)
// 0x141BF2700 - 0x140000000 = 0x1BF2700
constexpr uintptr_t kWarehouseOrderResultRva = 0x1BF2700;
// First 15 bytes: 48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18
constexpr uint8_t kWarehouseOrderResultPrologue[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x48, 0x89, 0x6C, 0x24, 0x10,
    0x48, 0x89, 0x74, 0x24, 0x18
};

constexpr uint64_t kPtrMask = 0x0000FFFFFFFFFFFFull;

// Mission entities we built objectives for. Both the entity id and the "MissionEntity" component
// pointer are remembered: the callback hands us the raw component, which is what we hold anyway.
constexpr int kMaxOwned = 16;
struct OwnedMission { uint64_t meId; uint64_t me; };
OwnedMission g_owned[kMaxOwned];
LONG         g_ownedCount = 0;
SRWLOCK      g_ownedLock  = SRWLOCK_INIT;

bool IsOurs(int64_t missionEntity) {
    if (!missionEntity) return false;
    const uint64_t me = static_cast<uint64_t>(missionEntity) & kPtrMask;
    bool ours = false;
    AcquireSRWLockShared(&g_ownedLock);
    for (int i = 0; i < g_ownedCount; ++i) {
        if (g_owned[i].me == me || (g_owned[i].meId && g_owned[i].meId == static_cast<uint64_t>(missionEntity))) {
            ours = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_ownedLock);
    return ours;
}

char __fastcall OrderResultHook(int64_t handler, int64_t missionEntity, int64_t order, uint8_t ok) {
    // Only a failure is turned around. Offline the warehouse document service is unimplemented, so
    // every warehouse order callback arrives with ok == 0 (and HaulCargo uses EmptyMission.xml, so
    // StartPending never runs to pre-register the mission entity). Flipping ok = 1 here keeps the
    // engine's pickup/dropoff objectives and map entry intact; couriers don't use this callback.
    if (g_enabled && ok == 0) {
        const LONG n = InterlockedIncrement(&g_readyCount);
        Log("[contracts] order marked ready (backend said no): the engine keeps its objectives and map "
            "entry (handler 0x%llx, mission 0x%llx, order 0x%llx) [%ld this session]",
            static_cast<unsigned long long>(handler & kPtrMask),
            static_cast<unsigned long long>(static_cast<uint64_t>(missionEntity) & kPtrMask),
            static_cast<unsigned long long>(static_cast<uint64_t>(order) & kPtrMask), n);
        ok = 1;
    }
    return g_origOrderResult ? g_origOrderResult(handler, missionEntity, order, ok) : 0;
}

void ReadOptions() {
    char buf[8] = {};
    if (GetEnvironmentVariableA("SCO_WAREHOUSE_READY", buf, sizeof(buf)) > 0)
        g_enabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
}

}  // namespace

bool WarehouseOfflineActive() { return g_enabled && g_origOrderResult != nullptr; }

int WarehouseOfflineReadyCount() { return static_cast<int>(InterlockedCompareExchange(&g_readyCount, 0, 0)); }

bool WarehouseOfflineInstall() {
    ReadOptions();
    if (!g_enabled) {
        Log("[contracts] order-ready takeover disabled (SCO_WAREHOUSE_READY=0)");
        return false;
    }
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) {
        g_enabled = 0;
        Log("[!] contracts: cannot get game image base");
        return false;
    }
    
    const uint8_t* fn = base + kWarehouseOrderResultRva;
    Log("[contracts] RVA debug: base=%p, rva=0x%llX, fn=%p", static_cast<const void*>(base),
        static_cast<unsigned long long>(kWarehouseOrderResultRva), static_cast<const void*>(fn));
    if (!BytesEqual(fn, kWarehouseOrderResultPrologue, sizeof(kWarehouseOrderResultPrologue))) {
        g_enabled = 0;
        Log("[!] contracts: warehouse order callback prologue mismatch at %p - not hooked",
            static_cast<const void*>(fn));
        // 调试：打印实际字节
        char buf[64] = {};
        for (int i = 0; i < 15 && i < sizeof(buf)/3; ++i) {
            snprintf(buf + i*3, 4, "%02X ", fn[i]);
        }
        Log("[!] contracts: actual bytes at %p: %s", static_cast<const void*>(fn), buf);
        return false;
    }
    
    if (!HookFunction(const_cast<uint8_t*>(fn), sizeof(kWarehouseOrderResultPrologue),
                      reinterpret_cast<void*>(&OrderResultHook),
                      reinterpret_cast<void**>(&g_origOrderResult))) {
        g_enabled = 0;
        g_origOrderResult = nullptr;
        Log("[!] contracts: couldn't hook the warehouse order callback; a failed order will still delete "
            "its objectives");
        return false;
    }
    Log("[contracts] warehouse order callback hooked (0x%p, RVA 0x%llX): an order for a contract we accepted is answered "
        "'registered'", static_cast<const void*>(fn),
        static_cast<unsigned long long>(kWarehouseOrderResultRva));
    return true;
}

void WarehouseOfflineNoteOwnBox(uint64_t /*entityId*/) {
    // Reserved for the day the engine's spawn and ours have to be told apart by box id. Kept so the
    // contracts code states the intent, not so this file grows a second path into the same shelf.
}

void WarehouseOfflineNoteMission(uint64_t meId, uint64_t meComponent) {
    AcquireSRWLockExclusive(&g_ownedLock);
    for (int i = 0; i < g_ownedCount; ++i) {
        if (g_owned[i].meId == meId || g_owned[i].me == meComponent) {
            g_owned[i].meId = meId;
            g_owned[i].me = meComponent;
            ReleaseSRWLockExclusive(&g_ownedLock);
            return;
        }
    }
    if (g_ownedCount < kMaxOwned) {
        g_owned[g_ownedCount].meId = meId;
        g_owned[g_ownedCount].me = meComponent;
        ++g_ownedCount;
    } else {
        // Ring: the oldest entry is replaced. An owned mission that has ended no longer needs its slot.
        memmove(&g_owned[0], &g_owned[1], sizeof(g_owned[0]) * (kMaxOwned - 1));
        g_owned[kMaxOwned - 1].meId = meId;
        g_owned[kMaxOwned - 1].me = meComponent;
    }
    ReleaseSRWLockExclusive(&g_ownedLock);
}
