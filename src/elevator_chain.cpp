// SPDX-License-Identifier: GPL-3.0-only
// See elevator_chain.h for what this is and why.
//
// Field map (provider = CEntityComponentFreightElevatorUIProvider), all confirmed against the
// decompiled authority (sub_14514FCB0), the client handler (sub_145150390) and Client_SendRequest
// (sub_1450EE4D0) in the 2026-12-11 evening session:
//   +0x12C0 (4800) kiosk state          2 = opened idle, 3 = filled/idle, 8 = request sent,
//                                       9 = waiting for the platform, 10 = dead end, 11 = storage
//   +0x13C0 (5056) platform entity id   (CSCLoadingPlatformManager)
//   +0x13D0 (5072) request holder       sub_14040E4E0(+5072) = +5080, the request body
//   +0x13D8 (5080) request type         1 = transfer request (Client_SendRequest forces it)
//   +0x13E0 (5088) request id           ++counter, copied into the response echo
//   +0x13E8 (5096) request mode         0 = stow, 1 = unstow (authority branches on this)
//   +0x13F0 (5104) requester entity id  the player id the request was built with
//   +0x1400 (5120) / +0x1408 (5128)     request vectors the success branch compares
//   +0x1468 (5224) server-state holder  sub_14040E4E0(+5224) = +5232
//   +0x1470 (5232) server state update  0 none, 1 close/lower, 2 unstow, 3 stow
//   +0x1488 (5256) response id          must equal +5088 for the handler to accept it
//   +0x1490 (5264) response code        1 = success, 2 = accepted, 0x10 = ..., others = failure
#include "elevator_chain.h"
#include "hooks.h"

