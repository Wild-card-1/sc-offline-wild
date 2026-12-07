// ---------------------------------------------------------------------------------------------
// Stow gate: CInventoryContainerManager::AsyncStowEntity (0x1443C5430 / RVA 0x43C5430).
//
// The function starts by asking whether this session is a dedicated server:
//   43C5494  38 1D 4D 3C AA 05   cmp byte ptr cs:qword_149E690E5+2, bl   ; bl == 0 here
//   43C54A2  0F 85 26 01 00 00   jnz 43C55CE                            ; flag != 0 -> real body
//   43C54A8  ...                else: CigError "AsyncStowEntity failed, function called in a
//                                      non dedicated server." and the move fails
// Offline the flag is always zero, so the body is unreachable and every drag onto a container dies
// with <InventoryStow> "non dedicated server" -> Result[Failed] -> Revert Moves.
//
// This patch rewrites THAT ONE conditional jump into an unconditional one. Scope is exactly this
// function: the flag byte (qword_149E690E5+2) is deliberately NOT written - setting it would open
// every "dedicated server only" path in the image, and this fix is only about stow.
//   43C54A2  E9 27 01 00 00 90   jmp 43C55CE (+ nop)
// rel32 = 0x43C55CE - (0x43C54A2 + 5) = 0x127, hence E9 27 01 00 00.
// The jump lands on 43C55CE = "mov rcx, r15; ...; call sub_1406C26F0", i.e. the body's first
// statement, not the middle of any basic block.
//
// The body keeps its own gates, in execution order, and each one names itself in Game.log:
//   A 43C55E6  sub_1406C26F0(SInventoryId) == 0   -> "SInventoryId[$$] is not valid!"
//   B 43C5F40  entity id null / bad handle         -> "at least one entity is null."
//   C 43C5E5B  entity already being removed        -> "already being removed."
//   D 43C5D0B  no attachable component             -> "missing attachable component."
//   E 43C5A29  stowable flags (ROOT set, SPAWNED clear, handle valid)
//                                                  -> "is not stowable. Has flags: ..."
// so if the move still fails past this gate, the message says which condition refused it; the next
// fix goes at that condition only.
// Set SCO_STOW_GATE_FIX=0 to keep the client's original behaviour.
// ---------------------------------------------------------------------------------------------
#include "common.h"

namespace {

constexpr uintptr_t kStowGateRva = 0x43C54A2;  // jnz loc_1443C55CE inside sub_1443C5430
constexpr uint8_t   kExpect[6]   = { 0x0F, 0x85, 0x26, 0x01, 0x00, 0x00 };  // jnz +0x126
constexpr uint8_t   kPatch[6]    = { 0xE9, 0x27, 0x01, 0x00, 0x00, 0x90 };  // jmp +0x127, nop

bool g_stowGateInstalled = false;

}  // namespace

void InstallStowNonDedicatedFix() {
    if (g_stowGateInstalled) return;

    wchar_t switchBuf[8] = {};
    if (GetEnvironmentVariableW(L"SCO_STOW_GATE_FIX", switchBuf, 8) != 0 && switchBuf[0] == L'0') {
        Log("[Fix] stow gate: disabled by SCO_STOW_GATE_FIX=0");
        return;
    }

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) {
        Log("[!] stow gate: no game image base");
        return;
    }

    uint8_t* p = base + kStowGateRva;
    if (memcmp(p, kExpect, sizeof(kExpect)) != 0) {
        Log("[!] stow gate: pattern mismatch at 0x%p (%02X %02X %02X %02X %02X %02X, expected 0F 85 26 01 00 00) - skipped",
            static_cast<void*>(p), p[0], p[1], p[2], p[3], p[4], p[5]);
        return;
    }

    DWORD err = 0;
    if (!WriteCode(p, kPatch, sizeof(kPatch), err)) {
        Log("[!] stow gate: write failed (%lu) at 0x%p", err, static_cast<void*>(p));
        return;
    }

    g_stowGateInstalled = true;
    Log("[Fix] stow gate: 0x%p jnz 43C55CE -> jmp (AsyncStowEntity body reachable without a dedicated server; flag byte untouched)",
        static_cast<void*>(p));
}
