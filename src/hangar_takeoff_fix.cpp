// Hangar take-off fix: "leave pad" must leave as a TakeOffRequest, not a LandRequest.
//
// Why the queued request is a landing request:
//   sub_1451FF5A0 = RequestLanding    writes requestType = 1 at 0x1451FF5E2
//   sub_145203590 = RequestTakingOff  writes requestType = 2 at 0x145203A00
// The hangar "leave pad" action is routed through the landing body, so ATC answers it with
// AlreadyGranted, only the gateway opens, the token stays Occupied and the ship is finally released
// by the 8 s "missing from token" timeout.
//
// Fix: rewrite 1 -> 2 at the single choke point every request passes through.
//   sub_145025080 RVA 0x5025080   copies the stack-built SATCActionRequest into the queued object
//     requestType at +0x18 (uint32)
// It is a plain field-by-field copy, so patching the *source* struct is enough and nothing else in
// the struct has to be understood.
//
// Gate (rewrite only when the player is already parked on their own pad):
//   1. requestType == 1 (LAND)
//   2. a landing token is Occupied (state 4) and carries a non-zero vehicle id
//   3. and that token is provably this request's: its owner is the local player, or its vehicle id
//      appears somewhere in the request struct (the request names the vehicle it is about)
// A real inbound landing has no Occupied token of its own, so it is never touched.
//
// Earlier revisions also required token+0x00 (pad id) to equal request+0x08. That was wrong:
// +0x08 is not the pad, so the compare always failed and the rewrite never fired. The pad is now
// only logged, never used as a condition.
//
// Verified layout (IDA, 4.10.201.48085)
//   ATC registry      qword_14A253578 / xmmword_14A253580, stride 8, entries are ATC objects
//   ATC token lists   +0x3B8/+0x3C0 landing, +0x410/+0x418 docking, +0x448/+0x450 loading
//                     vectors of 16-byte shared_ptr; payload at [p]
//   SATCPermissionToken  +0x00 pad id, +0x08 owner id, +0x10 vehicle id, +0x94 state
//   local player      sub_142E7D150(qword_14A1D7E78, &out), *result = player id
//
// Switch: SCO_HANGAR_TAKEOFF=0 disables the rewrite.
//         SCO_HANGAR_TAKEOFF_DIAG=1 logs every LandRequest the builder sees (first 12).
#include "hooks.h"
#include "common.h"

namespace {

constexpr uintptr_t kRequestBuilderRva = 0x5025080;  // sub_145025080
constexpr uintptr_t kLocalPlayerRva    = 0x2E7D150;  // sub_142E7D150
constexpr uintptr_t kPlayerManagerRva  = 0xA1D7E78;  // qword_14A1D7E78
constexpr uintptr_t kAtcBeginRva       = 0xA253578;  // qword_14A253578
constexpr uintptr_t kAtcEndRva         = 0xA253580;  // xmmword_14A253580

constexpr uintptr_t kRequestTypeOffset = 0x18;  // uint32
constexpr uintptr_t kRequestDumpQwords = 8;     // 0x00 .. 0x38, for vehicle matching / diagnostics

constexpr size_t kTokenLists = 3;
constexpr uintptr_t kTokenBegin[kTokenLists] = {0x3B8, 0x410, 0x448};
constexpr uintptr_t kTokenEnd[kTokenLists]   = {0x3C0, 0x418, 0x450};

constexpr uintptr_t kTokenPadOffset     = 0x00;
constexpr uintptr_t kTokenOwnerOffset   = 0x08;
constexpr uintptr_t kTokenVehicleOffset = 0x10;
constexpr uintptr_t kTokenStateOffset   = 0x94;

constexpr unsigned kStateOccupied  = 4;
constexpr uint32_t kRequestLand    = 1;
constexpr uint32_t kRequestTakeOff = 2;

// mov [rsp+08h], rbx  -- one whole instruction, 5 bytes, followed by "push rdi".
constexpr uint8_t kPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08};
constexpr size_t  kStolen = sizeof(kPrologue);

