// ATC communication fix: let landing / take-off requests leave the client when the ATC object
// pointer is null (offline session, CATCDebugManager registry empty).
//
// Why the guard has to be patched instead of detoured: 0x1449C25D8 and 0x1449C2C43 are two-byte
// "jz short" branches (74 39 / 74 78). A detour there needs at least five bytes and the branch
// consumes the flags set by the test right before it, so a detour would have to re-create those
// flags. Two separate pieces are therefore used:
//
//   1) NOP the two "ATC pointer == 0 -> skip request" branches (2 bytes each, verified below).
//      Two further guards exist on the same paths (landing area, player id); they are left alone
//      because nothing can stand in for a missing vehicle, and can be removed with
//      SCO_ATC_COMM_FORCE_ALL=1 for diagnostics.
//   2) Detour the two request bodies so RCX is never null when they run.
//
// Step 2 is what makes step 1 safe. sub_1451FF5A0 reads [atc + 0x148] and sub_145203590
// dereferences the object too, so a fabricated pointer such as 0x1 faults on the first call.
// A real CSCAirTrafficControllerDataManager is substituted instead: the last object that reached a
// request body, else the first entry of the ATC registry, else a caller supplied resolver.
//
// Verified in StarCitizen.exe 4.10.201.48085 (ImageBase 0x140000000):
//
//   0x1449C25D3  74 3E   landing : test rbx,rbx  -> skip   (landing area / vehicle id)
//   0x1449C25D8  74 39   landing : test rsi,rsi  -> skip   (ATC pointer, the offline failure)
//   0x1449C2C3E  74 7D   takeoff : cmp [rbp+arg_10],0 -> skip (player id)
//   0x1449C2C43  74 78   takeoff : test rax,rax  -> skip   (ATC pointer, the offline failure)
//
//   0x1451FF5A0  landing  body, first 5 bytes  48 89 5C 24 08  (mov [rsp+08h], rbx)
//   0x145203590  takeoff  body, first 7 bytes  48 8B C4 48 89 48 08  (mov rax,rsp / mov [rax+08h],rcx)
//
// The landing body is shared: the g_ATC_requestLanding console command (0x1449C25FF), the subsumption
// task RequestLandingToATC (0x14332476B) and the vehicle callback (0x1456324CB) all reach it, so the
// entry detour also covers the in-game "request landing" action, not just the debug command.
#include "hooks.h"
#include "common.h"
#include "services.h"

namespace {

// ---------------------------------------------------------------------------------------------
// Guard sites and request bodies
// ---------------------------------------------------------------------------------------------
constexpr uintptr_t kGuardLandingAreaRva  = 0x49C25D3;  // 74 3E
constexpr uintptr_t kGuardLandingAtcRva   = 0x49C25D8;  // 74 39  <- RSI == 0 in an offline session
constexpr uintptr_t kGuardTakeOffPlayerRva = 0x49C2C3E; // 74 7D
constexpr uintptr_t kGuardTakeOffAtcRva   = 0x49C2C43;  // 74 78  <- RAX == 0 in an offline session

constexpr uintptr_t kRequestLandingRva    = 0x51FF5A0;  // sub_1451FF5A0, 0xC4 bytes
constexpr uintptr_t kRequestTakeOffRva    = 0x5203590;  // sub_145203590, 0x588 bytes

// CATCDebugManager::GetATCByName walks this range, stride 8, elements are ATC object pointers.
constexpr uintptr_t kAtcRegistryBeginRva  = 0xA253578;
constexpr uintptr_t kAtcRegistryEndRva    = 0xA253580;

// Whole instructions only: the 5 landing bytes are "mov [rsp+08h], rbx"; the 7 take-off bytes are
// "mov rax, rsp" + "mov [rax+08h], rcx" and stop right before "push rbp".
constexpr uint8_t kLandingPrologue[] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };
constexpr uint8_t kTakeOffPrologue[] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08 };