namespace {

// The last call of Client_SendRequest (sub_1450EE4D0): at 0x1450EED08 the engine does
//   lea rcx,[rsi+48h]  ; rsi = provider  -> rcx = provider+72
//   call sub_1450EED40 ; (provider+72, *(provider+4984)) -- walk the loading-platform array
// and then returns. Patching this one E8 (5 bytes) puts us at the exact "request is packed, state
// is 8" instant the 2026-12-11 plan calls the B tail, with the provider recoverable from rcx-72.
constexpr uintptr_t kTailCallRva   = 0x50EED08;   // call sub_1450EED40 inside Client_SendRequest
constexpr uintptr_t kTailFnRva     = 0x50EED40;   // the callee we forward to
constexpr uintptr_t kRespHandlerRva = 0x5150390;  // sub_145150390 response-update handler
constexpr uintptr_t kReqCloseRva   = 0x51FE080;   // sub_1451FE080 RequestCloseLoadingPlatform
constexpr uintptr_t kUnstowRva     = 0x5246020;   // sub_145246020 UnstowEntities (fully local)
constexpr uintptr_t kUnstowDoneRva = 0x51B3850;   // sub_1451B3850 OnUnstowCompleted
constexpr uintptr_t kServerStateRva = 0x5250790;  // sub_145250790 FreightElevatorKioskServerStateUpdate
constexpr size_t    kProvToBase    = 72;          // provider = rcx - 0x48

constexpr size_t kStateOff      = 4800;   // +0x12C0
constexpr size_t kPlatOff       = 5056;   // +0x13C0
constexpr size_t kReqTypeOff    = 5080;   // +0x13D8
constexpr size_t kReqIdOff      = 5088;   // +0x13E0
constexpr size_t kReqModeOff    = 5096;   // +0x13E8
constexpr size_t kReqPlayerOff  = 5104;   // +0x13F0
constexpr size_t kReqAOff       = 5120;   // +0x1400
constexpr size_t kReqBOff       = 5128;   // +0x1408
constexpr size_t kServerStateOff = 5232;  // +0x1470
constexpr size_t kRespIdOff     = 5256;   // +0x1488
constexpr size_t kRespCodeOff   = 5264;   // +0x1490

constexpr uint32_t kStatePanelIdle = 2;   // panel just opened, nothing filled yet
constexpr uint32_t kStateOpenIdle  = 3;   // panel filled and idle
constexpr uint32_t kStateRequest   = 8;
constexpr uint32_t kStateWaiting   = 9;
constexpr uint32_t kStateDeadEnd   = 10;
constexpr uint32_t kStateStorage   = 11;
constexpr uint32_t kStateWaiting16 = 12;
constexpr uint32_t kCodeAccepted   = 2;    // what the authority writes when it takes a request

bool       g_enabled = true;
uintptr_t  g_base    = 0;
uintptr_t  g_imgEnd  = 0;

using SendTailFn   = double(__fastcall*)(uintptr_t self72, uintptr_t arg);
using RespHandlerFn = char(__fastcall*)(uintptr_t provider);
using ReqCloseFn   = char(__fastcall*)(uintptr_t provider);
using UnstowFn     = __int64(__fastcall*)(uintptr_t provider);
using UnstowDoneFn = __int64*(__fastcall*)(uintptr_t provider);
using ServerStateFn = void(__fastcall*)(int* state, int* value);
SendTailFn    g_origTail    = nullptr;
RespHandlerFn g_respHandler = nullptr;
ReqCloseFn    g_reqClose    = nullptr;
UnstowFn      g_unstow      = nullptr;
UnstowDoneFn  g_unstowDone  = nullptr;
ServerStateFn g_serverState = nullptr;

// The kiosk whose panel we are driving. Written on kiosk open, dropped when its request finishes.
volatile LONG64 g_pumpProvider = 0;
uint32_t g_lastState = 0;
uint32_t g_lastCode  = 0;
volatile LONG g_delivers = 0;
// v22: an unstow that had to lower the platform first. The tail arms it; the tick runs it once the
// platform reports ClosedIdle -- the same precondition the authority uses (sub_14514FCB0 only calls
// UnstowEntities when provider+0x13C0's vtbl[1768] == 7).
volatile LONG64 g_pendingUnstow = 0;
constexpr uint32_t kPlatClosedIdle = 7;
constexpr uint32_t kServerStateUnstow = 2;

uintptr_t PumpProvider() {
    return static_cast<uintptr_t>(InterlockedCompareExchange64(&g_pumpProvider, 0, 0));
}

// A freed provider must never be written. The first qword of a live component is its vtable, which
// always lives inside the game image; anything else means the object is gone or we were handed a
// stale pointer, so every read/write path below refuses it.
bool LooksLive(uintptr_t p) {
    if (!p || !g_base || !g_imgEnd) return false;
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(p);
    return vt >= g_base && vt < g_imgEnd;
}

// CSCLoadingPlatformManager state via provider+0x13C0 -> vtbl[1768] (the same getter the authority
// and RequestCloseLoadingPlatform use). 0xFFFFFFFF = no platform, 0xFFFFFFFE = read faulted.
uint32_t PlatformState(uintptr_t p) {
    const uint64_t h = *reinterpret_cast<const uint64_t*>(p + kPlatOff);
    if (!h) return 0xFFFFFFFFu;
    __try { return VCall<uint32_t>(static_cast<uintptr_t>(h & kPtrMask), 1768); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0xFFFFFFFEu; }
}

// The "authority accepted this request" prefix, written where the authority itself writes it:
// the response echo (+0x1488 = the pending id) and the result code (+0x1490 = 2). Then the
// engine's own RequestCloseLoadingPlatform lowers the platform -- the authority does exactly this
// for a stow (sub_14514FCB0: sub_145250790(1) then sub_1451FE080). No cargo is moved here.
void LocalDeliver(uintptr_t p) {
    const uint32_t state  = *reinterpret_cast<const uint32_t*>(p + kStateOff);
    const uint32_t type   = *reinterpret_cast<const uint32_t*>(p + kReqTypeOff);
    const uint32_t mode   = *reinterpret_cast<const uint32_t*>(p + kReqModeOff);
    const uint64_t reqId  = *reinterpret_cast<const uint64_t*>(p + kReqIdOff);
    const uint64_t player = *reinterpret_cast<const uint64_t*>(p + kReqPlayerOff);
    const uint64_t plat   = *reinterpret_cast<const uint64_t*>(p + kPlatOff);
    const uint32_t srv    = *reinterpret_cast<const uint32_t*>(p + kServerStateOff);
    const uint64_t respId = *reinterpret_cast<const uint64_t*>(p + kRespIdOff);
    const uint32_t code   = *reinterpret_cast<const uint32_t*>(p + kRespCodeOff);
    const uint32_t platState = PlatformState(p);

    // The B-tail field table the 2026-12-11 handover asked CE to read. Logged on every request, so
    // the next run answers it from mod.log instead of a breakpoint.
    Log("[elev] B tail: provider=0x%llx state=%u type=%u mode=%u reqId=%llu player=0x%llx "
        "srvState=%u respId=%llu code=%u plat=0x%llx platState=%u",
        static_cast<unsigned long long>(p), state, type, mode,
        static_cast<unsigned long long>(reqId), static_cast<unsigned long long>(player),
        srv, static_cast<unsigned long long>(respId), code,
        static_cast<unsigned long long>(plat), platState);

    if (state != kStateRequest) {
        Log("[elev] local deliver skipped: state=%u (expected %u)", state, kStateRequest);
        return;
    }
    if (!reqId) {
        Log("[elev] local deliver skipped: no pending request id (+0x13E0 == 0)");
        return;
    }
    if (code != 0) {
        Log("[elev] local deliver skipped: a response is already pending (code=%u)", code);
        return;
    }

    if (mode == 0) {
        // Stow: the authority lowers the loading platform first and moves the cargo from the
        // platform's ClosedIdle case (kiosk case 7 -> StowEntities).
        *reinterpret_cast<uint64_t*>(p + kRespIdOff)   = reqId;
        *reinterpret_cast<uint32_t*>(p + kRespCodeOff) = kCodeAccepted;
        Log("[elev] local deliver: response echo id=%llu code=%u (accepted)",
            static_cast<unsigned long long>(reqId), kCodeAccepted);
        const char closed = g_reqClose ? g_reqClose(p) : 0;
        Log("[elev] local deliver: stow -> RequestCloseLoadingPlatform=%s", closed ? "sent" : "refused");
    } else {
        // v22 (store and take are the same chain, see assist/1210-1830): the authority only calls
        // UnstowEntities when the platform is ALREADY ClosedIdle, and nothing in the kiosk listener
        // triggers the take move. So the echo is written when the move is actually issued (in the
        // tick), not here: the panel must not show "transferring" while the lift is still coming
        // down. If the platform is still OpenIdle we lower it now.
        const uint32_t ps = PlatformState(p);
        if (ps != kPlatClosedIdle) {
            const char closed = g_reqClose ? g_reqClose(p) : 0;
            Log("[elev] local deliver: unstow needs ClosedIdle (platform=%u) -> "
                "RequestCloseLoadingPlatform=%s", ps, closed ? "sent" : "refused");
        } else {
            Log("[elev] local deliver: unstow with platform already ClosedIdle");
        }
        InterlockedExchange64(&g_pendingUnstow, static_cast<LONG64>(p));
        Log("[elev] local deliver: unstow armed -- the tick issues sub_145246020 at ClosedIdle");
    }
    InterlockedExchange64(&g_pumpProvider, static_cast<LONG64>(p));
    g_lastState = 0;
    g_lastCode  = 0;
}

// Replacement for `call sub_1450EED40` at 0x1450EED08. Same two arguments, same return address,
// same return value: the engine's platform notify runs first and unchanged, then we deliver.
double __fastcall Hook_SendTail(uintptr_t self72, uintptr_t arg) {
    const double r = g_origTail ? g_origTail(self72, arg) : 0.0;
    if (!g_enabled || !self72) return r;
    const uintptr_t p = self72 - kProvToBase;
    __try {
        if (LooksLive(p)) LocalDeliver(p);
        else Log("[elev] B tail: provider 0x%llx looks dead, deliver skipped",
                 static_cast<unsigned long long>(p));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] elev: local deliver faulted (ignored)");
    }
    return r;
}

}  // namespace

