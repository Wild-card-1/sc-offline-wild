// ---------------------------------------------------------------------------------------------
// Stow fixes for offline. Two independent byte patches, one theme: making "drag an item into a
// container" work without a dedicated server.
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
// ===== Site 2: snapshot vs persistence routing inside the stow worker (RVA 0x43C6940) ===========
// sub_1443C6940 is the single stow worker; it logs BOTH lines we see in Game.log, which is what
// identifies it as the split point:
//   "Request[$$] Succeeded by adding an item to a snapshot inventory."   <- snapshot branch
//   "Request[$$] attempting to add '$$' [$$] to persistence for ..."     <- persistence branch
//
// There are FOUR exits to persistence, all of them `jcc 43C700F`, so patching only the last one
// (the 2026-12-07 1st pass) still left the Location inventory on the dead path. Full chain:
//   43C6A4E 0F B7 40 04        movzx eax, word ptr [rax+4]   ; n4 = entity-graph node kind
//   43C6A52 66 83 F8 04        cmp   ax, 4
//   43C6A56 0F 84 B3 05 00 00  jz    43C700F               ; (1) kind 4 -> persistence, outright
//   43C6A6B 66 39 0E           cmp   [r14+2], cx           ; handle generation vs node generation
//   43C6A70 0F 85 99 05 00 00  jnz   43C700F               ; (2) mismatch -> persistence
//   43C6A76 66 83 F8 02        cmp   ax, 2
//   43C6A7A 75 0B              jnz   43C6A87               ; kind 2 short-circuits the authority probe
//   43C6A87 ...  call sub_140339650                     ; (3) "is this inventory locally writable?"
//   43C6A98 0F 84 71 05 00 00  jz    43C700F               ;     returned 0 -> persistence
//   43C6A9E 48 8B CB           mov   rcx, rbx             ; the resolved inventory entity
//   43C6AA1 E8 AA EF 06 00     call  sub_144435A50         ; its inventory kind
//   43C6AA6 83 F8 02           cmp   eax, 2               ; 2 == player container kind
//   43C6AA9 0F 85 60 05 00 00  jnz   43C700F               ; (4) else -> persistence
//   43C6AAF ...                snapshot branch: AddItemToSnapshotInventory, completion callback
//                              sub_1443E3860 -> sub_14438C480 logs the snapshot line.
// The backpack (200004055172:Container:0) satisfies all four and takes the snapshot branch - that is
// why it already works offline. The Location inventory (14618994950939869184:Location:1105811199)
// fails one of (1)/(3) and falls into persistence, where Site 1's gate used to kill it. After Site 1
// the persistence write "succeeds" into a memory-only authority: the panel shows the item, the
// snapshot stays empty, so closing the panel loses it and a later Move fails at GetGridItem
// ("with 0 items ... doesn't have item requested in rank[...]").
//
// Patches: nop every conditional jump that targets 43C700F. These are policy decisions ("should the
// server own this container?"), and offline there is no server, so the snapshot backend is the only
// live route. (2) is the exception in spirit - it is a generation check, not policy - so it keeps a
// separate switch and can be turned off alone if a stale handle ever needs to stay on the old path.
//
// The FIFTH gate is not patchable here: sub_1445224F0 (CInventoryContainerComponent::StowItem)
// starts with `(*(vtbl+1960))(entity, ...) == 0 || sub_14454F7F0() != 0` and on failure only invokes
// the completion callback with false - it never reaches sub_1403B2450 (the actual move). That is a
// runtime vtable slot, so if a stow still ends in a failed callback after these patches, that call
// site is the next place to look (a detour on sub_1445224F0 is the way in, not a byte write).
//
// Diagnosis table (Game.log after one drag):
//   "Succeeded by adding an item to a snapshot inventory"           -> routed to snapshot
//   "attempting to add ... to persistence"                          -> one of the four exits survived
//   "non dedicated server"                                          -> Site 1 did not apply
//   "AddItemToSnapshotInventory failed" / "Cannot store null Item"   -> snapshot backend refused
//   Store failed with no stow line at all                            -> StowItem's vtbl+1960 gate
// Switches: SCO_STOW_GATE_FIX=0 (Site 1);
//           SCO_STOW_KIND_FIX=0 (4), SCO_STOW_TYPE_FIX=0 (1),
//           SCO_STOW_GEN_FIX=0 (2),  SCO_STOW_AUTH_FIX=0 (3).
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

// Site 2 exits (all four are `jcc 43C700F`): nop the conditional jump so execution falls through
// into the snapshot branch instead of the persistence branch. Same six-byte width, no rel32 left
// dangling.
constexpr uint8_t kNop6[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

// (1) 43C6A56  jz 43C700F  -- node kind 4
constexpr uint8_t kTypeExpect[6] = { 0x0F, 0x84, 0xB3, 0x05, 0x00, 0x00 };
// (2) 43C6A70  jnz 43C700F -- handle generation != node generation
constexpr uint8_t kGenExpect[6]  = { 0x0F, 0x85, 0x99, 0x05, 0x00, 0x00 };
// (3) 43C6A98  jz 43C700F  -- local-authority probe returned 0
constexpr uint8_t kAuthExpect[6] = { 0x0F, 0x84, 0x71, 0x05, 0x00, 0x00 };
// (4) 43C6AA9  jnz 43C700F -- inventory kind != 2
constexpr uint8_t kKindExpect[6] = { 0x0F, 0x85, 0x60, 0x05, 0x00, 0x00 };

const PatchSite kSites[] = {
    { "stow gate (AsyncStowEntity non-dedicated)", 0x43C54A2, kGateExpect, kGatePatch, 6,
      L"SCO_STOW_GATE_FIX" },
    { "stow route 1/4 (node kind 4 -> snapshot)", 0x43C6A56, kTypeExpect, kNop6, 6,
      L"SCO_STOW_TYPE_FIX" },
    { "stow route 2/4 (handle generation -> snapshot)", 0x43C6A70, kGenExpect, kNop6, 6,
      L"SCO_STOW_GEN_FIX" },
    { "stow route 3/4 (local authority -> snapshot)", 0x43C6A98, kAuthExpect, kNop6, 6,
      L"SCO_STOW_AUTH_FIX" },
    { "stow route 4/4 (inventory kind -> snapshot)", 0x43C6AA9, kKindExpect, kNop6, 6,
      L"SCO_STOW_KIND_FIX" },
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

// Applies every stow site. Each one may be disabled independently through its environment switch,
// and each may skip itself on a byte mismatch without touching the others.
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
