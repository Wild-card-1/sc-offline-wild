// ---------------------------------------------------------------------------------------------
// Stow fix for offline. ONE byte patch only: the dedicated-server gate inside AsyncStowEntity.
//
// ===== Site 1: the dedicated-server gate inside AsyncStowEntity (RVA 0x43C5430) =================
//   43C5494  38 1D 4D 3C AA 05   cmp byte ptr cs:qword_149E690E5+2, bl   ; bl == 0 here
//   43C54A2  0F 85 26 01 00 00   jnz 43C55CE                            ; flag != 0 -> real body
//   43C54A8  ...                else: CigError "AsyncStowEntity failed, function called in a
//                                      non dedicated server." and the move fails
// Patch: 43C54A2  E9 27 01 00 00 90  (jmp 43C55CE, +nop)
//   rel32 = 0x43C55CE - (0x43C54A2 + 5) = 0x127. The flag byte qword_149E690E5+2 is NOT written:
//   it gates every "dedicated server only" path in the image, and this fix is about stow only.
// The body keeps its own gates, each with its own message, so a later failure names itself:
//   A 43C55CE  sub_1406C26F0(SInventoryId)  -> "SInventoryId[$$] is not valid!"
//   B 43C5F40  entity null / bad handle      -> "at least one entity is null."
//   C 43C5E5B  entity being removed          -> "already being removed."
//   D 43C5D0B  no attachable component       -> "missing attachable component."
//   E 43C5A29  stowable flags                -> "is not stowable. Has flags: ..."
//
// ===== REMOVED 2026-12-07: the four "persistence exit" nops ====================================
// `sub_1443C6940` was previously patched at 43C6A56 / 43C6A70 / 43C6A98 / 43C6AA9. IDA's full
// decompile proved those four `jcc 43C700F` all live INSIDE `if (v17 != 0)`, where
//   v17 = *( *(componentEntity+0x18) ... )  -> InventoryContainerComponent on the host entity.
// The Location host has v17 == 0 (runtime probe, 15:37 run), so it never entered that `if` at all:
// the four nops had ZERO effect on Location. On the backpack they merely removed four safety
// checks while routing to the same branch it already used. They are therefore removed, not
// disabled by switch. The successful Location stow in the 15:37 run came from Site 1 alone.
//
// The remaining gap is not a byte patch: persistence owns the item list in a memory-only cache,
// while GetGridItem reads snapshot inventories. See analysis/plan/人物库存_待解决清单.md §6/§7.
//
// The FIFTH gate is not patchable here: sub_1445224F0 (CInventoryContainerComponent::StowItem)
// starts with `(*(vtbl+1960))(entity, ...) == 0 || sub_14454F7F0() != 0` and on failure only invokes
// the completion callback with false - it never reaches sub_1403B2450 (the actual move). That is a
// runtime vtable slot, so if a stow still ends in a failed callback after this patch, that call
// site is the next place to look (a detour on sub_1445224F0 is the way in, not a byte write).
//
// Diagnosis table (Game.log after one drag):
//   "Succeeded by adding an item to a snapshot inventory"           -> routed to snapshot
//   "attempting to add ... to persistence"                          -> persistence route (expected
//                                                                     for server-authority stocks)
//   "non dedicated server"                                          -> Site 1 did not apply
//   "AddItemToSnapshotInventory failed" / "Cannot store null Item"   -> snapshot backend refused
//   Store failed with no stow line at all                            -> StowItem's vtbl+1960 gate
// Switch: SCO_STOW_GATE_FIX=0 disables Site 1.
// ---------------------------------------------------------------------------------------------
#include "common.h"

namespace {

struct PatchSite {
    const char*    name;
    uintptr_t      rva;
    const uint8_t* expect;
    const uint8_t* patch;
    size_t         size;
    const wchar_t* envVar;
};

// Site 1: jnz 43C55CE -> jmp 43C55CE (+nop), rel32 = 0x127.
constexpr uint8_t kGateExpect[6] = { 0x0F, 0x85, 0x26, 0x01, 0x00, 0x00 };
constexpr uint8_t kGatePatch[6]  = { 0xE9, 0x27, 0x01, 0x00, 0x00, 0x90 };

const PatchSite kSites[] = {
    { "stow gate (AsyncStowEntity non-dedicated)", 0x43C54A2, kGateExpect, kGatePatch, 6,
      L"SCO_STOW_GATE_FIX" },
};
constexpr size_t kSiteCount = sizeof(kSites) / sizeof(kSites[0]);

bool g_installed = false;

bool ApplySite(const PatchSite& s, uint8_t* base) {
    wchar_t off[8] = {};
    if (GetEnvironmentVariableW(s.envVar, off, 8) != 0 && off[0] == L'0') {
        Log("[Fix] %s: disabled by %ls=0", s.name, s.envVar);
        return false;
    }
    uint8_t* p = base + s.rva;
    if (memcmp(p, s.expect, s.size) != 0) {
        char want[32] = "";
        char got[32] = "";
        for (size_t i = 0; i < s.size; ++i) {
            snprintf(want + 3 * i, sizeof(want) - 3 * i, "%02X ", s.expect[i]);
            snprintf(got + 3 * i, sizeof(got) - 3 * i, "%02X ", p[i]);
        }
        Log("[!] %s: pattern mismatch at 0x%p (got %s/ expected %s) - skipped", s.name,
            static_cast<void*>(p), got, want);
        return false;
    }
    DWORD err = 0;
    if (!WriteCode(p, s.patch, s.size, err)) {
        Log("[!] %s: write failed (%lu) at 0x%p", s.name, err, static_cast<void*>(p));
        return false;
    }
    Log("[Fix] %s: patched 0x%p", s.name, static_cast<void*>(p));
    return true;
}

}  // namespace

// Applies the site. It can be disabled through its environment switch and skips itself on a
// byte mismatch without touching anything else.
void InstallStowFixes() {
    if (g_installed) return;
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) {
        Log("[!] stow fixes: no game image base");
        return;
    }
    int applied = 0;
    for (const PatchSite& s : kSites)
        if (ApplySite(s, base)) ++applied;
    g_installed = true;
    Log("[startup] stow fixes: %d/%d site(s) patched", applied, static_cast<int>(kSiteCount));
}
