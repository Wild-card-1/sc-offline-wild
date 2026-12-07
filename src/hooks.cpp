#include "hooks.h"
#include "hangar_manager.h"
#include "inventory_filter_dispatch.h"
#ifndef SCO_ASOP_HOST_COMPOSITION
#include "fleet.h"
#endif
#include "patches.h"
#include "teleport.h"
#include "sco/hook.h"
#include "sco/signatures.h"
#include "sco/game/asop.h"
#include "sco/game/offline.h"
#include <initializer_list>
#include <nmmintrin.h>
#include <share.h>

bool            g_hooksInstalled = false;

// Every detour goes through sco-core's one patcher (sco/hook.h): caves near the target, the relay
// and trampoline, and a registry that refuses a second detour on one function.
static bool Detour(uint8_t* target, size_t stolen, void* detour, void** original, DWORD& err) {
    const sco::hook::Error e = sco::hook::InstallDetour(target, stolen, detour, original);
    if (e == sco::hook::Error::None) return true;
    err = e == sco::hook::Error::Protect ? sco::hook::LastOsError() : 0;
    Log("[!] detour at 0x%p: %s", static_cast<void*>(target), sco::hook::ErrorName(e));
    return false;
}

using ValidateFilterFn     = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using ValidateProjectionFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
static ValidateFilterFn     g_origValidateFilter     = nullptr;
static ValidateProjectionFn g_origValidateProjection = nullptr;

static const char* ArenaString(uintptr_t tagged) {
    const uintptr_t s = tagged & ~uintptr_t(3);
    if (!s) return "";
    return *reinterpret_cast<const size_t*>(s + 24) > 15 ? *reinterpret_cast<const char* const*>(s)
                                                          : reinterpret_cast<const char*>(s);
}

static void DescribeFilter(uintptr_t filter, char* out, size_t n) {
    __try {
        const int type = *reinterpret_cast<const int*>(filter + 28);
        const uintptr_t payload = *reinterpret_cast<const uintptr_t*>(filter + 16);
        if (type == 3 && payload) {
            const int count = Rd<int>(payload + 24);
            const uintptr_t rep = Rd<uintptr_t>(payload + 32);
            char kinds[64] = "";
            size_t k = 0;
            for (int i = 0; i < count && i < 8 && rep; ++i)
                k += snprintf(kinds + k, sizeof(kinds) - k, "%s%d", i ? "," : "", Rd<int>(Rd<uintptr_t>(rep + 8 + 8 * i) + 28));
            snprintf(out, n, "type=3 property='%.80s' op=%d values=%d kinds=[%s]",
                     ArenaString(Rd<uintptr_t>(payload + 40)), Rd<int>(payload + 48), count, kinds);
        }
        else if (type == 5 && payload)
            snprintf(out, n, "type=5 property='%.80s' bit=%d", ArenaString(*reinterpret_cast<const uintptr_t*>(payload + 16)),
                     *reinterpret_cast<const int*>(payload + 24));
        else if (type == 2 && payload)
            snprintf(out, n, "type=2 value='%.80s' kind=%d", ArenaString(*reinterpret_cast<const uintptr_t*>(payload + 16)),
                     *reinterpret_cast<const int*>(payload + 36));
        else
            snprintf(out, n, "type=%d payload=0x%llx", type, static_cast<unsigned long long>(payload));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        snprintf(out, n, "<unreadable filter 0x%llx>", static_cast<unsigned long long>(filter));
    }
}

static uint32_t Crc32c(const char* s) {
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; ++s) c = _mm_crc32_u8(c, static_cast<uint8_t>(*s));
    return ~c;
}

static bool PropertyRegistered(uintptr_t self, uint32_t key) {
    const uintptr_t head = Rd<uintptr_t>(self + 0x440);
    int guard = 0;
    for (uintptr_t node = Rd<uintptr_t>(head); node && node != head && guard < 4000; node = Rd<uintptr_t>(node), ++guard)
        if (Rd<uint32_t>(node + 16) == key) return true;
    return false;
}

