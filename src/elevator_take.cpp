#include "elevator_take.h"
#include "hooks.h"
#include "spawner.h"

#include <intrin.h>

namespace {

// Same globals the ghost module uses, so the two agree on what an id means.
constexpr uintptr_t kEntityRegRva      = 0x9E68B88;   // qword_149E68B88: the entity registry
constexpr size_t    kResolveEntitySlot = 296;         // registry vtbl+296: EntityId -> entity handle
constexpr size_t    kClassFromGuidSlot = 0x18;        // registry vtbl+0x18: EntityClassGUID -> class
constexpr uintptr_t kEmptyStringRva    = 0x9E54F5C;   // qword_149E54F5C: the CryString empty singleton

// CInventoryContainerComponent::AttachToOpenInventory(IEntityPtr, CryStringT<char>), the inner half of
// sub_1443CBEA0. Called with the component we already hold as the destination, it does the grid
// layout AND inserts the snapshot entry -- no authority check, which the outer wrapper does have.
constexpr uintptr_t kAttachInnerRva    = 0x43CC470;
// sub_1403D2B20: the transform owner lookup the attach itself uses to place a grid slot.
constexpr uintptr_t kTransformRva      = 0x3D2B20;

// Snapshot table entry (80B) -- offsets verified against sub_1443CC470, which writes them:
//   +0x00 EntityId | +0x10 EntityClassGUID (16B) | +0x20 CryString data ptr (len at -8)
//   +0x28 quantity | +0x38 unit mass
constexpr size_t kEntryIdOff    = 0x00;
constexpr size_t kEntryClassOff = 0x10;
constexpr size_t kEntryNameOff  = 0x20;
constexpr size_t kEntryQtyOff   = 0x28;
constexpr size_t kEntrySize     = 80;
// sub_1403FD040(map, counters, entityId) -- the same eraser the ghost module uses.
constexpr uintptr_t kSnapEraseRva = 0x3FD040;

// The engine calls RegisterWithExternalSystems about 108 ms after a batch spawn (shop_local.cpp's
// deferred-stow block has the timing). Until then the entity cannot be found by id, so the attach
// has to be retried from the tick rather than done inline.
constexpr int    kMaxPendingAttach = 32;
constexpr DWORD  kAttachTimeoutMs  = 20000;

using AttachFn         = char(__fastcall*)(uintptr_t comp, uint64_t entityHandle, const void* cryName);
using GetTransformFn   = uintptr_t(__fastcall*)(uintptr_t object);
using SnapEraseFn      = void(__fastcall*)(uintptr_t map, uintptr_t counters, uint64_t entityId);

uintptr_t      g_base      = 0;
AttachFn       g_attach    = nullptr;
GetTransformFn g_transform = nullptr;
SnapEraseFn    g_snapErase = nullptr;
bool           g_ready     = false;

struct PendingAttach {
    uint64_t  newId;       // the spawned entity, resolved later
    uint64_t  oldId;       // the ghost row to erase only after a successful attach
    uintptr_t dstComp;     // platform grid component
    uintptr_t srcMap;      // ghost snapshot table
    uintptr_t srcCnt;      // ghost snapshot counters
    uint8_t   entry[kEntrySize];  // private copy: the batch in the hook dies with the call
    DWORD     queuedAt;
};
PendingAttach g_pending[kMaxPendingAttach];
int           g_pendingCount = 0;

// The name argument is a CryStringT<char>: a 16B object whose first qword is the character data and
// whose length lives 8 bytes BEFORE that data (sub_140378630 reads exactly that). We build one in
// our own buffer so its lifetime never depends on the game's allocator.
uint8_t            g_nameBlob[8 + 128] = {};
const void*        g_nameData = nullptr;
const void*        g_nameCry  = nullptr;

uintptr_t EntityRegistry() {
    return g_base ? *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva) : 0;
}

bool InImage(uintptr_t p) {
    // The image is ~0x12B00000 bytes; a class pointer's first qword is its vtable.
    return p >= g_base && p < g_base + 0x20000000ull;
}

