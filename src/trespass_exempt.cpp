#include "trespass_exempt.h"
#include "hooks.h"          // HookFunction
#include "sco/caps.h"
#include "sco/game/contracts.h"   // Capabilities / Capability: the contracts.trespass group
#include "sco/signatures.h"

// ---- why this exists ---------------------------------------------------------------------------
// A mission visit is supposed to hand the player a security-clearance token so the area does not
// count as trespassing. Offline that hand-out does not reach the player: the HaulCargo templates
// carry EmptyMission.xml (no token flow node at all), and even a plain Courier run got the player
// shot at. So the exemption is taken at the one place every area visit goes through:
//
//   sub_141A957C0   CTrespassAreaComponent's admission test
//      called only from sub_141AA0D70 (ProcessEvent) and sub_141AAF890 (OnEntityEnterLeaveArea),
//      returns "does entering this area count as trespassing for this entity". It reads the area's
//      +49/+50/+51/+52 configuration bytes and, when a token is required, the player's clearance
//      list. Returning false means "this visit is not trespassing": no hostility event reaches the
//      composite, so no guard is dispatched.
//      Gates, kiosks, item interactions and ATC do not go through this function, so they are
//      untouched.
//
// The rule is three lines long, so the code is too:
//   * a contract is running -> exempt the whole time it runs;
//   * it ends (finished or abandoned) -> exempt for another 10 minutes;
//   * another contract starts inside those 10 minutes -> the clock is dropped, and from then on it
//     is "running" again, so it is exempt the whole time THAT one runs (and 10 minutes after it).
// A contract that is not running and was not running 10 minutes ago is where the engine's own answer
// is used again.

namespace {

// Default 10 minutes, as the player asked.
constexpr DWORD kDefaultGraceMs = 10 * 60 * 1000;

using AdmissionFn = bool(__fastcall*)(int64_t area, int64_t entity, int64_t entityInv, int64_t clearance);

AdmissionFn  g_origAdmission = nullptr;
volatile LONG g_enabled      = 1;
DWORD        g_graceMs       = kDefaultGraceMs;

volatile LONG   g_running     = 0;   // contracts running at the last tick
volatile LONG64 g_graceUntil  = 0;   // GetTickCount64() deadline, set once when the last contract ends
volatile LONG   g_allowedHits = 0;   // admissions answered "no" while exempt (diagnostics)

bool Exempt() {
    if (!g_enabled) return false;
    if (InterlockedCompareExchange(&g_running, 0, 0) > 0) return true;   // a contract is running
    const LONG64 until = InterlockedCompareExchange64(&g_graceUntil, 0, 0);
    return until && static_cast<LONG64>(GetTickCount64()) < until;
}

// The hook runs on whatever thread touched the area component; the state is a couple of atomics.
bool __fastcall AdmissionHook(int64_t area, int64_t entity, int64_t entityInv, int64_t clearance) {
    if (Exempt()) {
        InterlockedIncrement(&g_allowedHits);
        return false;   // not trespassing
    }
    return g_origAdmission ? g_origAdmission(area, entity, entityInv, clearance) : false;
}

void ReadOptions() {
    char buf[32] = {};
    if (GetEnvironmentVariableA("SCO_TRESPASS_EXEMPT", buf, sizeof(buf)) > 0)
        g_enabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_TRESPASS_GRACE", buf, sizeof(buf)) > 0) {
        const long secs = atol(buf);
        if (secs >= 0 && secs <= 86400) g_graceMs = static_cast<DWORD>(secs) * 1000u;
    }
}

}  // namespace

bool TrespassExemptActive() { return Exempt(); }

DWORD TrespassExemptSecondsLeft() {
    if (!g_enabled || InterlockedCompareExchange(&g_running, 0, 0) > 0) return 0;
    const LONG64 until = InterlockedCompareExchange64(&g_graceUntil, 0, 0);
    const LONG64 now   = static_cast<LONG64>(GetTickCount64());
    return until > now ? static_cast<DWORD>((until - now + 999) / 1000) : 0;
}

int TrespassBlockedSinceExemptStart() {
    return static_cast<int>(InterlockedCompareExchange(&g_allowedHits, 0, 0));
}

void TrespassExemptTick(int runningContracts) {
    if (!g_enabled) return;
    const LONG was = InterlockedExchange(&g_running, runningContracts);
    if (runningContracts > 0) {
        // Running: exempt now and for as long as it runs. If the 10 minutes of a previous contract
        // were still counting, they are dropped here -- the new contract replaces that clock.
        InterlockedExchange64(&g_graceUntil, 0);
        if (was <= 0)
            Log("[trespass] exemption ON: %d running contract(s) - no trespassing while they run, "
                "and %lu s after they end", runningContracts,
                static_cast<unsigned long>(g_graceMs / 1000));
        return;
    }
    if (was > 0) {
        // The last contract just ended: 10 minutes start now.
        InterlockedExchange64(&g_graceUntil,
                              static_cast<LONG64>(GetTickCount64()) + static_cast<LONG64>(g_graceMs));
        Log("[trespass] no contract running; exemption lasts another %lu s",
            static_cast<unsigned long>(g_graceMs / 1000));
    }
}

void TrespassExemptInstall() {
    ReadOptions();
    if (!g_enabled) {
        Log("[trespass] disabled (SCO_TRESPASS_EXEMPT=0)");
        return;
    }
    // Resolve sco-core's contracts.trespass group exactly like every other contracts feature: the
    // rows only give addresses, so the group has to resolve before its row is trusted.
    size_t n = 0;
    const sco::game::contracts::Capability* caps = sco::game::contracts::Capabilities(n);
    bool ready = false;
    for (size_t i = 0; i < n && !ready; ++i) {
        if (strcmp(caps[i].name, "contracts.trespass") != 0) continue;
        ready = sco::caps::SetFromSignatures(caps[i].name, caps[i].rows, caps[i].count) == sco::Result::Ok
                && sco::caps::Has(caps[i].name);
    }
    if (!ready) {
        g_enabled = 0;
        Log("[!] trespass: the admission test wasn't found; a contract visit will still count as trespassing");
        return;
    }
    uint8_t* fn = sco::Sig("contracts.trespass_admission");
    if (!fn || !HookFunction(fn, 15, reinterpret_cast<void*>(&AdmissionHook),
                             reinterpret_cast<void**>(&g_origAdmission))) {
        g_enabled = 0;
        g_origAdmission = nullptr;
        Log("[!] trespass: couldn't hook the admission test; a contract visit will still count as trespassing");
        return;
    }
    Log("[trespass] admission test hooked (0x%p): exempt for as long as a contract runs, then %lu s",
        static_cast<void*>(fn), static_cast<unsigned long>(g_graceMs / 1000));
}