using BuilderFn     = __int64(__fastcall*)(__int64 dest, __int64 src);
using LocalPlayerFn = __int64(__fastcall*)(__int64 manager, __int64* out);

BuilderFn g_origBuilder = nullptr;

bool           g_enabled   = true;
bool           g_diag      = true;   // first 12 LandRequests only; SCO_HANGAR_TAKEOFF_DIAG=0 hides it
bool           g_installed = false;
volatile LONG  g_rewrites  = 0;
volatile LONG  g_seen      = 0;

uintptr_t ImageBase() {
    return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
}

// Local player id, or 0 when the avatar is not there yet.
uint64_t LocalPlayerId() {
    __try {
        const uintptr_t manager = Rd<uintptr_t>(ImageBase() + kPlayerManagerRva);
        if (!manager) return 0;
        auto fn = reinterpret_cast<LocalPlayerFn>(ImageBase() + kLocalPlayerRva);
        __int64 out = 0;
        const __int64* result = reinterpret_cast<const __int64*>(fn(manager, &out));
        return result ? static_cast<uint64_t>(*result) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Does this vehicle id appear anywhere in the request the body just built? The landing body stores
// the vehicle it is about in the struct, so this ties a token to *this* request without needing to
// know the field offsets.
bool RequestMentionsVehicle(uint64_t src, uint64_t vehicle) {
    if (!vehicle) return false;
    for (uintptr_t i = 0; i < kRequestDumpQwords; ++i) {
        const uint64_t v = Rd<uint64_t>(src + i * 8);
        if (v && (v & kPtrMask) == vehicle) return true;
        if (v && (v & 0xFFFFFFFFFFFFull) == vehicle) return true;
    }
    return false;
}

struct TokenHit {
    bool     found = false;
    uint64_t pad   = 0;
    uint64_t owner = 0;
    uint64_t veh   = 0;
    unsigned state = 0;
};

// Occupied token that belongs to this player, either by owner id or by the vehicle the request
// names. state 4 + a non-zero vehicle means a ship is physically parked on that pad.
TokenHit FindOwnOccupiedToken(uint64_t playerId, uint64_t src) {
    TokenHit hit;
    __try {
        const uintptr_t begin = Rd<uintptr_t>(ImageBase() + kAtcBeginRva);
        const uintptr_t end   = Rd<uintptr_t>(ImageBase() + kAtcEndRva);
        if (!begin || end <= begin || (end - begin) > 0x10000) return hit;

        for (uintptr_t a = begin; a + 8 <= end; a += 8) {
            const uintptr_t atc = Rd<uintptr_t>(a);
            if (!atc) continue;

            for (size_t i = 0; i < kTokenLists; ++i) {
                const uintptr_t tb = Rd<uintptr_t>(atc + kTokenBegin[i]);
                const uintptr_t te = Rd<uintptr_t>(atc + kTokenEnd[i]);
                if (!tb || te <= tb || (te - tb) > 0x40000) continue;

                for (uintptr_t p = tb; p + 16 <= te; p += 16) {
                    const uintptr_t token = Rd<uintptr_t>(p);
                    if (!token) continue;
                    if (Rd<unsigned>(token + kTokenStateOffset) != kStateOccupied) continue;

                    const uint64_t veh = Rd<uint64_t>(token + kTokenVehicleOffset) & kPtrMask;
                    if (!veh) continue;

                    const uint64_t owner = Rd<uint64_t>(token + kTokenOwnerOffset) & kPtrMask;
                    const bool mine = (playerId && owner == playerId) ||
                                      RequestMentionsVehicle(src, veh);
                    if (!mine) continue;

                    hit.found = true;
                    hit.pad   = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
                    hit.owner = owner;
                    hit.veh   = veh;
                    hit.state = kStateOccupied;
                    return hit;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return hit;
}

// rcx = destination SATCActionRequest, rdx = source. Both bodies build the source on the stack and
// hand it here, so the source is writable and still owned by the caller.
__int64 __fastcall Hook_RequestBuilder(__int64 dest, __int64 src) {
    if (g_enabled && g_installed && src) {
        __try {
            uint32_t* const type = reinterpret_cast<uint32_t*>(src + kRequestTypeOffset);
            if (*type == kRequestLand) {
                const uint64_t player = LocalPlayerId();
                const TokenHit hit    = FindOwnOccupiedToken(player, src);

                if (g_diag && InterlockedIncrement(&g_seen) <= 12) {
                    Log("[diag] builder LAND src=0x%llX q0=0x%llX q1=0x%llX q2=0x%llX q4=0x%llX "
                        "player=%llu hit=%d state=%u owner=0x%llX veh=0x%llX pad=0x%llX",
                        static_cast<unsigned long long>(src),
                        static_cast<unsigned long long>(Rd<uint64_t>(src + 0x00)),
                        static_cast<unsigned long long>(Rd<uint64_t>(src + 0x08)),
                        static_cast<unsigned long long>(Rd<uint64_t>(src + 0x10)),
                        static_cast<unsigned long long>(Rd<uint64_t>(src + 0x20)),
                        static_cast<unsigned long long>(player), hit.found ? 1 : 0,
                        hit.state,
                        static_cast<unsigned long long>(hit.owner),
                        static_cast<unsigned long long>(hit.veh),
                        static_cast<unsigned long long>(hit.pad));
                }

                if (hit.found) {
                    *type = kRequestTakeOff;
                    if (InterlockedIncrement(&g_rewrites) <= 12) {
                        Log("[Fix] Hangar takeoff: LandRequest -> TakeOff (tok veh=0x%llX pad=0x%llX "
                            "owner=0x%llX, player %llu)",
                            static_cast<unsigned long long>(hit.veh),
                            static_cast<unsigned long long>(hit.pad),
                            static_cast<unsigned long long>(hit.owner),
                            static_cast<unsigned long long>(player));
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return g_origBuilder(dest, src);
}

}  // namespace

void InstallHangarTakeoffFix() {
    if (g_installed) return;

    wchar_t buf[8] = {};
    if (GetEnvironmentVariableW(L"SCO_HANGAR_TAKEOFF", buf, 8) && buf[0] == L'0') g_enabled = false;
    wchar_t diag[8] = {};
    if (GetEnvironmentVariableW(L"SCO_HANGAR_TAKEOFF_DIAG", diag, 8) && diag[0] == L'0') g_diag = false;

    uintptr_t const base = ImageBase();
    if (!base) {
        Log("[!] hangar takeoff: no game image base");
        return;
    }

    uint8_t* const builder = reinterpret_cast<uint8_t*>(base + kRequestBuilderRva);
    if (memcmp(builder, kPrologue, kStolen) != 0) {
        Log("[!] hangar takeoff: builder prologue mismatch at 0x%p (RVA 0x%llX)",
            static_cast<void*>(builder), static_cast<unsigned long long>(kRequestBuilderRva));
        return;
    }
    if (!HookFunction(builder, kStolen, reinterpret_cast<void*>(&Hook_RequestBuilder),
                      reinterpret_cast<void**>(&g_origBuilder))) {
        Log("[!] hangar takeoff: detour failed at 0x%p", static_cast<void*>(builder));
        return;
    }

    g_installed = true;
    Log("[Fix] Hangar takeoff installed: builder RVA 0x%llX (LandRequest on own Occupied pad -> "
        "TakeOff, %s, diag %s)",
        static_cast<unsigned long long>(kRequestBuilderRva), g_enabled ? "on" : "off",
        g_diag ? "on" : "off");
}