static const char* UnregisteredFilterProperty(uintptr_t self, uintptr_t filter) {
    __try {
        const int type = Rd<int>(filter + 28);
        const uintptr_t payload = Rd<uintptr_t>(filter + 16);
        if (!payload || (type != 3 && type != 5)) return nullptr;
        const char* name = ArenaString(Rd<uintptr_t>(payload + (type == 3 ? 40 : 16)));
        if (!name[0] || PropertyRegistered(self, Crc32c(name))) return nullptr;
        return name;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static uint64_t __fastcall Hook_ValidateFilter(uintptr_t self, uintptr_t parent, uintptr_t state, uintptr_t filter,
                                               uintptr_t a5, uintptr_t a6, uintptr_t a7, uintptr_t a8) {
    return sc_offline::inventory_filter::Dispatch(g_origValidateFilter,
        [](uint64_t r, uintptr_t self, uintptr_t parent, uintptr_t filter) -> uint64_t {
        if (r == 1 && parent != 0) {
            if (const char* prop = UnregisteredFilterProperty(self, filter)) {
                static volatile LONG reported = 0;
                if (InterlockedIncrement(&reported) <= 20)
                    Log("[inv] dropping filter on property '%.80s' (not indexed offline)", prop);
                return 4;
            }
        }
        char desc[256];
        DescribeFilter(filter, desc, sizeof(desc));
        Log("[inv] filter REJECTED (result %llu, parent 0x%llx): %s", static_cast<unsigned long long>(r),
            static_cast<unsigned long long>(parent), desc);
        return r;
    }, self, parent, state, filter, a5, a6, a7, a8);
}

static uint64_t __fastcall Hook_ValidateProjection(uintptr_t self, uintptr_t state, uintptr_t projection, uintptr_t a4) {
    const uint64_t r = g_origValidateProjection(self, state, projection, a4);
    if (r != 0) Log("[inv] projection REJECTED (result %llu, projection 0x%llx)", static_cast<unsigned long long>(r),
                    static_cast<unsigned long long>(projection));
    return r;
}

// ---- location inventory injection ------------------------------------------------------------
// IDA 4.10.201.48085: sub_140DEA560 / RVA 0xDEA560, ten-byte prologue, signature
//   char __fastcall AddCreateInventories(this, configRange{begin,end}, char a3, __int64 a4, char a5)
// Configs are 48 bytes and are consumed synchronously inside the callee (every field is read from
// the array in place; the range pointers are never retained), so a temporary stack array is safe.
//    +0  QWORD ownerGEID   +8  DWORD type (3 Location / 4 PlayerInventory / 7 PersonalEntityInventory)
//   +16  QWORD id (locationId for type 3; the engine writes it zero-extended from a 32-bit value)
//   +24  QWORD ownerId (IsValidOwner requires +0 == +24 != 0 for every type but 7)
//   +32  DWORD / +36 DWORD  (read only when +40 == 1)
//   +40  BYTE branch flag (0 = plain container, 1 = escrow, anything else = "Unhandled Inventory Type")
// The callee validates EVERY config before creating anything and returns 0 on the first failure,
// so a rejected injected config aborts the whole batch (including the player's own type=4) - the
// hook therefore replays the untouched range whenever the injected call reports failure.
using AddCreateInventoriesFn = char(__fastcall*)(uintptr_t, uintptr_t*, char, uint64_t, char);
static AddCreateInventoriesFn g_origAddCreateInventories = nullptr;

static constexpr uint64_t kLocationInventoryId = 1105811199ull;  // Stanton2_Orison (hard-coded: one id per location)
static constexpr int      kInvCfgSize          = 48;
static constexpr int      kInvCfgMax           = 64;

static char __fastcall Hook_AddCreateInventories(uintptr_t self, uintptr_t* range, char a3, uint64_t a4, char a5) {
    __try {
        const uintptr_t begin = range[0];
        const uintptr_t end   = range[1];

        // Log the range BEFORE any early return: an empty range (count 0) and an oversized batch
        // both leave early, and without a line up here "never called", "called empty" and "called
        // with 200 configs" are indistinguishable in the log.
        static volatile LONG calls = 0;
        const LONG callNo = InterlockedIncrement(&calls);
        const long rawCount = end >= begin ? static_cast<long>((end - begin) / kInvCfgSize) : -1;
        if (callNo <= 32)
            Log("[inv][loc] call #%ld: range 0x%llx..0x%llx count=%ld", static_cast<long>(callNo),
                static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), rawCount);

        if (!begin || end < begin) return g_origAddCreateInventories(self, range, a3, a4, a5);
        const int count = static_cast<int>((end - begin) / kInvCfgSize);
        if (count <= 0 || count >= kInvCfgMax) return g_origAddCreateInventories(self, range, a3, a4, a5);

        if (callNo <= 16) {
            char cfgDesc[256] = "";
            size_t off = 0;
            for (int i = 0; i < count && i < 8 && off < 200; ++i) {
                const uintptr_t cfg = begin + static_cast<uintptr_t>(kInvCfgSize) * i;
                const uint64_t q0  = Rd<uint64_t>(cfg + 0);
                const uint64_t q24 = Rd<uint64_t>(cfg + 24);
                off += snprintf(cfgDesc + off, sizeof(cfgDesc) - off, "%st=%d owner=0x%llx id=%llu ownEq=%d",
                                i ? "; " : "", Rd<int>(cfg + 8), static_cast<unsigned long long>(q0),
                                static_cast<unsigned long long>(Rd<uint64_t>(cfg + 16)), q0 == q24 ? 1 : 0);
            }
            Log("[inv][loc]   cfg: %d config(s) [%s%s]", count, cfgDesc, count > 8 ? " ..." : "");
        }

        // Owner comes from the player's own type=4 config, never from a constant; a batch that
        // already carries a type=3 config is left alone (idempotent within one batch).
        uint64_t owner = 0;
        bool hasLocation = false;
        for (int i = 0; i < count; ++i) {
            const uintptr_t cfg = begin + static_cast<uintptr_t>(kInvCfgSize) * i;
            const int type = Rd<int>(cfg + 8);
            if (type == 3) hasLocation = true;
            if (type == 4 && owner == 0) {
                const uint64_t q0  = Rd<uint64_t>(cfg + 0);
                const uint64_t q24 = Rd<uint64_t>(cfg + 24);
                if (q0 && q0 == q24) owner = q0;
            }
        }
        if (!owner || hasLocation) {
            static volatile LONG skips = 0;
            if (InterlockedIncrement(&skips) <= 6)
                Log("[inv][loc] skipped: %s (owner=0x%llx)",
                    hasLocation ? "batch already carries a type=3 config" : "no usable type=4 config",
                    static_cast<unsigned long long>(owner));
            return g_origAddCreateInventories(self, range, a3, a4, a5);
        }

        alignas(16) uint8_t buf[kInvCfgSize * kInvCfgMax];
        memcpy(buf, reinterpret_cast<const void*>(begin), static_cast<size_t>(count) * kInvCfgSize);
        uint8_t* extra = buf + static_cast<size_t>(count) * kInvCfgSize;
        memset(extra, 0, kInvCfgSize);
        *reinterpret_cast<uint64_t*>(extra + 0)  = owner;                  // +0  ownerGEID
        *reinterpret_cast<int*>(extra + 8)       = 3;                      // +8  Location
        *reinterpret_cast<uint64_t*>(extra + 16) = kLocationInventoryId;   // +16 locationId (QWORD)
        *reinterpret_cast<uint64_t*>(extra + 24) = owner;                  // +24 ownerId == +0
        extra[40] = 0;                                                     // +40 plain container

        uintptr_t injected[2] = {
            reinterpret_cast<uintptr_t>(buf),
            reinterpret_cast<uintptr_t>(buf) + static_cast<size_t>(count + 1) * kInvCfgSize,
        };
        static volatile LONG reports = 0;
        const char r = g_origAddCreateInventories(self, injected, a3, a4, a5);
        if (r != 0) {
            if (InterlockedIncrement(&reports) <= 6)
                Log("[inv][loc] injected type=3 Location id=%llu owner=0x%llx into %d config(s): created",
                    static_cast<unsigned long long>(kLocationInventoryId),
                    static_cast<unsigned long long>(owner), count);
            return r;
        }
        // Return 0 means the callee created nothing at all (it aborts on the first bad config),
        // so replaying the original range is safe and keeps the player's own inventory alive.
        if (InterlockedIncrement(&reports) <= 6)
            Log("[!][inv][loc] injected type=3 rejected, whole batch aborted; replaying original %d config(s)",
                count);
        return g_origAddCreateInventories(self, range, a3, a4, a5);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static volatile LONG faults = 0;
        if (InterlockedIncrement(&faults) <= 4)
            Log("[!][inv][loc] config range faulted; forwarding untouched");
        return g_origAddCreateInventories(self, range, a3, a4, a5);
    }
}

void InstallInventoryLocationInject() {
    static bool installed = false;
    if (installed) return;
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] inv/loc inject: no game image base"); return; }
    uint8_t* target = base + 0xDEA560;
    static const uint8_t kPrologue[] = { 0x44, 0x88, 0x44, 0x24, 0x18, 0x48, 0x89, 0x4C, 0x24, 0x08 };
    if (memcmp(target, kPrologue, sizeof(kPrologue)) != 0) {
        Log("[!] inv/loc inject: prologue mismatch at 0x%p - not installed", static_cast<void*>(target));
        return;
    }
    if (!HookFunction(target, sizeof(kPrologue), reinterpret_cast<void*>(&Hook_AddCreateInventories),
                      reinterpret_cast<void**>(&g_origAddCreateInventories))) {
        Log("[!] inv/loc inject: detour install failed at 0x%p", static_cast<void*>(target));
        return;
    }
    installed = true;
    Log("[+] inventory location inject installed at 0x%p (RVA 0xDEA560, locationId=%llu)",
        static_cast<void*>(target), static_cast<unsigned long long>(kLocationInventoryId));
}