// sub_1451FF5A0(onBehalfOf /*rcx*/, player /*rdx*/, landingArea /*r8*/, extra /*r9*/)
using RequestLandingFn = void(__fastcall*)(void*, void*, void*, void**);
// sub_145203590(onBehalfOf /*rcx*/, player /*rdx*/, location /*r8*/, ctx /*r9*/, flag, extra, ctx2)
using RequestTakeOffFn = void(__fastcall*)(void*, void*, void*, void*, char, char**, void*);

RequestLandingFn g_origRequestLanding  = nullptr;
RequestTakeOffFn g_origRequestTakeOff  = nullptr;

volatile LONG g_forced       = 0;   // requests that reached a body with a substituted object
volatile LONG g_dropped      = 0;   // requests that had to be dropped (no usable object)
bool          g_installed    = false;
bool          g_disabled     = false;   // SCO_ATC_COMM_FIX=0 restores stock behaviour

void*     g_lastGoodAtc  = nullptr;  // last object that reached a request body
void* (*g_atcResolver)() = nullptr;  // optional: caller supplied fallback

struct GuardPatch {
    const char* name;
    uintptr_t   rva;
    uint8_t     expect[2];
    uint8_t     backup[2];
    bool        applied;
    bool        optIn;   // only patched with SCO_ATC_COMM_FORCE_ALL=1
};

// The two ATC-pointer branches are the offline failure and are always patched: the object can be
// substituted. The two others encode "no landing area / no player", which nothing can stand in for,
// so they stay in place by default; SCO_ATC_COMM_FORCE_ALL=1 removes them for diagnostics only
// (the entry detours still drop a request whose player is null).
GuardPatch g_guards[] = {
    { "landing atc  [0x1449C25D8]",  kGuardLandingAtcRva,   { 0x74, 0x39 }, { 0, 0 }, false, false },
    { "takeoff atc  [0x1449C2C43]",  kGuardTakeOffAtcRva,   { 0x74, 0x78 }, { 0, 0 }, false, false },
    { "landing area [0x1449C25D3]",  kGuardLandingAreaRva,  { 0x74, 0x3E }, { 0, 0 }, false, true  },
    { "takeoff player[0x1449C2C3E]", kGuardTakeOffPlayerRva,{ 0x74, 0x7D }, { 0, 0 }, false, true  },
};