void ElevatorChainOnKioskOpen(uintptr_t provider) {
    if (!g_enabled || !provider) return;
    __try {
        if (!LooksLive(provider)) return;
        const uint32_t state  = *reinterpret_cast<const uint32_t*>(provider + kStateOff);
        const uint32_t srv    = *reinterpret_cast<const uint32_t*>(provider + kServerStateOff);
        const uint64_t respId = *reinterpret_cast<const uint64_t*>(provider + kRespIdOff);
        const uint32_t code   = *reinterpret_cast<const uint32_t*>(provider + kRespCodeOff);
        // Unstick: a request that never got an answer leaves the server-state update and the
        // response echo behind. The handler replays them on open and parks the panel in state 10
        // (empty panel, grey buttons). With them cleared the handler takes its no-request branch
        // (state 3 -> sub_1450EBC40) and fills the panel again.
        // v21: a request that is still IN FLIGHT (8/9/12 with a response code) must not be stomped
        // -- clearing its echo would make kiosk case 7 raise the platform on a stow that is about
        // to complete. Only the idle/closed panel is reset here.
        const bool inFlight = (state == kStateRequest || state == kStateWaiting ||
                               state == kStateWaiting16) && code != 0;
        if (inFlight) {
            Log("[elev] kiosk open: request still in flight (state=%u code=%u respId=%llu) -- left "
                "alone", state, code, static_cast<unsigned long long>(respId));
        } else if (srv || respId || code) {
            *reinterpret_cast<uint32_t*>(provider + kServerStateOff) = 0;
            *reinterpret_cast<uint64_t*>(provider + kRespIdOff)      = 0;
            *reinterpret_cast<uint32_t*>(provider + kRespCodeOff)    = 0;
            Log("[elev] kiosk open: unstuck phantom request (state=%u srvState=%u respId=%llu "
                "code=%u) -> 0", state, srv, static_cast<unsigned long long>(respId), code);
        }
        InterlockedExchange64(&g_pumpProvider, static_cast<LONG64>(provider));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] elev: kiosk-open unstick faulted (ignored)");
    }
}