// Point the fake CryString at `s` (n bytes, no terminator required) and return its address.
const void* BuildCryName(const char* s, size_t n) {
    if (n > 120) n = 120;
    if (!s) n = 0;
    *reinterpret_cast<uint32_t*>(g_nameBlob) = static_cast<uint32_t>(n);
    if (n) memcpy(g_nameBlob + 8, s, n);
    g_nameBlob[8 + n] = 0;
    g_nameData = g_nameBlob + 8;
    g_nameCry  = g_nameData;
    return &g_nameCry;
}

// The name the entry already carries. Copying it out is what makes the attach reproduce the original
// entry byte for byte instead of inventing one.
const void* NameFromEntry(const uint8_t* entry) {
    __try {
        const uint8_t* const data =
            *reinterpret_cast<const uint8_t* const*>(entry + kEntryNameOff);
        if (data) {
            const uint32_t n = *reinterpret_cast<const uint32_t*>(data - 8);
            if (n <= 120) {
                // Probe the whole range before copying: a stale pointer must not fault mid-memcpy.
                volatile uint8_t probe = 0;
                for (uint32_t i = 0; i < n; i += 8) probe ^= data[i];
                probe ^= data[n ? n - 1 : 0];
                (void)probe;
                return BuildCryName(reinterpret_cast<const char*>(data), n);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Fallback: the inventory name of the destination container, read the same way the engine's own log
// line does (component+8 = owner entity handle, entity vtbl+32, then vtbl+24 = the name).
const void* NameFromContainer(uintptr_t comp) {
    __try {
        const uint64_t handle = *reinterpret_cast<const uint64_t*>(comp + 8);
        const uintptr_t entity = static_cast<uintptr_t>(handle & kPtrMask);
        if (!entity) return nullptr;
        const uintptr_t obj = VCall<uintptr_t>(entity, 32);
        if (!obj) return nullptr;
        const char* const name = VCall<const char*>(obj, 24);
        if (!name) return nullptr;
        size_t n = 0;
        while (n < 120 && name[n]) ++n;
        return BuildCryName(name, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// World position of the container's owner entity. sub_1443CC470 reads the slot position from exactly
// this chain, so we use it too: transform owner -> +56 -> three floats at +0x10.
bool ContainerPos(uintptr_t comp, double pos[3]) {
    __try {
        const uintptr_t t = g_transform ? g_transform(comp) : 0;
        if (t) {
            const uintptr_t m = *reinterpret_cast<const uintptr_t*>(t + 56);
            if (m) {
                float xyz[3] = {};
                memcpy(xyz, reinterpret_cast<const void*>(m + 0x10), sizeof(xyz));
                pos[0] = xyz[0];
                pos[1] = xyz[1];
                pos[2] = xyz[2];
                return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// A class object is HEAP allocated (0x2403c453160 in the first v25 run); what lives in the image is
// its vtable. Checking the object itself was the bug that made a perfectly good class look bogus.
bool LooksLikeObject(uintptr_t obj) {
    if (!obj) return false;
    __try {
        return InImage(*reinterpret_cast<const uintptr_t*>(obj));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t ClassFromEntry(const uint8_t* entry) {
    uintptr_t cls = 0;
    __try {
        // The CLASS registry (entity system -> kEsClassRegistry), not qword_149E68B88: that one is the
        // entity-id registry we use for slot 296, and its slot 0x18 answers with a small integer.
        const uintptr_t reg = EntityClassRegistry();
        if (reg)
            cls = VCall<uintptr_t>(reg, kClassFromGuidSlot,
                                   reinterpret_cast<const uint64_t*>(entry + kEntryClassOff));
        if (cls && !LooksLikeObject(cls)) {
            Log("[!] take: class registry answered 0x%llx for entry guid %02x%02x%02x%02x -- not an "
                "object, ignoring",
                static_cast<unsigned long long>(cls),
                entry[kEntryClassOff], entry[kEntryClassOff + 1],
                entry[kEntryClassOff + 2], entry[kEntryClassOff + 3]);
            cls = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cls = 0;
    }
    if (cls) return cls;
    // The GUID slot is the documented path (the shop resolves item classes exactly this way). If the
    // entry does not carry one, accept a class pointer sitting in the neighbouring qword -- but only
    // when it really looks like an object, so a stray id can never be called as a class.
    __try {
        const uintptr_t cand = *reinterpret_cast<const uint64_t*>(entry + 0x08);
        if (LooksLikeObject(cand)) return cand;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// One-shot dump so a wrong class offset can be corrected from a single log line instead of another
// guess. 80 bytes, the full snapshot entry.
void DumpEntryOnce(const uint8_t* entry) {
    static volatile LONG done = 0;
    if (InterlockedIncrement(&done) > 1) return;
    char hex[80 * 3 + 1] = {};
    for (size_t i = 0; i < 80; ++i) {
        const char* const d = "0123456789abcdef";
        hex[i * 3 + 0] = d[(entry[i] >> 4) & 0xF];
        hex[i * 3 + 1] = d[entry[i] & 0xF];
        hex[i * 3 + 2] = ' ';
    }
    Log("[take] entry dump: %s", hex);
}

} // namespace

bool ElevatorTakeReady() { return g_ready; }

bool ElevatorTakeSpawnAttach(uintptr_t dstComp, const uint8_t* entry,
                             uintptr_t srcMap, uintptr_t srcCnt) {
    if (!g_ready || !dstComp || !entry) return false;

    const uint64_t oldId = *reinterpret_cast<const uint64_t*>(entry + kEntryIdOff);

    DumpEntryOnce(entry);

    const uintptr_t cls = ClassFromEntry(entry);
    if (!cls) {
        Log("[!] take: entry 0x%llx has no usable entity class (guid %02x%02x%02x%02x..) -- kept",
            static_cast<unsigned long long>(oldId),
            entry[kEntryClassOff], entry[kEntryClassOff + 1],
            entry[kEntryClassOff + 2], entry[kEntryClassOff + 3]);
        return false;
    }

    double pos[3] = {};
    const bool havePos = ContainerPos(dstComp, pos);
    if (!havePos) {
        Log("[!] take: no platform transform for 0x%llx -- spawning at 0,0,0",
            static_cast<unsigned long long>(dstComp));
    }
    pos[2] += 1.5;   // just above the grid; the attach snaps it into its slot

    uint64_t id = 0;
    const char* const err = SpawnEntityClassAt(cls, pos, id);
    if (err || !id) {
        Log("[!] take: spawn failed for entry 0x%llx (class 0x%llx): %s -- kept",
            static_cast<unsigned long long>(oldId), static_cast<unsigned long long>(cls),
            err ? err : "no entity id");
        return false;
    }

    // A batch spawn only hands back an id: RegisterWithExternalSystems runs about 108 ms later and
    // until then the entity is not in the entity system at all (v27 log: "alive 0"). Queue the
    // attach and leave the ghost row alone; the tick finishes the job once the entity is real.
    if (g_pendingCount >= kMaxPendingAttach) {
        Log("[!] take: attach queue full (%d) for entity 0x%llx -- kept",
            g_pendingCount, static_cast<unsigned long long>(id));
        return false;
    }
    PendingAttach& p = g_pending[g_pendingCount++];
    p.newId    = id;
    p.oldId    = oldId;
    p.dstComp  = dstComp;
    p.srcMap   = srcMap;
    p.srcCnt   = srcCnt;
    memcpy(p.entry, entry, kEntrySize);
    p.queuedAt = GetTickCount();
    Log("[take] spawned 0x%llx for entry 0x%llx, queued attach to grid 0x%llx",
        static_cast<unsigned long long>(id), static_cast<unsigned long long>(oldId),
        static_cast<unsigned long long>(dstComp));
    return true;
}

// Game-thread tick, same structure as ShopLocalDrainPending: retry until the spawned entity is
// usable, then let the engine attach it and only then erase the ghost row.
void ElevatorTakeDrainPending() {
    if (!g_pendingCount) return;
    const DWORD now = GetTickCount();
    for (int i = 0; i < g_pendingCount; ) {
        PendingAttach& p = g_pending[i];
        const DWORD age = now - p.queuedAt;

        if (!EntityAlive(p.newId)) {
            if (age < kAttachTimeoutMs) { ++i; continue; }
            Log("[!] take: entry 0x%llx gave up after %u ms: entity 0x%llx never became alive -- kept",
                static_cast<unsigned long long>(p.oldId), static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.newId));
            p = g_pending[--g_pendingCount];
            continue;
        }

        // The id is real now. Prefer the entity system's handle-by-id; the id registry is the
        // fallback for entities it has already registered.
        uint64_t handle = EntityHandleById(p.newId);
        int via = handle ? 1 : 0;
        if (!handle) {
            __try {
                const uintptr_t reg = EntityRegistry();
                if (reg) VCall<void>(reg, kResolveEntitySlot, &handle, p.newId);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                handle = 0;
            }
            if (handle) via = 2;
        }
        if (!handle) {
            if (age < kAttachTimeoutMs) { ++i; continue; }
            Log("[!] take: entry 0x%llx gave up after %u ms: entity 0x%llx alive but unresolvable -- kept",
                static_cast<unsigned long long>(p.oldId), static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.newId));
            p = g_pending[--g_pendingCount];
            continue;
        }

        const void* name = NameFromEntry(p.entry);
        if (!name) name = NameFromContainer(p.dstComp);
        if (!name) {
            Log("[!] take: no name string for entry 0x%llx -- kept",
                static_cast<unsigned long long>(p.oldId));
            p = g_pending[--g_pendingCount];
            continue;
        }

        char ok = 0;
        __try {
            ok = g_attach(p.dstComp, handle, name);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] take: AttachToOpenInventory faulted for entry 0x%llx -- kept",
                static_cast<unsigned long long>(p.oldId));
            p = g_pending[--g_pendingCount];
            continue;
        }
        if (!ok) {
            Log("[!] take: attach refused entry 0x%llx (new entity 0x%llx, grid 0x%llx) -- kept",
                static_cast<unsigned long long>(p.oldId), static_cast<unsigned long long>(p.newId),
                static_cast<unsigned long long>(p.dstComp));
            p = g_pending[--g_pendingCount];
            continue;
        }

        if (g_snapErase) g_snapErase(p.srcMap, p.srcCnt, p.oldId);
        Log("[take] attached entry 0x%llx -> entity 0x%llx on grid 0x%llx after %u ms (handle via %d)",
            static_cast<unsigned long long>(p.oldId), static_cast<unsigned long long>(p.newId),
            static_cast<unsigned long long>(p.dstComp), static_cast<unsigned>(age), via);
        p = g_pending[--g_pendingCount];
    }
}

bool InstallElevatorTake() {
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] take: no game image base"); return false; }
    g_base = reinterpret_cast<uintptr_t>(base);

    g_attach    = reinterpret_cast<AttachFn>(g_base + kAttachInnerRva);
    g_transform = reinterpret_cast<GetTransformFn>(g_base + kTransformRva);
    g_snapErase = reinterpret_cast<SnapEraseFn>(g_base + kSnapEraseRva);
    g_pendingCount = 0;

    // Both sites must still start with what we reverse engineered, or nothing is armed.
    const uint8_t prologue[16] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x41, 0x54,
                                   0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x70, 0xFE };
    if (memcmp(reinterpret_cast<const void*>(g_base + kAttachInnerRva), prologue, sizeof(prologue)) != 0) {
        Log("[!] take: AttachToOpenInventory prologue mismatch at RVA 0x%llX -- not armed",
            static_cast<unsigned long long>(kAttachInnerRva));
        return false;
    }

    g_ready = true;
    Log("[+] take: retrieve path armed (attach RVA 0x%llX, transform RVA 0x%llX)",
        static_cast<unsigned long long>(kAttachInnerRva),
        static_cast<unsigned long long>(kTransformRva));
    return true;
}