// ---------------------------------------------------------------------------------------------
// Guard patching
// ---------------------------------------------------------------------------------------------
bool PatchGuard(GuardPatch& g, uint8_t* base) {
    uint8_t* p = base + g.rva;
    if (p[0] != g.expect[0] || p[1] != g.expect[1]) {
        Log("[!] ATC comm: %s pattern mismatch at 0x%p (%02X %02X, expected %02X %02X) - skipped",
            g.name, static_cast<void*>(p), p[0], p[1], g.expect[0], g.expect[1]);
        return false;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(p, 2, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        Log("[!] ATC comm: %s VirtualProtect failed (%lu) at 0x%p", g.name, GetLastError(),
            static_cast<void*>(p));
        return false;
    }

    g.backup[0] = p[0];
    g.backup[1] = p[1];
    p[0] = 0x90;
    p[1] = 0x90;

    VirtualProtect(p, 2, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), p, 2);

    g.applied = true;
    Log("[Fix] ATC comm: %s guard removed at 0x%p (%02X %02X -> 90 90)", g.name,
        static_cast<void*>(p), g.backup[0], g.backup[1]);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Substitute object lookup
// ---------------------------------------------------------------------------------------------
// The object is a live game allocation: a wrong or stale pointer takes the process down inside the
// request body, so it has to at least look like a CSCAirTrafficControllerDataManager.
bool LooksLikeGameObject(uint8_t* base, void* candidate) {
    if (!candidate) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(candidate);

    MEMORY_BASIC_INFORMATION info = {};
    if (!VirtualQuery(candidate, &info, sizeof(info))) return false;
    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    if (addr + sizeof(void*) > regionEnd) return false;

    __try {
        const uintptr_t vtable = *reinterpret_cast<uintptr_t*>(candidate);
        const uintptr_t imageBase = reinterpret_cast<uintptr_t>(base);
        return vtable >= imageBase && vtable < imageBase + 0x20000000u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* ResolveAtcObject(uint8_t* base) {
    if (LooksLikeGameObject(base, g_lastGoodAtc))
        return g_lastGoodAtc;

    void** begin = nullptr;
    void** end   = nullptr;
    __try {
        begin = *reinterpret_cast<void***>(base + kAtcRegistryBeginRva);
        end   = *reinterpret_cast<void***>(base + kAtcRegistryEndRva);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        begin = nullptr;
        end   = nullptr;
    }

    if (begin && end && end > begin) {
        const size_t count = static_cast<size_t>(end - begin);
        for (size_t i = 0; i < count && i < 64; ++i) {
            if (LooksLikeGameObject(base, begin[i])) {
                Log("[Fix] ATC comm: substitute from registry entry %llu of %llu (0x%p)",
                    static_cast<unsigned long long>(i), static_cast<unsigned long long>(count),
                    begin[i]);
                return begin[i];
            }
        }
        Log("[Fix] ATC comm: registry holds %llu entries, none usable", static_cast<unsigned long long>(count));
    }

    if (g_atcResolver) {
        void* external = g_atcResolver();
        if (LooksLikeGameObject(base, external)) {
            Log("[Fix] ATC comm: substitute from resolver (0x%p)", external);
            return external;
        }
    }

    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Request body detours
// ---------------------------------------------------------------------------------------------
void __fastcall Hook_RequestLanding(void* atc, void* player, void* landingArea, void** extra) {
    if (!g_origRequestLanding) return;

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));

    if (atc) {
        g_lastGoodAtc = atc;
    } else {
        atc = ResolveAtcObject(base);
        if (!atc) {
            if (InterlockedIncrement(&g_dropped) <= 16) {
                Log("[!] ATC comm: landing request dropped, no usable ATC object (player=0x%p area=0x%p)",
                    player, landingArea);
            }
            return;
        }
        if (InterlockedIncrement(&g_forced) <= 16) {
            Log("[Fix] ATC bypassed (RSI=0), forcing request at 0x%p (landing), atc=0x%p player=0x%p area=0x%p",
                static_cast<void*>(base + kRequestLandingRva), atc, player, landingArea);
        }
    }

    if (!player) {
        if (InterlockedIncrement(&g_dropped) <= 16) {
            Log("[!] ATC comm: landing request dropped, player is null (atc=0x%p area=0x%p)",
                atc, landingArea);
        }
        return;
    }

    // rc40: a real landing request wins over any leave sweep armed before it. The sweep's
    // close-doors would otherwise tear the hangar down under the incoming ship.
    // rc41: clear first, then start a fresh 120 s round from this request. Never entering the
    // hangar still reclaims the pad; entering cancels it exactly like an edge-armed round.
    // RETRIEVE deliberately keeps HangarSuspendLeaveStore() only (fleet.cpp) -- its lobby 120 s
    // behaviour is intended, not a bug.
    HangarRearmLeaveStoreOnRequest();

    // Pad choice runs the engine's native FindValidToken first-fit again (the best-fit gate
    // that used to sit here was archived, see docs/hangar-bestfit-archived.md): forward
    // the landing request unchanged.
    g_origRequestLanding(atc, player, landingArea, extra);
}

void __fastcall Hook_RequestTakeOff(void* atc, void* player, void* location, void* ctx,
                                    char flag, char** extra, void* ctx2) {
    if (!g_origRequestTakeOff) return;

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));

    if (atc) {
        g_lastGoodAtc = atc;
    } else {
        atc = ResolveAtcObject(base);
        if (!atc) {
            if (InterlockedIncrement(&g_dropped) <= 16) {
                Log("[!] ATC comm: takeoff request dropped, no usable ATC object (player=0x%p)",
                    player);
            }
            return;
        }
        if (InterlockedIncrement(&g_forced) <= 16) {
            Log("[Fix] ATC bypassed (RBX=0), forcing request at 0x%p (takeoff), atc=0x%p player=0x%p",
                static_cast<void*>(base + kRequestTakeOffRva), atc, player);
        }
    }

    if (!player) {
        if (InterlockedIncrement(&g_dropped) <= 16) {
            Log("[!] ATC comm: takeoff request dropped, player is null (atc=0x%p)", atc);
        }
        return;
    }

    g_origRequestTakeOff(atc, player, location, ctx, flag, extra, ctx2);
}

}  // namespace