void ElevatorChainTick() {
    if (!g_enabled) return;

    // v22: run an armed take as soon as the platform reports ClosedIdle. This is the authority's
    // own precondition (sub_14514FCB0 only reaches UnstowEntities when vtbl[1768] == 7), and
    // UnstowEntities itself is fully local: it builds the request and dispatches every selected
    // item through ProcessSingleTransferRequest (Branch B) -- the same call the stow uses, which
    // is why the take hook's snapshot pass moves the items without any server.
    const uintptr_t pu = static_cast<uintptr_t>(
        InterlockedCompareExchange64(&g_pendingUnstow, 0, 0));
    if (pu) {
        __try {
            if (!LooksLive(pu)) {
                InterlockedExchange64(&g_pendingUnstow, 0);
            } else {
                const uint32_t state = *reinterpret_cast<const uint32_t*>(pu + kStateOff);
                const uint32_t code  = *reinterpret_cast<const uint32_t*>(pu + kRespCodeOff);
                const uint64_t reqId = *reinterpret_cast<const uint64_t*>(pu + kReqIdOff);
                const uint32_t ps    = PlatformState(pu);
                const bool live = (state == kStateRequest || state == kStateWaiting) &&
                                  code == 0 && reqId != 0;
                if (!live) {
                    Log("[elev] unstow: request went away (state=%u code=%u reqId=%llu) -- disarm",
                        state, code, static_cast<unsigned long long>(reqId));
                    InterlockedExchange64(&g_pendingUnstow, 0);
                } else if (ps == kPlatClosedIdle) {
                    int two = static_cast<int>(kServerStateUnstow);
                    if (g_serverState)
                        g_serverState(reinterpret_cast<int*>(pu + kServerStateOff), &two);
                    // Echo first, exactly where the authority writes it (+0x1488 id, +0x1490 = 2).
                    *reinterpret_cast<uint64_t*>(pu + kRespIdOff)   = reqId;
                    *reinterpret_cast<uint32_t*>(pu + kRespCodeOff) = kCodeAccepted;
                    Log("[elev] unstow: platform=ClosedIdle -> serverState=%u, echo id=%llu code=%u, "
                        "calling sub_145246020 (UnstowEntities)", kServerStateUnstow,
                        static_cast<unsigned long long>(reqId), kCodeAccepted);
                    if (g_unstow) g_unstow(pu);
                    Log("[elev] unstow: sub_145246020 returned, state=%u code=%u",
                        *reinterpret_cast<const uint32_t*>(pu + kStateOff),
                        *reinterpret_cast<const uint32_t*>(pu + kRespCodeOff));
                    // The CFuture inside UnstowEntities never completes offline: its async
                    // transfer is refused with FAILED_PRECONDITION ("AsyncTransferEntityAggregate
                    // request failed"), so OnUnstowCompleted is never reached even though the
                    // local snapshot pass moved the items. Issue the engine's own completion here
                    // (serverState + RequestOpen, i.e. the platform rises again), then write the
                    // success code so the response pump converges the panel.
                    if (g_unstowDone) {
                        g_unstowDone(pu);
                        Log("[elev] unstow: completion issued (sub_1451B3850 OnUnstowCompleted)");
                    }
                    *reinterpret_cast<uint32_t*>(pu + kRespCodeOff) = 1;   // success
                    Log("[elev] unstow: response echo id=%llu code=1 (success)",
                        static_cast<unsigned long long>(reqId));
                    InterlockedExchange64(&g_pendingUnstow, 0);
                    g_lastState = 0;
                    g_lastCode  = 0;
                } else {
                    static uint32_t lastPs = 0xFFFFFFFFu;
                    if (ps != lastPs) {
                        lastPs = ps;
                        Log("[elev] unstow: waiting for ClosedIdle (platform=%u)", ps);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] elev: unstow tick faulted (ignored)");
            InterlockedExchange64(&g_pendingUnstow, 0);
        }
    }

    const uintptr_t p = PumpProvider();
    if (!p) return;
    __try {
        if (!LooksLive(p)) { InterlockedExchange64(&g_pumpProvider, 0); return; }
        const uint32_t state  = *reinterpret_cast<const uint32_t*>(p + kStateOff);
        const uint32_t code   = *reinterpret_cast<const uint32_t*>(p + kRespCodeOff);
        const uint64_t respId = *reinterpret_cast<const uint64_t*>(p + kRespIdOff);
        const uint64_t reqId  = *reinterpret_cast<const uint64_t*>(p + kReqIdOff);

        if (code == 0) return;   // nothing to deliver

        const bool accepts = (state == kStateRequest || state == kStateWaiting ||
                              state == kStateWaiting16);
        if (!accepts) {
            // v21: NEVER clear here. Clearing the response echo while the platform is still moving
            // is what made the first lowering bounce straight back up: kiosk case 7 reads +0x1490
            // and, with it zeroed, takes its else branch and calls RequestOpen. Only an idle panel
            // (2 = opened, 3 = filled) or the next kiosk open may reset these fields.
            const bool idlePanel = (state == kStateOpenIdle || state == kStatePanelIdle);
            if (idlePanel) {
                Log("[elev] response pump: panel idle (state=%u code=%u respId=%llu reqId=%llu) "
                    "-> fields cleared", state, code, static_cast<unsigned long long>(respId),
                    static_cast<unsigned long long>(reqId));
                *reinterpret_cast<uint32_t*>(p + kRespCodeOff)    = 0;
                *reinterpret_cast<uint64_t*>(p + kRespIdOff)      = 0;
                *reinterpret_cast<uint32_t*>(p + kServerStateOff) = 0;
                InterlockedExchange64(&g_pumpProvider, 0);
                g_lastState = 0;
                g_lastCode  = 0;
                return;
            }
            if (state != g_lastState || code != g_lastCode) {
                g_lastState = state;
                g_lastCode  = code;
                Log("[elev] response pump: state=%u code=%u is not a delivery state -- fields kept "
                    "(the platform may still be moving)", state, code);
            }
            return;
        }
        if (state == g_lastState && code == g_lastCode) return;   // already delivered this pair
        g_lastState = state;
        g_lastCode  = code;
        Log("[elev] response pump: delivering state=%u code=%u respId=%llu reqId=%llu "
            "-> sub_145150390", state, code, static_cast<unsigned long long>(respId),
            static_cast<unsigned long long>(reqId));
        if (g_respHandler) g_respHandler(p);
        if (InterlockedIncrement(&g_delivers) <= 32)
            Log("[elev] response pump: after handler state=%u code=%u",
                *reinterpret_cast<const uint32_t*>(p + kStateOff),
                *reinterpret_cast<const uint32_t*>(p + kRespCodeOff));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] elev: response pump faulted (ignored)");
    }
}

void InstallElevatorChain() {
    char buf[64] = {};
    if (GetEnvironmentVariableA("SCO_ELEV_CHAIN", buf, sizeof(buf)) > 0)
        g_enabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    if (!g_enabled) { Log("[elev] disabled (SCO_ELEV_CHAIN=0)"); return; }

    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] elev: no game image base"); return; }
    g_base = reinterpret_cast<uintptr_t>(base);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    g_imgEnd = g_base + nt->OptionalHeader.SizeOfImage;

    g_respHandler = reinterpret_cast<RespHandlerFn>(g_base + kRespHandlerRva);
    g_reqClose    = reinterpret_cast<ReqCloseFn>(g_base + kReqCloseRva);
    g_unstow      = reinterpret_cast<UnstowFn>(g_base + kUnstowRva);
    g_unstowDone  = reinterpret_cast<UnstowDoneFn>(g_base + kUnstowDoneRva);
    g_serverState = reinterpret_cast<ServerStateFn>(g_base + kServerStateRva);

    uint8_t* const site = base + kTailCallRva;
    const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
    const uintptr_t target = reinterpret_cast<uintptr_t>(site) + 5 +
                             static_cast<uintptr_t>(static_cast<int64_t>(rel));
    if (*site != 0xE8 || target != g_base + kTailFnRva) {
        Log("[!] elev: tail call site mismatch at 0x%p (byte 0x%02X, target 0x%llx) - not patched",
            static_cast<void*>(site), *site, static_cast<unsigned long long>(target));
        return;
    }
    uint8_t* const relay = NearData(14);
    if (!relay) { Log("[!] elev: no relay cave within rel32 of 0x%p", static_cast<void*>(site)); return; }
    uint8_t jmp[14] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_SendTail);
    memcpy(jmp + 6, &fn, sizeof(fn));
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                                (reinterpret_cast<uintptr_t>(site) + 5));
    uint8_t patch[5] = { 0xE8 };
    memcpy(patch + 1, &newRel, sizeof(newRel));
    DWORD err = 0;
    g_origTail = reinterpret_cast<SendTailFn>(g_base + kTailFnRva);
    if (WriteCode(relay, jmp, sizeof(jmp), err) && WriteCode(site, patch, sizeof(patch), err)) {
        Log("[+] elev: B-tail deliver hook installed at 0x%p (RVA 0x50EED08 -> relay 0x%p)",
            static_cast<void*>(site), static_cast<void*>(relay));
    } else {
        Log("[!] elev: B-tail deliver hook write failed (err %lu)", err);
    }
}