#ifndef SCO_ASOP_HOST_COMPOSITION
using InstanceGroupQueryFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t*);
static InstanceGroupQueryFn g_origInstanceGroupQuery = nullptr;
static uintptr_t*           g_servicesManager = nullptr;

// elevator.instance_group_query checks the services manager load (+0x5B) and its hub call (+0x99).
static bool PrepareInstanceGroupQuery(uint8_t*) {
    g_servicesManager = reinterpret_cast<uintptr_t*>(sco::Sig("elevator.services_manager"));
    return true;
}

static void __fastcall Hook_InstanceGroupQuery(uintptr_t self, uintptr_t key, uintptr_t* out) {
    uintptr_t hub = 0;
    __try {
        const uintptr_t mgr = *g_servicesManager;
        if (mgr) hub = reinterpret_cast<uintptr_t(__fastcall*)(uintptr_t)>(Rd<uintptr_t>(Rd<uintptr_t>(mgr) + sco::game::offline::kServicesHubSlot))(mgr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hub = 0;
    }
    if (hub) { g_origInstanceGroupQuery(self, key, out); return; }
    out[1] = out[0];
    static volatile LONG reported = 0;
    if (InterlockedIncrement(&reported) <= 5)
        Log("[fix] hangar instance-group lookup skipped: server services hub unavailable offline (prevented crash)");
}

using EntitlementsResultFn = void(__fastcall*)(uintptr_t, uintptr_t);
using RetrieveVehicleFn    = void(__fastcall*)(uintptr_t, uintptr_t);
static EntitlementsResultFn g_origEntitlementsResult = nullptr;
static RetrieveVehicleFn    g_origRetrieveVehicle = nullptr;
static void __fastcall Hook_EntitlementsResult(uintptr_t self, uintptr_t result);
static void __fastcall Hook_RetrieveVehicle(uintptr_t asop, uintptr_t slot);
static bool PrepareRetrieveVehicle(uint8_t* target);

#else
using StrCtorFn = void*(__fastcall*)(void*, const char*);
using StrDtorFn = void(__fastcall*)(void*);
static StrCtorFn g_strCtor = nullptr;
static StrDtorFn g_strDtor = nullptr;
bool MakeCryString(void* out, const char* text) {
    if (!g_strCtor) return false;
    g_strCtor(out, text); return true;
}
void FreeCryString(void* value) { if (g_strDtor) g_strDtor(value); }
#endif

// Each target is a sco-core signature row (sco/game/offline.h; the retrieve hook's is the ASOP row
// asop.fleet_retrieve); a hook is installed only when its capability is ready.
struct HookSpec {
    const char*   name;
    const char*   row;
    const char*   cap;
    size_t      stolen;
    void*       detour;
    void**      original;
    bool      (*prepare)(uint8_t* target);
};

static const HookSpec kHooks[] = {
    { "inventory filter validator", "inventory.validate_filter", "inventory.filter_validator",
      5, reinterpret_cast<void*>(&Hook_ValidateFilter), reinterpret_cast<void**>(&g_origValidateFilter), nullptr },
    { "inventory projection validator", "inventory.validate_projection", "inventory.projection_validator",
      5, reinterpret_cast<void*>(&Hook_ValidateProjection), reinterpret_cast<void**>(&g_origValidateProjection), nullptr },
#ifndef SCO_ASOP_HOST_COMPOSITION
    { "hangar elevator crash guard", "elevator.instance_group_query", "elevator.crash_guard",
      5, reinterpret_cast<void*>(&Hook_InstanceGroupQuery), reinterpret_cast<void**>(&g_origInstanceGroupQuery),
      &PrepareInstanceGroupQuery },
    { "fleet manager ship list (offline)", "fleet.entitlements_result", "fleet.ship_list",
      5, reinterpret_cast<void*>(&Hook_EntitlementsResult), reinterpret_cast<void**>(&g_origEntitlementsResult),
      nullptr },
    { "fleet manager retrieve -> spaceport ATC", "asop.fleet_retrieve", "fleet.retrieve_atc",
      5, reinterpret_cast<void*>(&Hook_RetrieveVehicle), reinterpret_cast<void**>(&g_origRetrieveVehicle),
      &PrepareRetrieveVehicle },
#endif
};
static PatchStatus g_hookStatus[sizeof(kHooks) / sizeof(kHooks[0])];

void InstallHooks() {
#ifdef SCO_ASOP_HOST_COMPOSITION
    // Retained legacy contracts/missions use string constructors, NOT fleet hooks.
    g_strCtor = reinterpret_cast<StrCtorFn>(sco::Sig("fleet.string_ctor"));
    g_strDtor = reinterpret_cast<StrDtorFn>(sco::Sig("fleet.string_dtor"));
#endif
    for (size_t i = 0; i < sizeof(kHooks) / sizeof(kHooks[0]); ++i) {
        const HookSpec& h = kHooks[i];
        PatchStatus& st = g_hookStatus[i];
        st.expected = 1;
        if (!OfflineCapReady(h.cap)) { st.result = PatchResult::NotFound; continue; }
        uint8_t* target = sco::Sig(h.row);
        st.sites = 1;
        if (h.prepare && !h.prepare(target)) { st.result = PatchResult::NotFound; continue; }
        if (!Detour(target, h.stolen, h.detour, h.original, st.err)) { st.result = PatchResult::ProtectFailed; continue; }
        st.result = PatchResult::Applied;
        st.at = target;
        g_hooksInstalled = true;
    }
}

void LogHooks() {
    for (size_t i = 0; i < sizeof(kHooks) / sizeof(kHooks[0]); ++i)
        LogOfflinePatch(kHooks[i].name, g_hookStatus[i], kHooks[i].cap);
}

bool HookFunction(uint8_t* target, size_t stolen, void* detour, void** original) {
    DWORD err = 0;
    if (!target || !Detour(target, stolen, detour, original, err)) return false;
    g_hooksInstalled = true;
    return true;
}

// Memory near .text (within rel32 reach of the code that points at it), from sco-core's caves.
uint8_t* NearData(size_t n) {
    return g_text.base ? sco::hook::AllocateNear(g_text.base, n) : nullptr;
}

#ifndef SCO_ASOP_HOST_COMPOSITION
constexpr size_t   kEntitlementSize = 0x150;
// The fleet ships' entitlement URN: urn:sc:platform:entitlement:uuid:<id>. CSCURN bytes +0x00
// namespace (6 platform; 0x11 = none), +0x01 type (0x16 entitlement; 0x1E = none), +0x08 kind
// (3 uuid; 5 = none), +0x20 the id's variant (2 = a 16-byte id at +0x10). The game reads a URN with
// any "none" byte as unset (0x441F50 on 4.10.196), and the terminal then offers no Deliver, Retrieve
// or Claim on the row; 0x1E11 / kind 5, used before, is exactly the list builder's unset URN.
constexpr uint16_t kUrnType = 0x1606;
constexpr uint8_t  kUrnKindUuid = 3;
constexpr uint8_t  kUrnIdGuid = 2;
constexpr uint64_t kShipUrnMarker = 0x53434F4600000000ull;
constexpr size_t   kSlotUrn = 0x1698;
constexpr size_t   kAsopAtcId = sco::game::asop::kKioskAtc;   // 0x9F8, pinned by asop.fleet_retrieve +0xC7

struct FleetShip { char name[64]; uint64_t guid[2]; };
// Same bound as the spawn menu (spawner.cpp kMaxMenuShips): ships.txt holds 1102 entries, and the
// old 1024 here dropped the last 78 from the fleet manager without saying so.
constexpr int kMaxFleetShips = 2048;

static FleetShip* g_ships = nullptr;
static int        g_shipCount = 0;
static uint8_t*   g_fakeEntitlements = nullptr;
static SRWLOCK    g_shipsLock = SRWLOCK_INIT;
static bool       g_shipsBuilt = false;

// History slots never move or get reused. Fleet records retain these IDs, not row positions.
constexpr int kMaxFleetHistory = 8192;
static FleetShip g_shipHistory[kMaxFleetHistory];
static int g_shipHistoryCount = 0;
static bool g_shipIssued[kMaxFleetHistory] = {};

static int RememberFleetShip(const FleetShip& ship) {
    for (int id = 0; id < g_shipHistoryCount; ++id)
        if (_stricmp(g_shipHistory[id].name, ship.name) == 0) return id;
    if (g_shipHistoryCount == kMaxFleetHistory) return -1;
    const int id = g_shipHistoryCount++;
    g_shipHistory[id] = ship;
    return id;
}

// Called with g_shipsLock held. Historical names remain valid even when not issued.
static int IssuedFleetShip(uint64_t q) {
    if ((q & 0xFFFFFFFF00000000ull) != kShipUrnMarker) return -1;
    const uint32_t id = static_cast<uint32_t>(q);
    return id < static_cast<uint32_t>(g_shipHistoryCount) && g_shipIssued[id]
        ? static_cast<int>(id) : -1;
}

using StrCtorFn          = void*(__fastcall*)(void* out, const char* s);
using StrDtorFn          = void(__fastcall*)(void* s);
using GetATCCompFn       = uint64_t*(__fastcall*)(uint64_t* out, uint64_t entityId);
using RequestTakingOffFn = void(__fastcall*)(uintptr_t atc, uint64_t player, void* location, uint64_t vehicle,
                                             bool spawnVehicle, void* archetype, void* padFilter);
static StrCtorFn          g_strCtor = nullptr;

bool MakeCryString(void* out, const char* s) {
    if (!g_strCtor) return false;
    g_strCtor(out, s);
    return true;
}
static StrDtorFn          g_strDtor = nullptr;

void FreeCryString(void* s) {
    if (g_strDtor) g_strDtor(s);
}
static GetATCCompFn       g_getATCComp = nullptr;
static RequestTakingOffFn g_requestTakingOff = nullptr;

// fleet.retrieve_atc: asop.fleet_retrieve checks the kiosk ATC id load (+0xC7) and the
// GetATCComponent call (+0xDD, atc.get_component); fleet.takeoff_command the g_ATC_requestTakeOff
// command whose calls give the CryString ctor / dtor and RequestTakingOff.
static bool PrepareRetrieveVehicle(uint8_t*) {
    g_getATCComp       = reinterpret_cast<GetATCCompFn>(sco::Sig("atc.get_component"));
    g_strCtor          = reinterpret_cast<StrCtorFn>(sco::Sig("fleet.string_ctor"));
    g_strDtor          = reinterpret_cast<StrDtorFn>(sco::Sig("fleet.string_dtor"));
    g_requestTakingOff = reinterpret_cast<RequestTakingOffFn>(sco::Sig("fleet.request_taking_off"));
    return true;
}

static uint64_t LocalPlayerId() {
    const uintptr_t mgr = *g_tp.clientMgr;
    const uintptr_t sub = mgr ? Rd<uintptr_t>(mgr + 0xE0) : 0;
    const uintptr_t info = sub ? VCall<uintptr_t>(sub, 0x2E0) : 0;
    return info ? Rd<uint64_t>(info + 8) : 0;
}

static void FindClassGuids(uintptr_t registry, const uintptr_t* classes) {
    const uintptr_t head = Rd<uintptr_t>(registry + 0x48);
    uintptr_t stack[256];
    int sp = 0;
    const uintptr_t root = Rd<uintptr_t>(head + 0x08);
    if (root && !Rd<uint8_t>(root + 0x19)) stack[sp++] = root;
    while (sp) {
        const uintptr_t n = stack[--sp];
        const uintptr_t cls = Rd<uintptr_t>(n + 0x30);
        for (int i = 0; i < g_shipCount; ++i)
            if (classes[i] == cls) { g_ships[i].guid[0] = Rd<uint64_t>(n + 0x20); g_ships[i].guid[1] = Rd<uint64_t>(n + 0x28); }
        for (size_t off : { size_t(0x00), size_t(0x10) }) {
            const uintptr_t c = Rd<uintptr_t>(n + off);
            if (c && !Rd<uint8_t>(c + 0x19) && sp < 256) stack[sp++] = c;
        }
    }
}

// A ship spawned from an AI variant class brings its pilot along in the same creation batch (the
// pilot's entity id is the ship's id + 2), and that NPC holds the seat and keeps the ship locked to
// the player, so the ship can never be entered. Those classes exist for the AI only and are no use
// at a terminal: they stay out of the fleet manager. _AI_ already covers _PU_AI_, but the marker is
// spelled out on its own because that is the one the terminals used to show (RSI_Salvation_PU_AI_CRIM).
static bool NonPlayerShipClass(const char* name) {
    static const char* const kMarkers[] = { "_PU_AI_", "_AI_", "_Unmanned", "_Template" };
    for (const char* marker : kMarkers)
        if (strstr(name, marker)) return true;
    // VNCL_Mauler_AI ends without the trailing underscore. A bare "AI" search would be wrong: it
    // would also catch the Mirai manufacturer code (MRAI_Guardian, MRAI_Pulse), which are player
    // ships, so only the suffix counts.
    const size_t n = strlen(name);
    return n > 3 && strcmp(name + n - 3, "_AI") == 0;
}

static int BuildFleetShips() {
    char path[MAX_PATH];
    if (!ShipsFilePath(path, sizeof(path)) || !g_tp.entitySystem || !*g_tp.entitySystem) return 0;
    FILE* f = _fsopen(path, "r", _SH_DENYNO);
    if (!f) { Log("[fleet] can't open %s", path); return 0; }
    static FleetShip ships[kMaxFleetShips];
    static uintptr_t classes[kMaxFleetShips];
    g_ships = ships;
    int missing = 0;
    int nonPlayer = 0;
    char line[128];
    const uintptr_t registry = VCall<uintptr_t>(*g_tp.entitySystem, 0xC0);
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n#")] = 0;
        char* name = line + strspn(line, " \t");
        if (!*name) continue;
        if (NonPlayerShipClass(name)) { ++nonPlayer; continue; }
        if (g_shipCount >= kMaxFleetShips) { Log("[fleet] more than %d ships in %s; the rest are left out", kMaxFleetShips, path); break; }
        const uintptr_t cls = VCall<uintptr_t>(registry, 0x20, static_cast<const char*>(name));
        if (!cls) { if (++missing <= 5) Log("[fleet] unknown ship class '%s' (skipped)", name); continue; }
        strncpy_s(ships[g_shipCount].name, name, _TRUNCATE);
        classes[g_shipCount++] = cls;
    }
    fclose(f);
    FindClassGuids(registry, classes);

    int kept = 0;
    int ids[kMaxFleetShips];
    memset(g_shipIssued, 0, sizeof(g_shipIssued));
    for (int i = 0; i < g_shipCount; ++i) {
        uint64_t guid[2] = { ships[i].guid[0], ships[i].guid[1] };
        if (!(guid[0] | guid[1]) || VCall<uintptr_t>(registry, 0x18, guid) != classes[i]) {
            Log("[fleet] no class GUID for '%s' (skipped)", ships[i].name);
            continue;
        }
        const int id = RememberFleetShip(ships[i]);
        if (id < 0) { Log("[fleet] session ship history full; '%s' skipped", ships[i].name); continue; }
        ids[kept] = id;
        ships[kept++] = ships[i];
    }
    g_shipCount = kept;

    g_fakeEntitlements = static_cast<uint8_t*>(calloc(kept ? kept : 1, kEntitlementSize));
    for (int i = 0; g_fakeEntitlements && i < kept; ++i) {
        uint8_t* e = g_fakeEntitlements + i * kEntitlementSize;
        *reinterpret_cast<uint16_t*>(e + 0x00) = kUrnType;
        e[0x08] = kUrnKindUuid;
        *reinterpret_cast<uint64_t*>(e + 0x10) = kShipUrnMarker | static_cast<uint32_t>(ids[i]);
        g_shipIssued[ids[i]] = true;
        e[0x20] = kUrnIdGuid;
        e[0x50] = 3;
        *reinterpret_cast<uint32_t*>(e + 0x54) = 1;
        memcpy(e + 0x58, ships[i].guid, 16);
    }
    if (!g_fakeEntitlements) g_shipCount = 0;
    Log("[fleet] %d ships available in the fleet manager (%d unknown names, %d AI variants left out)", g_shipCount, missing, nonPlayer);
    return g_shipCount;
}

