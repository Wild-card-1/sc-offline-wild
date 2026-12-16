// Offline item drop: finish the drag-to-ground gesture without the authority. See item_drop.h.
#include "item_drop.h"
#include "ghost_container.h"   // ContainerEraseItem, GhostContainerInvalidateUiCache
#include "ghost_persist.h"     // GhostPersistLocateItem (which mirrored table holds this item)
#include "hooks.h"             // HookFunction, NearData
#include "spawner.h"           // EntityClassRegistry, SpawnEntityNearPlayerClass, SpawnerReady

namespace {

// sub_1461DC760 = CSCLocalPlayerPersonalThoughtComponent::DropItemFromContainerImpl
constexpr uintptr_t kDropImplRva = 0x61DC760;
// The two call sites, both shaped `mov rcx,comp / lea rdx,[row+38h] / mov r8d,[comp+208h] /
// mov r9d,qty / call sub_1461DC760`:  sub_1461D7990 (DoDropItemCB) and sub_146202A10 (drag path).
constexpr uintptr_t kDropCallA   = 0x61D7A9C;
constexpr uintptr_t kDropCallB   = 0x6202CE8;

// SPersonalThoughtInventoryContainer: rows begin/end at +112/+120, 384 bytes apart. A row carries
// the item's entity id at +0 and its CryString name at +72 (the same two fields the engine's own
// "attempt drag and drop to ground item [$$] at [$$]" line prints).
constexpr size_t   kRowsBeginOff = 112;
constexpr size_t   kRowsEndOff   = 120;
constexpr size_t   kRowStride    = 384;
constexpr size_t   kRowIdOff     = 0;
constexpr size_t   kRowNameOff   = 72;

// Snapshot table entry (80B): +0 id | +0x10 class guid | +0x28 quantity.
constexpr size_t   kEntryIdOff    = 0x00;
constexpr size_t   kEntryClassOff = 0x10;
constexpr size_t   kEntryQtyOff   = 0x28;
constexpr size_t   kEntrySize     = 80;

constexpr size_t   kClassFromGuidSlot = 0x18;   // class registry: EntityClassGuid -> class object
constexpr size_t   kThoughtDirtyOff   = 2092;   // the byte the engine ORs 0x40 into after a drop
constexpr int      kRelaySize         = 14;     // FF 25 00000000 + 8-byte target

// One world entity per unit: the spawn chain has no stack-size argument, so a row of N units is
// N entities. Above the cap the drop is left to the engine instead of silently eating the excess.
constexpr int      kMaxDropUnits = 8;
// Spawn just above the position read from the player, so gravity settles the item on the floor
// instead of spawning it inside the deck.
constexpr double   kDropLift     = 0.30;

using DropImplFn = void(__fastcall*)(uintptr_t comp, uintptr_t container, int row, int qty);

DropImplFn g_orig        = nullptr;
uintptr_t  g_base        = 0;
bool       g_enabled     = true;
bool       g_installed   = false;

void Forward(uintptr_t comp, uintptr_t container, int row, int qty) {
    if (g_orig) {
        __try { g_orig(comp, container, row, qty); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

// The entity id the UI row currently points at. 0 when the row is out of range or unreadable --
// every guard here exists because a wrong offset would otherwise be read as an item id.
uint64_t RowItemId(uintptr_t container, int row) {
    if (!container || row < 0) return 0;
    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(container + kRowsBeginOff);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(container + kRowsEndOff);
        if (!begin || end <= begin) return 0;
        if (static_cast<uintptr_t>(row) >= (end - begin) / kRowStride) return 0;
        const uintptr_t at = begin + static_cast<uintptr_t>(row) * kRowStride;
        const uint64_t id = *reinterpret_cast<const uint64_t*>(at + kRowIdOff);
        if (!id || id >> 48) return 0;
        return id;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

const char* RowName(uintptr_t container, int row) {
    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(container + kRowsBeginOff);
        const uintptr_t at = begin + static_cast<uintptr_t>(row) * kRowStride + kRowNameOff;
        const char* const s = *reinterpret_cast<const char* const*>(at);
        if (!s) return "?";
        const uint32_t n = *reinterpret_cast<const uint32_t*>(s - 8);
        if (n > 120) return "?";
        return s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}

// A class object is heap allocated; what lives in the image is its vtable. The entity-id registry's
// slot 0x18 answers with a small integer, so the vtable check is what keeps us from calling one.
uintptr_t ClassFromGuid(const uint8_t guid[16]) {
    uintptr_t cls = 0;
    __try {
        const uintptr_t reg = EntityClassRegistry();
        if (!reg) return 0;
        cls = VCall<uintptr_t>(reg, kClassFromGuidSlot, reinterpret_cast<const uint64_t*>(guid));
        if (cls) {
            const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(cls);
            if (vtable < g_base || vtable >= g_base + 0x20000000ull) cls = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cls = 0;
    }
    return cls;
}

// Same 5-byte E8 patch the shop uses: verify the call still reaches the function we expect, route
// it through a 14-byte absolute relay so the handler can be far away.
bool PatchCallSite(uintptr_t rva, void* replacement, const char* what) {
    uint8_t* const site = reinterpret_cast<uint8_t*>(g_base + rva);
    if (*site != 0xE8) {
        Log("[!] drop: %s call site at RVA 0x%llX is not an E8 call - not patched", what,
            static_cast<unsigned long long>(rva));
        return false;
    }
    const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
    const uintptr_t actual = reinterpret_cast<uintptr_t>(site) + 5 +
                             static_cast<uintptr_t>(static_cast<int64_t>(rel));
    if (actual != g_base + kDropImplRva) {
        Log("[!] drop: %s call site at RVA 0x%llX reaches 0x%llX, not RVA 0x%llX - not patched", what,
            static_cast<unsigned long long>(rva), static_cast<unsigned long long>(actual),
            static_cast<unsigned long long>(kDropImplRva));
        return false;
    }
    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) {
        Log("[!] drop: %s has no relay cave within rel32 - not patched", what);
        return false;
    }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t fn = reinterpret_cast<uint64_t>(replacement);
    memcpy(jmp + 6, &fn, sizeof(fn));
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                                (reinterpret_cast<uintptr_t>(site) + 5));
    uint8_t patch[5] = { 0xE8, 0, 0, 0, 0 };
    memcpy(patch + 1, &newRel, sizeof(newRel));
    DWORD err = 0;
    if (!WriteCode(relay, jmp, sizeof(jmp), err) || !WriteCode(site, patch, sizeof(patch), err)) {
        Log("[!] drop: %s call-site write failed (err %lu)", what, err);
        return false;
    }
    Log("[+] drop: %s -> local handler (RVA 0x%llX -> relay 0x%p)", what,
        static_cast<unsigned long long>(rva), static_cast<void*>(relay));
    return true;
}

// Replacement for both call sites. Signature and stack are the engine's: (component, container
// subobject, row index, quantity). On any doubt the engine's own function runs, so a drop it can
// handle is never made worse.
void __fastcall Hook_DropItem(uintptr_t comp, uintptr_t container, int row, int qty) {
    if (!g_enabled || !g_base || !comp || !container) { Forward(comp, container, row, qty); return; }

    const uint64_t itemId = RowItemId(container, row);
    if (!itemId) { Forward(comp, container, row, qty); return; }

    uint64_t hostId = 0;
    uint8_t  guid[16] = {};
    int64_t  qtyTable = 1;
    int      kind = -1;
    if (!GhostPersistLocateItem(itemId, hostId, guid, qtyTable, kind)) {
        // Not in any table we mirror: a container we do not own. Leave it to the engine.
        Forward(comp, container, row, qty);
        return;
    }

    const int units = (qtyTable > 0 && qtyTable <= kMaxDropUnits) ? static_cast<int>(qtyTable) : -1;
    if (units < 0) {
        Log("[!] drop: 0x%llx carries %lld unit(s) (cap %d) - left to the engine so none are lost",
            static_cast<unsigned long long>(itemId), static_cast<long long>(qtyTable), kMaxDropUnits);
        Forward(comp, container, row, qty);
        return;
    }

    const uintptr_t cls = ClassFromGuid(guid);
    if (!cls) {
        Log("[!] drop: 0x%llx has no usable entity class (guid %02x%02x%02x%02x..) - left to the engine",
            static_cast<unsigned long long>(itemId), guid[0], guid[1], guid[2], guid[3]);
        Forward(comp, container, row, qty);
        return;
    }

    if (!SpawnerReady()) {
        Log("[!] drop: the spawner is not available yet - left to the engine");
        Forward(comp, container, row, qty);
        return;
    }

    int      spawned = 0;
    uint64_t firstId = 0;
    for (int i = 0; i < units; ++i) {
        const double at[3] = { (i & 1 ? 0.18 : -0.18) * ((i / 2) + 1), 0.0,
                               kDropLift + 0.06 * i };
        uint64_t id = 0;
        const char* err = nullptr;
        __try {
            err = SpawnEntityNearPlayerClass(cls, at, id);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            err = "fault while spawning";
            id  = 0;
        }
        if (err || !id) {
            Log("[!] drop: spawn %d of %d failed for 0x%llx (%s)", i + 1, units,
                static_cast<unsigned long long>(itemId), err ? err : "no entity id");
            break;
        }
        ++spawned;
        if (!firstId) firstId = id;
    }

    if (!spawned) {
        // Nothing was spawned, so the table still holds the item: the gesture simply did not happen.
        Forward(comp, container, row, qty);
        return;
    }

    // The item is in the world now. Take the row out of its container; when this fails the item
    // would exist twice, which is louder in the log than losing it would be.
    const bool erased = ContainerEraseItem(hostId, itemId);

    // The engine ORs 0x40 into this byte after its own drop: the thought list marks itself dirty.
    __try {
        *reinterpret_cast<uint32_t*>(comp + kThoughtDirtyOff) |= 0x40;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    // A Location table is served through the terminal's cached node; a row that left without an
    // inventory notification would stay on screen until the node is re-queried.
    if (erased && kind == 0 /* kLocation */) GhostContainerInvalidateUiCache();

    Log("[+] drop: %s (0x%llx, owner %d/%lld) -> %d entit%s near you, first 0x%llx (%s)",
        RowName(container, row), static_cast<unsigned long long>(itemId), kind,
        static_cast<long long>(hostId), spawned, spawned == 1 ? "y" : "ies",
        static_cast<unsigned long long>(firstId),
        erased ? "row erased, reopen the inventory to see it gone"
               : "ROW NOT ERASED - the item is now in two places, tell the log");
    // No forwarding: the engine's own path would only print its line again and its request has no
    // authority to reach. The gesture is finished.
}

bool ReadSwitch() {
    char buf[8] = {};
    const DWORD n = GetEnvironmentVariableA("SCO_ITEM_DROP", buf, sizeof(buf));
    if (!n || n >= sizeof(buf)) return true;   // unset (or absurd): on, this is the wanted behaviour
    return !(buf[0] == '0' && (buf[1] == 0 || buf[1] == '\r' || buf[1] == '\n'));
}

} // namespace

void InstallItemDrop() {
    if (g_installed) return;
    g_enabled = ReadSwitch();
    if (!g_enabled) { Log("[drop] disabled (SCO_ITEM_DROP=0)"); return; }

    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] drop: no game image base"); return; }
    g_base = reinterpret_cast<uintptr_t>(base);

    const uint8_t prologue[] = { 0x48, 0x8B, 0xC4, 0x44, 0x89, 0x48, 0x20, 0x44, 0x89, 0x40, 0x18 };
    if (memcmp(base + kDropImplRva, prologue, sizeof(prologue)) != 0) {
        Log("[!] drop: prologue mismatch at RVA 0x%llX - drop fix not installed",
            static_cast<unsigned long long>(kDropImplRva));
        return;
    }
    g_orig = reinterpret_cast<DropImplFn>(base + kDropImplRva);

    const bool a = PatchCallSite(kDropCallA, reinterpret_cast<void*>(&Hook_DropItem), "DoDropItemCB");
    const bool b = PatchCallSite(kDropCallB, reinterpret_cast<void*>(&Hook_DropItem), "drag path");
    if (!a && !b) {
        Log("[!] drop: neither call site was patched - drops behave exactly as before");
        return;
    }
    g_installed = true;
    Log("[+] drop: local drop installed (erase from the owner's table + spawn near the player); "
        "stacks up to %d units", kMaxDropUnits);
}
