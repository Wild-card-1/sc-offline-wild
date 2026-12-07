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
// and the choice is one comparison:
//   43C6A9E  48 8B CB            mov  rcx, rbx        ; the resolved inventory entity
//   43C6AA1  E8 AA EF 06 00      call sub_144435A50   ; its inventory kind
//   43C6AA6  83 F8 02            cmp  eax, 2          ; 2 == player container kind
//   43C6AA9  0F 85 60 05 00 00   jnz  43C700F         ; else -> persistence (needs a real server)
//   43C6AAF  ...                 snapshot branch: AddItemToSnapshotInventory, completion callback
//                                sub_1443E3860 -> sub_14438C480, which logs the snapshot line.
// The backpack (200004055172:Container:0) resolves to kind 2 and takes the snapshot branch - that is
// why it already works offline. The Location inventory (14618994950939869184:Location:1105811199)
// does not, so it falls into persistence and dies at Site 1's gate.
// Patch: 43C6AA9  90 90 90 90 90 90  (drop the "kind != 2" branch)
//   Every stow whose InventoryContainerComponent resolves now takes the local snapshot path.
//   Offline there is no persistence authority at all, so this trades a dead path for a live one.
//   If the component does not resolve, the earlier conjuncts still send it to persistence: the
//   patch cannot invent a route that has no container behind it.
//
// Diagnosis table (Game.log after one drag):
//   "Succeeded by adding an item to a snapshot inventory"           -> Site 2 applied and it worked
//   "attempting to add ... to persistence"                          -> Site 2 did not apply here
//                                                                      (component did not resolve)
//   "non dedicated server"                                          -> Site 1 did not apply
//   "AddItemToSnapshotInventory failed" / "Cannot store null Item"   -> snapshot backend refused
// Switches: SCO_STOW_GATE_FIX=0 (Site 1), SCO_STOW_ROUTE_FIX=0 (Site 2).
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

// Site 2: jnz 43C700F (inventory kind != 2) -> nop.
constexpr uint8_t kRouteExpect[6] = { 0x0F, 0x85, 0x60, 0x05, 0x00, 0x00 };
constexpr uint8_t kRoutePatch[6]  = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

const PatchSite kSites[] = {
    { "stow gate (AsyncStowEntity non-dedicated)", 0x43C54A2, kGateExpect, kGatePatch, 6,
      L"SCO_STOW_GATE_FIX" },
    { "stow route (container kind -> local snapshot)", 0x43C6AA9, kRouteExpect, kRoutePatch, 6,
      L"SCO_STOW_ROUTE_FIX" },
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

// Applies both stow sites. Either one may be disabled independently through its environment switch,
// and either one may skip itself on a byte mismatch without touching the other.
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