static int EnsureFleetShips() {
    AcquireSRWLockExclusive(&g_shipsLock);
    if (!g_shipsBuilt) {
        g_shipsBuilt = true;
        __try { BuildFleetShips(); } __except (EXCEPTION_EXECUTE_HANDLER) { g_shipCount = 0; Log("[fleet] fault while building the ship list"); }
    }
    const int n = g_shipCount;
    ReleaseSRWLockExclusive(&g_shipsLock);
    return n;
}

static void __fastcall Hook_EntitlementsResult(uintptr_t self, uintptr_t result) {
    bool failed = false;
    __try { failed = Rd<uint8_t>(result) != 1; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (failed && Fleet_UseGameList()) {
        static volatile LONG told = 0;
        if (!InterlockedExchange(&told, 1))
            Log("[fleet] asop_fleet_list = game: the game's own ship list, not ships.txt (its entitlement query failed, so it lists nothing; asop_fleet_list = ships lists ships.txt)");
        g_origEntitlementsResult(self, result);
        return;
    }
    const int n = failed ? EnsureFleetShips() : 0;
    if (!n) { g_origEntitlementsResult(self, result); return; }
    struct { uint8_t ok; uint8_t pad[7]; uint8_t* begin; uint8_t* end; uint8_t* cap; uint8_t spare[64]; } fake = {};
    fake.ok = 1;
    fake.begin = g_fakeEntitlements;
    fake.end = fake.cap = g_fakeEntitlements + n * kEntitlementSize;
    static volatile LONG reported = 0;
    if (InterlockedIncrement(&reported) <= 3) Log("[fleet] online ship list unavailable -> listing %d offline ships", n);
    g_origEntitlementsResult(self, reinterpret_cast<uintptr_t>(&fake));
}

static int SlotShipIndex(uintptr_t slot) {
    __try {
        const uintptr_t urn = slot + kSlotUrn;
        if (Rd<uint16_t>(urn) != kUrnType || Rd<uint8_t>(urn + 0x20) != kUrnIdGuid) return -1;
        const uint64_t id = Rd<uint64_t>(urn + 0x10);
        AcquireSRWLockShared(&g_shipsLock);
        const int ship = IssuedFleetShip(id);
        ReleaseSRWLockShared(&g_shipsLock);
        return ship;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

int FleetShipIndexOfUrnId(const uint64_t id[2]) {
    if (!id) return -1;
    uint64_t snapshot[2];
    // Engine memory may fault; finish all input reads before taking the ships lock.
    __try {
        snapshot[0] = Rd<uint64_t>(reinterpret_cast<uintptr_t>(id));
        snapshot[1] = Rd<uint64_t>(reinterpret_cast<uintptr_t>(id) + sizeof(uint64_t));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    int ship = -1;
    AcquireSRWLockShared(&g_shipsLock);
    for (int i = 0; ship < 0 && i < 2; ++i)
        for (const uint64_t q : { snapshot[i], _byteswap_uint64(snapshot[i]) })
            if ((ship = IssuedFleetShip(q)) >= 0) break;
    ReleaseSRWLockShared(&g_shipsLock);
    return ship;
}

const char* FleetShipClass(int shipId) {
    AcquireSRWLockShared(&g_shipsLock);
    const char* name = shipId >= 0 && shipId < g_shipHistoryCount ? g_shipHistory[shipId].name : nullptr;
    ReleaseSRWLockShared(&g_shipsLock);
    return name;
}

const char* RequestShipFromAtc(uint64_t atcEntity, uint64_t player, const char* shipClass) {
    if (!g_getATCComp || !g_requestTakingOff) return "the ATC functions weren't found";
    __try {
        uint64_t handle[2] = {};
        g_getATCComp(handle, atcEntity);
        const uintptr_t atc = handle[0] & kPtrMask;
        if (!atc) return "this terminal has no spaceport ATC";
        if (!player) return "player not spawned";
        alignas(16) uint8_t location[32] = {};
        void* archetype = nullptr;
        void* padFilter = nullptr;
        g_strCtor(location, "");
        g_strCtor(&archetype, shipClass);
        g_strCtor(&padFilter, "");
        g_requestTakingOff(atc, player, location, 0, true, &archetype, &padFilter);
        g_strDtor(&padFilter);
        g_strDtor(&archetype);
        g_strDtor(location);
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "fault while asking the ATC";
    }
}

static void __fastcall Hook_RetrieveVehicle(uintptr_t asop, uintptr_t slot) {
    const int i = SlotShipIndex(slot);
    const char* cls = i >= 0 ? FleetShipClass(i) : nullptr;
    // 换船 (rc27): with one of this module's ships sitting on the pad, the engine's own answer to a
    // second retrieve is ChangingShipOnPad (dead offline: ATC_CleanupFailed_ShardApiUnavailable).
    // The click only arms the occupant; the request below runs untouched and fleet.cpp's call-site
    // detour sends the engine down its overwrite branch instead (the occupant is stored later,
    // once the platform is shut).
    if (cls) Fleet_ArmPadSwap(i);
    // With the ASOP Retrieve (fleet.cpp) on, the game's own retrieve runs: it reaches the ATC with
    // the stored ship, where asking the ATC directly for a class would lock the station's terminals.
    if (!cls || Fleet_RetrieveActive()) { g_origRetrieveVehicle(asop, slot); return; }
    uint64_t atc = 0;
    __try { atc = Rd<uint64_t>(asop + kAsopAtcId); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // Only the class name is known here. Pad choice runs the engine's native FindValidToken
    // first-fit (the best-fit gate that used to sit here was archived, see
    // docs/hangar-bestfit-archived.md): forward the request and let the ATC decide.
    if (const char* err = RequestShipFromAtc(atc, LocalPlayerId(), cls))
        Log("[fleet] retrieve %s failed: %s", cls, err);
    else Log("[fleet] retrieve %s: asked the spaceport ATC for a hangar/pad", cls);
}
#endif