// Optional: hand over an ATC object found by other means when cache and registry are both empty.
void SetAtcSubstituteResolver(void* (*fn)()) {
    g_atcResolver = fn;
}

void InstallAtcCommunicationFix() {
    if (g_installed) return;

    wchar_t switchBuf[8] = {};
    g_disabled = GetEnvironmentVariableW(L"SCO_ATC_COMM_FIX", switchBuf, 8) != 0
              && switchBuf[0] == L'0';
    if (g_disabled) {
        Log("[Fix] ATC comm: disabled by SCO_ATC_COMM_FIX=0");
        return;
    }

    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) {
        Log("[!] ATC comm: no game image base");
        return;
    }

    // Step 1: stop the "value == 0 -> skip request" branches from skipping the call.
    wchar_t forceBuf[8] = {};
    const bool forceAll = GetEnvironmentVariableW(L"SCO_ATC_COMM_FORCE_ALL", forceBuf, 8) != 0
                       && forceBuf[0] == L'1';
    int guardsApplied = 0;
    for (GuardPatch& g : g_guards) {
        if (g.optIn && !forceAll) continue;
        if (PatchGuard(g, base)) ++guardsApplied;
    }
    if (forceAll)
        Log("[Fix] ATC comm: SCO_ATC_COMM_FORCE_ALL=1, area/player guards removed as well");

    // Step 2: the request bodies must never see RCX == 0.
    uint8_t* landing = base + kRequestLandingRva;
    if (memcmp(landing, kLandingPrologue, sizeof(kLandingPrologue)) != 0) {
        Log("[!] ATC comm: landing body prologue mismatch at 0x%p (RVA 0x%llX) - not hooked",
            static_cast<void*>(landing), static_cast<unsigned long long>(kRequestLandingRva));
    } else if (!HookFunction(landing, sizeof(kLandingPrologue),
                             reinterpret_cast<void*>(&Hook_RequestLanding),
                             reinterpret_cast<void**>(&g_origRequestLanding))) {
        Log("[!] ATC comm: landing detour install failed at 0x%p", static_cast<void*>(landing));
    }

    uint8_t* takeOff = base + kRequestTakeOffRva;
    if (memcmp(takeOff, kTakeOffPrologue, sizeof(kTakeOffPrologue)) != 0) {
        Log("[!] ATC comm: takeoff body prologue mismatch at 0x%p (RVA 0x%llX) - not hooked",
            static_cast<void*>(takeOff), static_cast<unsigned long long>(kRequestTakeOffRva));
    } else if (!HookFunction(takeOff, sizeof(kTakeOffPrologue),
                             reinterpret_cast<void*>(&Hook_RequestTakeOff),
                             reinterpret_cast<void**>(&g_origRequestTakeOff))) {
        Log("[!] ATC comm: takeoff detour install failed at 0x%p", static_cast<void*>(takeOff));
    }

    g_installed = true;
    Log("[Fix] ATC comm fix installed: landing body 0x%p, takeoff body 0x%p, guards patched %d",
        static_cast<void*>(landing), static_cast<void*>(takeOff), guardsApplied);
}
