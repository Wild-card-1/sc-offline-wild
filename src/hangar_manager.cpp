// Hangar manager: the single place that decides which pad a request is given.
//
// Both allocation entries share this module:
//   retrieve  CSCAirTrafficControllerDataManager::RequestHangarInstance  RVA 0x51FE3D0 (detoured here)
//   arrival   RequestLanding                                            RVA 0x51FF5A0 (detoured by
//             atc_communication_fix.cpp, which owns that address; it calls HangarManagerGateLanding)
// The pad the ATC finally takes is steered through
//   FindValidToken's per-pad predicate                                  RVA 0x50B6CF0 (detoured here)
//
// Policy (hangar = a pool of pads, player decoupled from the hangar):
//   * smallest pad capacity that is >= the ship's demand (engine sub_1439BFD20),
//   * inside that capacity group the first registered free pad (a -> 1, b -> 2, c -> 3),
//   * a pad already committed to another request this session is skipped (dedup table),
//   * when that group is full -> refuse; never queue, never replace a parked ship,
//   * a ship bigger than every readable pad capacity -> confirmed refusal (overflow; the
//     engine's own admission would reject it on any pad anyway),
//   * when no pad size can be established at all -> never refuse and never steer (0x51FF5A0 is
//     also the departure body; refusing on a guess would lock the player inside the hangar).
// No session preference, no IIM reuse change, no gateway rotation.
//
// Verified layout (IDA, 4.10.201.48085 / CL 13220821, ImageBase 0x140000000)
//   sub_1403DA8D0(entityId)             ONE argument: entity id -> entity object (calls
//                                       qword_149E68B88->vtbl[38](mgr, id, 0) internally)
//                                       id is pointer encoded, low 48 bits (0xFFFFFFFFFFFF)
//   entity +0x02 uint16                 generation, must equal HIWORD(id) & 0xFFF
//   entity +0x04 uint16                 entity KIND (0..4), NOT a pad size -- see P0 report
//                                       KIND 2 = landing area / pad (Q1: sub_140327240,
//                                       sub_1403271A0, sub_1450B6CF0 all key on ==2; KIND 4 is
//                                       rejected outright by sub_1450B6CF0 / sub_1403271A0)
//                                       docking tubes are a different entity kind: the engine's
//                                       own split is sub_14318AAD0 ("LandingPad object is neither
//                                       a landing pad or a docking tube"), which queries the
//                                       LandingArea component (word_149C6ACE4) first and the
//                                       SCItemDockingTube component (word_149C6ACE8) second.
//   landing area component +0x18        params blob pointer. params+0x68 = asset shipDockingClass
//                                       (int32, >=0 valid, sub_145ED7870; negative on the Orison
//                                       pad family -> geometry fallback). params+0x18 is a
//                                       generic size/sorting tick, NOT a capacity (runtime
//                                       2026-12-03: 1 on all five Orison pads).
//   landing area component +0x20C/210   the FINAL docking class (524/528): InitProperties stores
//                                       the asset class here, or the geometry fallback
//                                       (sub_144B38760 -- max over "LandingPadSize" entries), or
//                                       the "[DOCKING CLASS OVERRIDE]" from the REFERENCED
//                                       entity (this+968) whose params+0x18 is that entity's
//                                       real hangar size. Gameplay reads it via
//                                       sub_145EB9E70(this,1) and compares candidates in
//                                       sub_1431C9E30 -- this is the pad-capacity scale ship
//                                       sizes 2/4/5/6 compare against. The mod reads +0x20C.
//   Q3/Q2: the C++ object base is the EntityId PAYLOAD (id & 0xFFFFFFFFFFFF), for BOTH encodings.
//          Engine virtual calls read [payload] (sub_1451F2AE0@0x1451f2b57, sub_143201580@0x143201b2d)
//          and sub_143474C60 reads *(payload+0x18). EntityFromId (sub_1403DA8D0) returns the
//          identity record ONLY for the record fields (+2 generation, +4 KIND); that record is
//          payload-6 for plain ids but the 16MB-pool region base for tag-encoded ids
//          (HIWORD & 0xF000 != 0, e.g. Orison pads 0x2D9EA0B6C78 HIWORD 0xEA0B --
//          sub_140327240@0x140327289 branches on the tag; CEntitySystem vtable[38]
//          sub_1468B8340 aligns the payload down by sub_14033E0D0(0x2000) = 0x1000000).
//          Therefore record+6 is NOT the object in general; the object is always id & mask.
//          See docs/q3-entityid-layout.md.
//   entity->vtbl[0x20/8]()              IEntityClass*   (same pattern as 0x143201B36)
//   sub_144B3B5A0(class, vehicleId)     ship size: 2/4/5/6, 0 = unknown
//                                       (vehicle entity vtbl+2200 first, class vtbl+664 second)
//   SATCPermissionToken                 +0x00 LandingArea COMPONENT EntityId (pointer-encoded;
//                                       NOT the hangar entity id and NOT a raw object pointer),
//                                       +0x08 owner, +0x10 vehicle, +0x94 state
//                                       state 0 Free, 4 Occupied, 6 Reserved
//   Q2: sub_1451F2AE0 (RegisterLandingArea) queries the "LandingArea" component of the incoming
//       area entity through vtbl+912 and stores that component id in token+0x00 before pushing
//       the token into atc+0x3B8 (sub_14047E830(a1+119,..)). sub_1450B6CF0 / sub_1450D2FB0 /
//       sub_1403A01C0 all resolve it via sub_1403DA8D0 before reading entity+2/+4; the
//       capacity chain sub_145138710 -> sub_143474C60 reads from that resolved component object.
//   ATC token lists                     +0x3B8/+0x3C0 landing, +0x410/+0x418 docking,
//                                       +0x448/+0x450 loading; 16 byte shared_ptr, payload at [p]
//   SATCActionRequest                   +0x00 pad, +0x08 vehicle, +0x10 player, +0x18 type,
//                                       +0x98 IEntityClass* (filled only by the waiting-queue path)
//   ATC registry                        qword_14A253578 / xmmword_14A253580, stride 8
//   local player                        sub_142E7D150(qword_14A1D7E78, &out), *result = player id
//
// Switch: SCO_HANGAR_MANAGER=0 makes every gate allow and installs no detour.
#include "hangar_manager.h"
#include "hooks.h"
#include "common.h"

namespace {

constexpr uintptr_t kAcceptPadRva     = 0x50B6CF0;  // char __fastcall (ctx, tokenRef*)
constexpr uintptr_t kRequestHangarRva = 0x51FE3D0;  // char __fastcall (atc, request, class, notif, origin)
constexpr uintptr_t kEntityRecordRva  = 0x3DA8D0;   // __int64 __fastcall (entityId)
constexpr uintptr_t kShipSizeRva      = 0x4B3B5A0;  // __int64 __fastcall (class, vehicleId)
constexpr uintptr_t kChangeTokenRva   = 0x50D2FB0;  // ChangeTokenState(atc, tokenRef, state, owner, veh, ..)
constexpr uintptr_t kAtcBeginRva      = 0xA253578;  // qword_14A253578
constexpr uintptr_t kAtcEndRva        = 0xA253580;  // xmmword_14A253580
constexpr uintptr_t kLocalPlayerRva   = 0x2E7D150;  // sub_142E7D150
constexpr uintptr_t kPlayerManagerRva = 0xA1D7E78;  // qword_14A1D7E78

constexpr uintptr_t kTokenPadOffset     = 0x00;
constexpr uintptr_t kTokenOwnerOffset   = 0x08;
constexpr uintptr_t kTokenVehicleOffset = 0x10;
constexpr uintptr_t kTokenStateOffset   = 0x94;

constexpr uintptr_t kRequestVehicleOff = 0x08;
constexpr uintptr_t kRequestClassOff   = 0x98;

constexpr uintptr_t kVtblGetClass = 0x20;  // IEntity::GetClass

// identity record +4 (uint16). Q1/Q2: entity KIND, 2 = landing area. Used ONLY as the pool
// membership test (AreaTypeOf); it is NOT a docking class -- sub_145ED7870 keys on KIND==2
// for landing pads of every size.
constexpr uintptr_t kEntityKindOff   = 0x04;
constexpr unsigned  kKindLandingArea = 2;

// C++ object base = EntityId payload (id & 0xFFFFFFFFFFFF) for both id encodings; EntityFromId
// returns the identity record (payload - 6 plain / 16MB region base tag-encoded) and is used
// ONLY for the record fields (generation +2, KIND +4) -- never for the object base.
//   sub_1451F2AE0@0x1451f2b57  mov rax,[r14]      ; r14 = id & mask  (vtable read on payload)
//   sub_140327240@0x14032728e  lea rbx,[r10-6]    ; plain-encoding record only
// LandingArea component object -> params (sub_1403D2B20 = [a1+0x18]) -- diagnostic dump only.
// The decision input is the component's own final docking class:
//   object+0x20C (524)  InitProperties result: asset class (params+0x68 >= 0), else the geometry
//                       fallback sub_144B38760 (max over "LandingPadSize" entries), else the
//                       "[DOCKING CLASS OVERRIDE]" from the REFERENCED entity (this+968 ->
//                       sub_143474C60 of THAT entity's params+0x18). Read through getter
//                       sub_145EB9E70(this,1) and compared across candidates in sub_1431C9E30.
//   params+0x18         generic size/sorting tick, NOT a capacity (runtime 1 on all five Orison
//                       pads -- the P2 regression source). sub_143474C60 is a capacity ONLY when
//                       applied to the referenced entity, never to the pad itself.
constexpr uintptr_t kAreaParamsOff  = 0x18;  // params blob pointer; diagnostic dump only
constexpr uintptr_t kObjectClassOff = 0x20C; // 524: final docking class -- the engine's decision input
constexpr uintptr_t kParamsDockOff  = 0x68;  // asset docking class (negative on Orison); diag only

constexpr size_t kLists = 3;
constexpr uintptr_t kListBegin[kLists] = {0x3B8, 0x410, 0x448};
constexpr uintptr_t kListEnd[kLists]   = {0x3C0, 0x418, 0x450};

constexpr unsigned kStateFree     = 0;
constexpr unsigned kStateReserved = 6;
constexpr unsigned kStateOccupied = 4;
constexpr int      kMaxPads       = 64;
constexpr int      kSkipBudget    = 32;

// whole instructions only: 15 bytes each
constexpr uint8_t kAcceptPrologue[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,  // mov [rsp+10h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x18,  // mov [rsp+18h], rbp
    0x48, 0x89, 0x74, 0x24, 0x20,  // mov [rsp+20h], rsi
};
constexpr uint8_t kRequestPrologue[] = {
    0x4C, 0x89, 0x4C, 0x24, 0x20,  // mov [rsp+20h], r9
    0x4C, 0x89, 0x44, 0x24, 0x18,  // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10,  // mov [rsp+10h], rdx
};

uintptr_t ImageBase() {
    return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
}

// Sanity bound for anything we are about to call through: code lives in the game image.
bool InImage(uintptr_t p) {
    const uintptr_t base = ImageBase();
    return base && p >= base && p < base + 0x20000000;
}

// ---------------------------------------------------------------- size / state readers

// sub_1403DA8D0: id -> IDENTITY RECORD (payload - 6), used only for generation (+2) / KIND (+4).
uintptr_t EntityFromId(uint64_t entityId) {
    if (!entityId) return 0;
    auto resolve = reinterpret_cast<uintptr_t(__fastcall*)(uint64_t)>(ImageBase() + kEntityRecordRva);
    return resolve(entityId & kPtrMask);
}

// The C++ object base the business fields live on is the EntityId payload itself, for both
// encodings (plain: HIWORD & 0xF000 == 0; tag/aux-pool: HIWORD & 0xF000 != 0):
//   sub_1451F2AE0@0x1451f2b57  mov rax,[r14]      ; r14 = id & mask  (vtable on payload)
//   sub_143201580@0x143201b2d  and rcx,r15; mov rax,[rcx]; call [rax+20h]
//   sub_143474C60(sub_145ED7870 input) reads *(payload+0x18)
// The old EntityFromId(id) + 6 reconstruction is WRONG for tag-encoded ids: sub_1403DA8D0 /
// CEntitySystem vtable[38] (sub_1468B8340) returns the 16MB pool region base for them (the
// identity record lives at the region base there, not before the payload), so +6 landed in
// the region header (Orison: 5 distinct ids -> one obj 0x2D9EA000006, vtbl 0, params poison).

// Q1: classify a token's area into a landing pad vs a docking tube/port vs unreadable.
// The engine's own valid-landing-area test (sub_140327240 / sub_1403271A0) resolves the encoded
// id and keys on entity KIND == 2; KIND 4 is rejected outright by sub_1450B6CF0 and
// sub_1403271A0. sub_14318AAD0 splits "LandingArea component" from "SCItemDockingTube component"
// for the exact case where a pad object is neither. Only KIND==2 tokens enter the pad pool;
// docking tubes are excluded. An entity that cannot be resolved yet (database not streamed in)
// is Unknown, kept separate so Q4 can tell "not loaded" from "no such pad".
enum class AreaType : unsigned { Unknown = 0, Landing = 1, Docking = 2 };

AreaType AreaTypeOf(uint64_t areaId) {
    if (!areaId) return AreaType::Unknown;
    __try {
        const uintptr_t entity = EntityFromId(areaId);
        if (!entity) return AreaType::Unknown;   // not streamed in / entity db not ready
        const uint16_t kind = Rd<uint16_t>(entity + kEntityKindOff);
        return kind == kKindLandingArea ? AreaType::Landing : AreaType::Docking;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return AreaType::Unknown;
    }
}

// Pad capacity from the landing area component's FINAL docking class -- the value the engine
// itself compares against ship sizes:
//   object = EntityId payload (id & 0xFFFFFFFFFFFF)
//   class  = *(int*)(object + 0x20C)     InitProperties result (sub_145ED7870): the asset class
//                                        (params+0x68 >= 0), else the geometry fallback
//                                        sub_144B38760 (max over "LandingPadSize" entries), else
//                                        the "[DOCKING CLASS OVERRIDE]" from the REFERENCED
//                                        entity (this+968). Getter sub_145EB9E70(this,1) and the
//                                        candidate comparison sub_1431C9E30 read exactly this.
// Read as SIGNED: >= 0 is a usable value (0 included -- no ship fits, the engine's own admission
// rejects it), a negative value means no class is established -- reported as Zero so the
// aggregate log can tell it from a read failure (Fail). The P2 attempt to decide on
// params+0x18 was wrong: that field is a generic size/sorting tick (1 on all five Orison pads,
// runtime 2026-12-03), not a capacity; sub_143474C60 only yields a capacity when applied to the
// REFERENCED entity, never to the pad itself.
// record+4 is the entity KIND and is deliberately NOT read here; it belongs to AreaTypeOf.
enum class CapState : unsigned { Fail = 0, Zero = 1, Valid = 2 };

// ---- temporary capacity diagnostics (SCO: read-only instrumentation) ----
// One-shot per-tag logs: first 16 fail lines and first 16 ok lines per session.
// Diagnostic only: never feeds a decision, never changes a return value or call order.
volatile LONG g_capDiagFail = 0;
volatile LONG g_capDiagOk   = 0;

// SEH-guarded qword read used only by the diagnostic dump, so the log itself can never fault.
uintptr_t GuardedReadQword(uintptr_t addr) {
    if (!addr) return 0;
    __try {
        return Rd<uintptr_t>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Same, exact 4-byte form, for dword-sized fields (object+0x20C final docking class).
unsigned GuardedReadDword(uintptr_t addr) {
    if (!addr) return 0;
    __try {
        return Rd<unsigned>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Symmetric fail/ok dump with the same fields on both tags. vtbl is [object] (runtime Orison
// family: ImageBase+0x8A0B660), cls is the RAW dword at object+0x20C (the final docking class --
// the decision input), params/dc are the params blob pointer and the RAW qword at params+0x68
// (asset docking class, negative on Orison) -- all read in place under SEH, log never faults.
void LogCapDiag(bool ok, uint64_t padId, uintptr_t object, int sehCode) {
    volatile LONG* slot = ok ? &g_capDiagOk : &g_capDiagFail;
    if (InterlockedIncrement(slot) > 16) return;
    const uintptr_t vtbl   = object ? GuardedReadQword(object) : 0;
    const uintptr_t params = object ? GuardedReadQword(object + kAreaParamsOff) : 0;
    const unsigned  cls    = object ? GuardedReadDword(object + kObjectClassOff) : 0;
    const uintptr_t dc     = params ? GuardedReadQword(params + kParamsDockOff) : 0;
    Log("[HangarMgr] cap %s pad 0x%llX obj 0x%llX vtbl 0x%llX params 0x%llX dc 0x%llX cls %d seh %d",
        ok ? "ok" : "fail",
        static_cast<unsigned long long>(padId),
        static_cast<unsigned long long>(object),
        static_cast<unsigned long long>(vtbl),
        static_cast<unsigned long long>(params),
        static_cast<unsigned long long>(dc),
        static_cast<int>(cls),
        sehCode);
}

CapState ReadPadCapacity(uint64_t padId, unsigned& outCap) {
    outCap = 0;
    if (!padId) {
        LogCapDiag(false, padId, 0, 0);
        return CapState::Fail;
    }
    // Same comparisons, same order, same outcomes as before; the early returns became state
    // assignments only so the single diagnostic log can observe every exit (incl. SEH).
    uintptr_t object = 0;
    DWORD    sehCode = 0;
    CapState state   = CapState::Fail;
    __try {
        object = padId & kPtrMask;                            // payload = object, both id encodings
        if (!object) {
            state = CapState::Fail;
        } else {
            const int32_t padClass = Rd<int32_t>(object + kObjectClassOff);
            if (padClass < 0) {
                state = CapState::Zero;                       // engine: no class established
            } else {
                outCap = static_cast<unsigned>(padClass);
                state   = CapState::Valid;
            }
        }
    } __except (sehCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        state = CapState::Fail;
    }
    // "cap ok" fires on Valid and Zero (both are successful reads; cls shows the final class,
    // negative class = engine "no class established"). Only CapState::Fail logs under "cap fail".
    LogCapDiag(state == CapState::Valid, padId, object, static_cast<int>(sehCode));
    return state;
}

unsigned PadCapacityOf(uint64_t padId) {
    unsigned cap = 0;
    return ReadPadCapacity(padId, cap) == CapState::Valid ? cap : 0;
}

// Q4: pad readiness routing on top of the three-state capacity read.
//   Fail                  -> NotReady   entity db not streamed in, or the read faulted.
//   Zero                  -> NotReady   no class in the asset (negative, geometry case).
//   Valid, cap >= ship    -> Occupied   a slot that can take this ship.
//   Valid, cap <  ship    -> NotReady   merged into the same return; no separate branch.
// None of these states may turn into a hard refusal on its own (see ChoosePad).
enum class PadReadyState : unsigned { NotReady = 0, Empty = 1, Occupied = 2 };

PadReadyState CheckPadReadyState(uint64_t padId, uint32_t shipSize) noexcept {
    if (!padId) return PadReadyState::NotReady;

    uint32_t capacity = 0;
    const CapState state = ReadPadCapacity(padId, capacity);

    if (state == CapState::Fail) return PadReadyState::NotReady;
    if (state == CapState::Zero) return PadReadyState::NotReady;

    return (capacity >= shipSize) ? PadReadyState::Occupied : PadReadyState::NotReady;
}

// IEntityClass* of an entity id through the entity's own vtable -- the exact pattern the game uses
// at 0x143201B36 (mov rax,[entity]; call [rax+20h]) before handing the class to RequestHangarInstance.
uintptr_t ClassFromEntity(uint64_t entityId) {
    if (!entityId) return 0;
    __try {
        const uintptr_t entity = EntityFromId(entityId);
        if (!entity) return 0;
        const uintptr_t vtbl = Rd<uintptr_t>(entity);
        if (!InImage(vtbl)) return 0;
        const uintptr_t getClass = Rd<uintptr_t>(vtbl + kVtblGetClass);
        if (!InImage(getClass)) return 0;
        return reinterpret_cast<uintptr_t(__fastcall*)(uintptr_t)>(getClass)(entity);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Ship size from the game: the vehicle entity is asked first, the class is the fallback, so either
// argument may be 0 as long as the other one is set.
int ShipSizeOf(uintptr_t entityClass, uint64_t vehicleId) {
    if (!entityClass && !vehicleId) return 0;
    __try {
        auto fn = reinterpret_cast<__int64(__fastcall*)(__int64, __int64)>(ImageBase() + kShipSizeRva);
        const __int64 size = fn(static_cast<__int64>(entityClass),
                                static_cast<__int64>(vehicleId & kPtrMask));
        return (size >= 2 && size <= 6) ? static_cast<int>(size) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Last size that could be established, keyed by the vehicle it was established for. The departure
// body (0x51FF5A0) carries no ship id at all, and by then the vehicle entity may be gone.
uint64_t g_cachedVehicle = 0;
int      g_cachedSize    = 0;

void RememberSize(uint64_t vehicleId, int size) {
    if (vehicleId && size) {
        g_cachedVehicle = vehicleId & kPtrMask;
        g_cachedSize    = size;
    }
}

// Ship size with every source a request can offer, in order of trustworthiness.
// `source` receives a short label so the log states which level answered.
int ShipSizeHierarchy(uintptr_t entityClass, uint64_t vehicleId, uintptr_t classFromRequest,
                      const char** source) {
    int size = ShipSizeOf(entityClass, vehicleId);
    if (size) {
        if (source) *source = "class/vehicle";
        RememberSize(vehicleId, size);
        return size;
    }

    // Level 2: the request's own class field. The waiting-queue path fills it, the live paths may not.
    if (classFromRequest) {
        size = ShipSizeOf(classFromRequest, vehicleId);
        if (size) {
            if (source) *source = "request+0x98";
            RememberSize(vehicleId, size);
            return size;
        }
    }

    // Level 3: the vehicle entity still exists but is not an IVehicle yet -> ask it for its class.
    if (vehicleId) {
        const uintptr_t cls = ClassFromEntity(vehicleId);
        if (cls) {
            size = ShipSizeOf(cls, 0);
            if (size) {
                if (source) *source = "vehicle entity class";
                RememberSize(vehicleId, size);
                return size;
            }
        }
        // Level 4: same vehicle, size known a moment ago (store -> retrieve round trip).
        if (g_cachedSize && g_cachedVehicle == (vehicleId & kPtrMask)) {
            if (source) *source = "session cache";
            return g_cachedSize;
        }
    }

    if (source) *source = "unknown";
    return 0;
}

// ---------------------------------------------------------------- ATC / pad enumeration

struct PadRef {
    uint64_t  pad;
    uintptr_t token;
    unsigned  state;
    unsigned  capacity;   // 0 = unknown
    CapState  capState;   // Fail / Zero / Valid, so the chooser can tell them apart
    AreaType  type;       // Q1: only Landing enters the pad pool
};

// Q1 aggregate counts, filled by CollectPads. No per-pad dump: totals only.
struct PadCounts {
    int landing;   // tokens of KIND 2 -> real hangar pads (== number written to out)
    int docking;   // tokens whose area resolves to a non-landing kind (docking tube/port, KIND 4, ...)
    int unknown;   // area id present but entity not resolvable yet (db not streamed in)
};

uintptr_t AtcFromRegistry() {
    __try {
        const uintptr_t begin = Rd<uintptr_t>(ImageBase() + kAtcBeginRva);
        const uintptr_t end   = Rd<uintptr_t>(ImageBase() + kAtcEndRva);
        if (!begin || end <= begin || (end - begin) > 0x10000) return 0;
        for (uintptr_t a = begin; a + 8 <= end; a += 8) {
            const uintptr_t atc = Rd<uintptr_t>(a);
            if (!atc) continue;
            const uintptr_t tbegin = Rd<uintptr_t>(atc + kListBegin[0]);
            const uintptr_t tend   = Rd<uintptr_t>(atc + kListEnd[0]);
            if (tbegin && tend > tbegin) return atc;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

uintptr_t g_scopeAtc = 0;  // ATC the resolution in flight runs against

uintptr_t CurrentAtc() {
    if (g_scopeAtc) return g_scopeAtc;
    return AtcFromRegistry();
}

// Every landing pad over the three token lists. Docking tubes/ports are classified out (Q1)
// and never enter `out`; they are only counted. Returns how many landing pads were written.
int CollectPads(uintptr_t atc, PadRef* out, int cap, PadCounts* counts) {
    PadCounts c = { 0, 0, 0 };
    int n = 0;
    if (!atc || !out) {
        if (counts) *counts = c;
        return 0;
    }
    __try {
        for (size_t i = 0; i < kLists && n < cap; ++i) {
            const uintptr_t begin = Rd<uintptr_t>(atc + kListBegin[i]);
            const uintptr_t end   = Rd<uintptr_t>(atc + kListEnd[i]);
            if (!begin || end <= begin || (end - begin) > 0x40000) continue;
            for (uintptr_t p = begin; p + 16 <= end && n < cap; p += 16) {
                const uintptr_t token = Rd<uintptr_t>(p);
                if (!token) continue;
                const uint64_t pad = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
                const AreaType type = AreaTypeOf(pad);
                if (type == AreaType::Landing) {
                    PadRef& r = out[n];
                    r.token    = token;
                    r.pad      = pad;
                    r.state    = Rd<unsigned>(token + kTokenStateOffset);
                    r.capState = ReadPadCapacity(pad, r.capacity);
                    r.type     = type;
                    ++n;
                    ++c.landing;
                } else if (type == AreaType::Docking) {
                    ++c.docking;
                } else {
                    ++c.unknown;   // not streamed in yet: never refused as "no pad"
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n = 0;
    }
    if (counts) *counts = c;
    return n;
}

uint64_t LocalPlayerId() {
    __try {
        const uintptr_t manager = Rd<uintptr_t>(ImageBase() + kPlayerManagerRva);
        if (!manager) return 0;
        auto fn = reinterpret_cast<__int64(__fastcall*)(__int64, __int64*)>(ImageBase() + kLocalPlayerRva);
        __int64 out = 0;
        const __int64* result = reinterpret_cast<const __int64*>(fn(manager, &out));
        return result ? static_cast<uint64_t>(*result) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The vehicle parked on a token owned by this player (0 = none).
uint64_t OwnedVehicle(uint64_t playerId) {
    __try {
        const uintptr_t begin = Rd<uintptr_t>(ImageBase() + kAtcBeginRva);
        const uintptr_t end   = Rd<uintptr_t>(ImageBase() + kAtcEndRva);
        if (!begin || end <= begin || (end - begin) > 0x10000) return 0;
        for (uintptr_t a = begin; a + 8 <= end; a += 8) {
            const uintptr_t atc = Rd<uintptr_t>(a);
            if (!atc) continue;
            for (size_t i = 0; i < kLists; ++i) {
                const uintptr_t tb = Rd<uintptr_t>(atc + kListBegin[i]);
                const uintptr_t te = Rd<uintptr_t>(atc + kListEnd[i]);
                if (!tb || te <= tb || (te - tb) > 0x40000) continue;
                for (uintptr_t p = tb; p + 16 <= te; p += 16) {
                    const uintptr_t token = Rd<uintptr_t>(p);
                    if (!token) continue;
                    if (Rd<unsigned>(token + kTokenStateOffset) != kStateOccupied) continue;
                    if (playerId && Rd<uint64_t>(token + kTokenOwnerOffset) != playerId) continue;
                    const uint64_t vehicle = Rd<uint64_t>(token + kTokenVehicleOffset) & kPtrMask;
                    if (vehicle) return vehicle;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// True when this player already has a ship parked -- i.e. the request is a departure, not an arrival.
// `padHint` is the landing area the body was handed; when it matches, the answer is certain.
bool OwnedOccupiedPad(uint64_t playerId, uint64_t padHint) {
    const uint64_t want = padHint & kPtrMask;
    __try {
        const uintptr_t begin = Rd<uintptr_t>(ImageBase() + kAtcBeginRva);
        const uintptr_t end   = Rd<uintptr_t>(ImageBase() + kAtcEndRva);
        if (!begin || end <= begin || (end - begin) > 0x10000) return false;
        for (uintptr_t a = begin; a + 8 <= end; a += 8) {
            const uintptr_t atc = Rd<uintptr_t>(a);
            if (!atc) continue;
            for (size_t i = 0; i < kLists; ++i) {
                const uintptr_t tb = Rd<uintptr_t>(atc + kListBegin[i]);
                const uintptr_t te = Rd<uintptr_t>(atc + kListEnd[i]);
                if (!tb || te <= tb || (te - tb) > 0x40000) continue;
                for (uintptr_t p = tb; p + 16 <= te; p += 16) {
                    const uintptr_t token = Rd<uintptr_t>(p);
                    if (!token) continue;
                    if (Rd<unsigned>(token + kTokenStateOffset) != kStateOccupied) continue;
                    if (playerId && Rd<uint64_t>(token + kTokenOwnerOffset) != playerId) continue;
                    if (Rd<uint64_t>(token + kTokenVehicleOffset) == 0) continue;
                    const uint64_t tokenPad = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
                    if (!want || tokenPad == want) return true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Detour state. `g_inRequest` marks the window in which the pad predicate must only accept g_prefPad.
uint64_t  g_prefPad   = 0;
int       g_budget    = 0;
bool      g_inRequest = false;

// Assignment dedup table: pads handed to a request this session, until that ship is stored or the
// entry expires. Without it two clicks in the same frame (state still Free) pick the same pad.
struct Assignment {
    uint64_t pad;
    uint64_t vehicle;
    DWORD    at;
};
Assignment g_assigned[kMaxPads] = {};
int        g_assignedCount     = 0;
constexpr DWORD kAssignTtlMs   = 60000;  // a ship can sit on its pad; TTL only guards lost requests

bool IsAssigned(uint64_t pad) {
    if (!pad) return false;
    const DWORD now = GetTickCount();
    for (int i = 0; i < kMaxPads; ++i) {
        if (g_assigned[i].pad != pad) continue;
        if (g_assigned[i].vehicle && now - g_assigned[i].at < kAssignTtlMs) return true;
        g_assigned[i] = {};   // expired or unowned: give it back
        if (g_assignedCount > 0) --g_assignedCount;
        return false;
    }
    return false;
}

void AssignPad(uint64_t pad, uint64_t vehicle) {
    if (!pad) return;
    for (int i = 0; i < kMaxPads; ++i)
        if (g_assigned[i].pad == pad) {
            g_assigned[i].vehicle = vehicle & kPtrMask;
            g_assigned[i].at      = GetTickCount();
            return;
        }
    if (g_assignedCount >= kMaxPads) return;
    for (int i = 0; i < kMaxPads; ++i)
        if (!g_assigned[i].pad) {
            g_assigned[i] = { pad, vehicle & kPtrMask, GetTickCount() };
            ++g_assignedCount;
            return;
        }
}

volatile LONG g_counter  = 0;
volatile LONG g_refused  = 0;
volatile LONG g_unknown  = 0;
volatile LONG g_sized    = 0;
volatile LONG g_departed = 0;
volatile LONG g_capLog   = 0;

// Set by ChoosePad when no pad had a usable capacity: that is "no data", NOT a confirmed refusal.
// The request hook must then let the game's own first-fit decide (in-game 2026-12-03: treating
// this case as a refusal produced NoPermissionTokens and broke every retrieve).
bool g_chooseIndeterminate = false;

bool g_enabled   = true;
bool g_installed = false;

}  // namespace

// ---------------------------------------------------------------- the decision

namespace {

// Shared chooser. The engine's own rule (sub_1439BFD20) is "smallest capacity >= demand", then the
// first matching gateway; P0 confirmed pads use the same 2/4/5/6 scale. Inside the chosen capacity
// group we take the first registered free pad that is not already committed -- a -> 1, b -> 2,
// c -> 3. `commit` is false for the landing gate, which only inspects.
uint64_t ChoosePad(int shipSize, uint64_t vehicle, bool commit) {
    if (!g_enabled || shipSize <= 0) return 0;
    g_chooseIndeterminate = false;

    const uintptr_t atc = CurrentAtc();
    if (!atc) {
        if (InterlockedIncrement(&g_unknown) <= 16)
            Log("[HangarMgr] no ATC object yet (size %d)", shipSize);
        return 0;
    }

    PadRef pads[kMaxPads];
    PadCounts counts;
    const int n = CollectPads(atc, pads, kMaxPads, &counts);
    if (InterlockedIncrement(&g_counter) <= 8)
        Log("[HangarMgr] ATC tokens: %d landing pads, %d docking, %d unreadable (size %d)",
            counts.landing, counts.docking, counts.unknown, shipSize);

    int capFail = 0, capZero = 0, capOk = 0;
    unsigned maxCap = 0;   // largest readable capacity: the admission bound
    for (int i = 0; i < n; ++i) {
        if (pads[i].capState == CapState::Fail) ++capFail;
        else if (pads[i].capState == CapState::Zero) ++capZero;
        else {
            ++capOk;
            if (pads[i].capacity > maxCap) maxCap = pads[i].capacity;
        }
    }
    if (InterlockedIncrement(&g_capLog) <= 64)   // SCO: temporarily 16 -> 64 for cap diagnostics
        Log("[HangarMgr] pad capacity: %d fail, %d zero, %d ok (size %d)",
            capFail, capZero, capOk, shipSize);

    if (n == 0) {
        if (InterlockedIncrement(&g_unknown) <= 16)
            Log("[HangarMgr] ATC has no landing pad tokens (size %d, %d docking excluded)",
                shipSize, counts.docking);
        return 0;
    }

    int ofGroup = 0, freeOfGroup = 0;
    unsigned best = 0;
    uint64_t chosen = 0;

    // First pass: smallest capacity that can hold this ship.
    for (int i = 0; i < n; ++i) {
        const unsigned cap = pads[i].capacity;
        if (!cap) continue;
        if (static_cast<int>(cap) < shipSize) continue;
        if (!best || cap < best) best = cap;
    }

    if (!best) {
        // No readable capacity can hold this ship -- but the capacity source itself is
        // untrusted (params+0x18 read a flat 1 on every Orison landing pad in-game
        // 2026-12-03 16:51, refusing every retrieve above size 1). This is NOT a confirmed
        // refusal: leave the choice to the game's own first-fit. Hard refusals here broke
        // every retrieve twice (NoPermissionTokens, then the overflow branch).
        g_chooseIndeterminate = true;
        if (InterlockedIncrement(&g_unknown) <= 16)
            Log("[HangarMgr] capacity filter degraded: no readable pad holds size %d "
                "(fail %d, zero %d, ok %d of %d pads, max %u) - not filtering",
                shipSize, capFail, capZero, capOk, n, maxCap);
        return 0;   // no steering: the engine's own first-fit picks the pad
    }

    // Best-fit == candidates sorted by (capacity asc, token order), first usable wins: the two
    // passes below pick the smallest fitting capacity, then the first registered free,
    // uncommitted pad inside it. The engine still lands the ship (FindValidToken runs its own
    // admission on the steered token); we never replace or override its result.
    // Second pass: first free, uncommitted pad in that group, in registration order.
    for (int i = 0; i < n; ++i) {
        const PadRef& r = pads[i];
        if (r.capacity != best) continue;
        ++ofGroup;
        if (r.state != kStateFree) continue;
        if (IsAssigned(r.pad)) continue;
        ++freeOfGroup;
        if (!chosen) chosen = r.pad;
    }

    if (!chosen) {
        if (InterlockedIncrement(&g_refused) <= 16)
            Log("[Fix] All pads of capacity %d are occupied/committed, request refused "
                "(%d pads, %d free, ship size %d)",
                best, ofGroup, freeOfGroup, shipSize);
        return 0;
    }

    if (commit) AssignPad(chosen, vehicle);
    if (g_inRequest && InterlockedIncrement(&g_counter) <= 16)
        Log("[HangarMgr] size %d -> capacity %d -> pad 0x%llX (fit%s)", shipSize, best,
            static_cast<unsigned long long>(chosen), commit ? "" : ", probe");
    return chosen;
}

}  // namespace

// Shared_ptr copy/release for a token list entry, exactly the engine's own pattern in
// ChangeObstructionState's landing-permission walk (IDA 4.10): copy increments the count at
// ctrl+8; release decrements ctrl+8 and, when it was the last owner, runs vtbl[0] then a final
// ctrl+4 decrement (vtbl[1] on that). The token-state setter releases the shared_ptr argument,
// so every call needs a real copy, never the list's own reference.
bool CopyTokenRef(uintptr_t entry, uintptr_t outRef[2]) {
    const uintptr_t ptr  = Rd<uintptr_t>(entry);
    const uintptr_t ctrl = Rd<uintptr_t>(entry + 8);
    if (!ptr) return false;
    if (ctrl) InterlockedIncrement(reinterpret_cast<volatile LONG*>(ctrl + 8));
    outRef[0] = ptr;
    outRef[1] = ctrl;
    return true;
}

void ReleaseTokenRef(const uintptr_t ref[2]) {
    const uintptr_t ctrl = ref[1];
    if (!ctrl) return;
    if (InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(ctrl + 8), -1) == 1) {
        reinterpret_cast<void (**)(uintptr_t)>(ctrl)[0](ctrl);
        if (InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(ctrl + 4), -1) == 1)
            reinterpret_cast<void (**)(uintptr_t)>(ctrl)[1](ctrl);
    }
}

// Proactively free the ATC pad token still bound to a stored ship. The engine's own post-store
// transition (Occupied 4 -> Reserved 6 with the vehicle cleared) is swallowed by the wipe guard
// (services.cpp), which exists to protect in-flight retrieves; the net effect was a pad that
// stayed Occupied forever with a dead vehicle id on it, and FindValidToken accepts state 4
// without an owner check -- every later request landed on that same pad. Called from the Store
// success paths in fleet.cpp; a ghost-Reserved guard in services.cpp keeps a later engine cleanup
// from turning the freed token back into Reserved-with-no-vehicle.
using ChangeTokenStateFn = uintptr_t(__fastcall*)(uintptr_t atc, const uintptr_t* tokenRef, uintptr_t newState,
                                                  uintptr_t owner, uintptr_t vehicle, uintptr_t a6, uintptr_t a7, uintptr_t a8);

void HangarFreePadToken(uint64_t vehicle) {
    if (!vehicle) return;
    static volatile LONG s_lines = 0;
    const uintptr_t atc = CurrentAtc();
    if (!atc) return;
    __try {
        auto changeState = reinterpret_cast<ChangeTokenStateFn>(ImageBase() + kChangeTokenRva);
        for (size_t i = 0; i < kLists; ++i) {
            const uintptr_t begin = Rd<uintptr_t>(atc + kListBegin[i]);
            const uintptr_t end   = Rd<uintptr_t>(atc + kListEnd[i]);
            if (!begin || end <= begin || (end - begin) > 0x40000) continue;
            for (uintptr_t p = begin; p + 16 <= end; p += 16) {
                const uintptr_t token = Rd<uintptr_t>(p);
                if (!token) continue;
                const uint64_t bound = Rd<uint64_t>(token + kTokenVehicleOffset) & kPtrMask;
                const unsigned state = Rd<unsigned>(token + kTokenStateOffset);
                if (bound != vehicle || (state != kStateOccupied && state != kStateReserved)) continue;
                uintptr_t ref[2] = { 0, 0 };
                if (!CopyTokenRef(p, ref)) continue;
                // changeState consumes (releases) the shared_ptr argument, so the +1 from
                // CopyTokenRef balances out here. Releasing again would drop the list's own
                // reference, destroy the token object, and make the engine's later ClearToken
                // dereference freed memory (crash at +0x397D5B).
                changeState(atc, ref, kStateFree, 0, 0, 0, 0, 0);
                if (InterlockedIncrement(&s_lines) <= 16)
                    Log("[HangarMgr] stored 0x%llX: freed its pad token (state %u -> 0)",
                        static_cast<unsigned long long>(vehicle), state);
                return;
            }
        }
        // R2: never return silently -- a missing match means the store released nothing.
        if (InterlockedIncrement(&s_lines) <= 16)
            Log("[Fix] no token for veh=0x%llX", static_cast<unsigned long long>(vehicle));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&s_lines) <= 16)
            Log("[HangarMgr] stored 0x%llX: pad token free faulted", static_cast<unsigned long long>(vehicle));
    }
}

// P3: the rc12/rc14 unstow takeover spawns the ship itself, so the engine's own
// Occupied -> Occupied rebind never runs and the pad token keeps the stored id it was reserved
// with while the live ship carries a new entity id. IsVehiclePermittedInArea then answers
// matchingVehicleId[0] for the new ship (runtime 2026-12-03: the hangar terminal offered no Store
// at all), and the later 4 -> 6 cleanup is re-asserted with that dead stored id. Rebind the token
// that holds this pad to the spawned entity. Same shared_ptr discipline as HangarFreePadToken:
// changeState consumes the copy made by CopyTokenRef, so it must not be released here.
// P3: find the token still bound to the stored id and rebind it to the entity just spawned on
// that pad. Matched by VEHICLE (token+0x10 == stored), not by pad: the fleet side only has the
// engine's landing-area entity id (e.g. HangarLargeTop 200004055802) while token+0x00 holds the
// area in pointer form (0x32F580xxxxx), so a pad-id key never matched (in-game 17:18:54.416).
void HangarRebindPadToken(uint64_t stored, uint64_t vehicle, uint64_t owner) {
    if (!stored || !vehicle) return;
    static volatile LONG s_lines = 0;
    const uintptr_t atc = CurrentAtc();
    if (!atc) {
        if (InterlockedIncrement(&s_lines) <= 16)
            Log("[HangarMgr] P3 rebind skipped: no ATC (stored 0x%llX, vehicle 0x%llX)",
                static_cast<unsigned long long>(stored), static_cast<unsigned long long>(vehicle));
        return;
    }
    __try {
        auto changeState = reinterpret_cast<ChangeTokenStateFn>(ImageBase() + kChangeTokenRva);
        for (size_t i = 0; i < kLists; ++i) {
            const uintptr_t begin = Rd<uintptr_t>(atc + kListBegin[i]);
            const uintptr_t end   = Rd<uintptr_t>(atc + kListEnd[i]);
            if (!begin || end <= begin || (end - begin) > 0x40000) continue;
            for (uintptr_t p = begin; p + 16 <= end; p += 16) {
                const uintptr_t token = Rd<uintptr_t>(p);
                if (!token) continue;
                if ((Rd<uint64_t>(token + kTokenVehicleOffset) & kPtrMask) != (stored & kPtrMask)) continue;
                if (Rd<unsigned>(token + kTokenStateOffset) != kStateOccupied) continue;
                // A token already holding the new id means the engine's own spawn rebound it.
                if ((stored & kPtrMask) == (vehicle & kPtrMask)) return;
                const uint64_t keepOwner = owner ? owner : Rd<uint64_t>(token + kTokenOwnerOffset);
                const uint64_t pad = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
                uintptr_t ref[2] = { 0, 0 };
                if (!CopyTokenRef(p, ref)) continue;
                changeState(atc, ref, kStateOccupied, keepOwner, vehicle, 0, 0, 0);
                if (InterlockedIncrement(&s_lines) <= 16)
                    Log("[HangarMgr] P3 rebind: stored 0x%llX -> vehicle 0x%llX on pad 0x%llX",
                        static_cast<unsigned long long>(stored), static_cast<unsigned long long>(vehicle),
                        static_cast<unsigned long long>(pad));
                return;
            }
        }
        if (InterlockedIncrement(&s_lines) <= 16)
            Log("[HangarMgr] P3 rebind: no Occupied token bound to stored 0x%llX (vehicle 0x%llX)",
                static_cast<unsigned long long>(stored), static_cast<unsigned long long>(vehicle));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&s_lines) <= 16)
            Log("[HangarMgr] P3 rebind: stored 0x%llX faulted", static_cast<unsigned long long>(stored));
    }
}

uint64_t ResolveHangar(int shipSize, uint64_t vehicle) {
    return ChoosePad(shipSize, vehicle, true);
}

uint64_t HangarProbe(int shipSize) {
    return ChoosePad(shipSize, 0, false);
}

void HangarReleasePad(uint64_t vehicle) {
    if (!vehicle) return;
    const uint64_t key = vehicle & kPtrMask;
    for (int i = 0; i < kMaxPads; ++i)
        if (g_assigned[i].pad && g_assigned[i].vehicle == key) {
            g_assigned[i] = {};
            if (g_assignedCount > 0) --g_assignedCount;
        }
}

int HangarShipSize(uintptr_t entityClass, uint64_t vehicleId) {
    return ShipSizeOf(entityClass, vehicleId);
}

unsigned HangarPadCapacity(uint64_t padId) {
    return PadCapacityOf(padId);
}

bool HangarManagerEnabled() {
    return g_enabled;
}

bool HangarManagerGateAny(const char* what) {
    if (!g_enabled) return true;

    const uintptr_t atc = CurrentAtc();
    if (!atc) return true;  // nothing registered yet: not a refusal case

    PadRef pads[kMaxPads];
    PadCounts counts;
    const int n = CollectPads(atc, pads, kMaxPads, &counts);
    if (n == 0) return true;  // no landing pad registered (docking tokens excluded): let the game decide

    int freeCount = 0;
    for (int i = 0; i < n; ++i)
        if (pads[i].state == kStateFree && !IsAssigned(pads[i].pad)) ++freeCount;

    if (freeCount == 0) {
        if (InterlockedIncrement(&g_refused) <= 16)
            Log("[Fix] All pads are occupied, %s refused (%d pads registered)",
                what ? what : "request", n);
        return false;
    }
    return true;
}

bool HangarManagerGateLanding(uintptr_t atc, uint64_t idA, uint64_t idB) {
    if (!g_enabled) return true;

    const uint64_t player = LocalPlayerId();

    // 0x51FF5A0 is also the "leave pad" body. A player who already has a ship parked on their own pad
    // is departing, not arriving: gating that would lock them inside the hangar forever.
    if (OwnedOccupiedPad(player, idA)) {
        if (InterlockedIncrement(&g_departed) <= 16)
            Log("[HangarMgr] landing gate: player already parked (pad hint 0x%llX), departure allowed",
                static_cast<unsigned long long>(idA & kPtrMask));
        return true;
    }

    // The body receives (landing area, player) -- neither is guaranteed to be a vehicle, so try every
    // id it hands us, then the ship actually parked on one of our tokens, then the session cache.
    int size = 0;
    const char* source = "unknown";
    if (idA) size = ShipSizeOf(0, idA);
    if (!size && idB) size = ShipSizeOf(0, idB);
    if (size) source = "landing body id";
    if (!size) {
        const uint64_t vehicle = OwnedVehicle(player);
        if (vehicle) {
            size = ShipSizeOf(0, vehicle);
            if (size) source = "parked vehicle";
        }
    }
    if (!size && g_cachedSize) {
        size   = g_cachedSize;
        source = "session cache";
    }

    if (size == 0) {
        if (InterlockedIncrement(&g_unknown) <= 16)
            Log("[HangarMgr] landing size unknown (0x%llX / 0x%llX), not filtering",
                static_cast<unsigned long long>(idA), static_cast<unsigned long long>(idB));
        return true;
    }

    g_scopeAtc = atc;
    const uint64_t pad = HangarProbe(size);   // inspect only: never claims a pad
    g_scopeAtc = 0;

    if (!pad && !g_chooseIndeterminate) return false;   // confirmed refusal
    // pad == 0 with g_chooseIndeterminate: no steering, let the request through

    if (InterlockedIncrement(&g_sized) <= 64)
        Log("[HangarMgr] landing size %d from %s -> pad 0x%llX", size, source,
            static_cast<unsigned long long>(pad));
    return true;
}

// ---------------------------------------------------------------- the two detours

namespace {

using AcceptFn        = char(__fastcall*)(uintptr_t ctx, uintptr_t tokenRef);
using RequestHangarFn = char(__fastcall*)(uintptr_t atc, const void* request, uintptr_t entityClass,
                                          void* notification, int origin);

AcceptFn        g_origAccept        = nullptr;
RequestHangarFn g_origRequestHangar = nullptr;

// FindValidToken's per-pad predicate: 0 accepts this pad, 1 keeps looking.
char __fastcall Hook_AcceptPad(uintptr_t ctx, uintptr_t tokenRef) {
    uint64_t pad = 0;
    __try {
        const uintptr_t token = tokenRef ? Rd<uintptr_t>(tokenRef) : 0;
        if (token) pad = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    // Inside our own RequestHangarInstance: walk past every pad except the resolved one.
    if (g_inRequest && g_prefPad && pad && pad != g_prefPad && g_budget > 0) {
        --g_budget;
        return 1;
    }

    const char accepted = g_origAccept ? g_origAccept(ctx, tokenRef) : 1;
    return accepted;
}

// RequestHangarInstance: settle the pad before the game runs its own first-fit search.
char __fastcall Hook_RequestHangar(uintptr_t atc, const void* request, uintptr_t entityClass,
                                   void* notification, int origin) {
    uint64_t  vehicle          = 0;
    uintptr_t classFromRequest = 0;
    __try {
        if (request) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(request);
            vehicle          = Rd<uint64_t>(base + kRequestVehicleOff);
            classFromRequest = Rd<uintptr_t>(base + kRequestClassOff);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        vehicle          = 0;
        classFromRequest = 0;
    }

    uint64_t pref = 0;
    if (g_enabled) {
        const char* source = "unknown";
        const int size = ShipSizeHierarchy(entityClass, vehicle, classFromRequest, &source);
        g_scopeAtc = atc;

        if (size == 0) {
            if (InterlockedIncrement(&g_unknown) <= 16)
                Log("[HangarMgr] ship size unknown (class 0x%p, request+0x98 0x%p, vehicle 0x%llX) - "
                    "no size filter this request",
                    reinterpret_cast<void*>(entityClass), reinterpret_cast<void*>(classFromRequest),
                    static_cast<unsigned long long>(vehicle));
            pref = 0;  // no steering: a pad of the wrong size would only be rejected downstream
        } else {
            const uint64_t pad = ResolveHangar(size, vehicle);
            if (!pad && !g_chooseIndeterminate) {
                g_scopeAtc = 0;
                return 0;  // confirmed refusal: every pad of the chosen capacity is occupied
            }
            // pad == 0 with g_chooseIndeterminate: no steering, the game's own first-fit decides
            // (the pad predicate only filters while g_prefPad is nonzero).
            pref = pad;
            if (InterlockedIncrement(&g_sized) <= 64)
                Log("[HangarMgr] size %d from %s -> pad 0x%llX", size, source,
                    static_cast<unsigned long long>(pad));
        }
    }

    g_prefPad   = pref;
    g_budget    = pref ? kSkipBudget : 0;
    g_inRequest = true;
    const char result = g_origRequestHangar ? g_origRequestHangar(atc, request, entityClass,
                                                                 notification, origin)
                                            : 0;
    g_inRequest = false;
    g_prefPad   = 0;
    g_budget    = 0;
    g_scopeAtc  = 0;
    return result;
}

}  // namespace

void InstallHangarManager() {
    if (g_installed) return;

    wchar_t buf[8] = {};
    if (GetEnvironmentVariableW(L"SCO_HANGAR_MANAGER", buf, 8) && buf[0] == L'0') {
        g_enabled = false;
        Log("[HangarMgr] disabled by SCO_HANGAR_MANAGER=0");
        return;
    }

    uint8_t* const base = reinterpret_cast<uint8_t*>(ImageBase());
    if (!base) {
        Log("[!] HangarMgr: no game image base");
        return;
    }

    uint8_t* const accept = base + kAcceptPadRva;
    if (memcmp(accept, kAcceptPrologue, sizeof(kAcceptPrologue)) != 0) {
        Log("[!] HangarMgr: pad predicate prologue mismatch at 0x%p (RVA 0x%llX) - not hooked",
            static_cast<void*>(accept), static_cast<unsigned long long>(kAcceptPadRva));
    } else if (!HookFunction(accept, sizeof(kAcceptPrologue),
                             reinterpret_cast<void*>(&Hook_AcceptPad),
                             reinterpret_cast<void**>(&g_origAccept))) {
        Log("[!] HangarMgr: pad predicate detour failed at 0x%p", static_cast<void*>(accept));
    }

    uint8_t* const request = base + kRequestHangarRva;
    if (memcmp(request, kRequestPrologue, sizeof(kRequestPrologue)) != 0) {
        Log("[!] HangarMgr: RequestHangarInstance prologue mismatch at 0x%p (RVA 0x%llX) - not hooked",
            static_cast<void*>(request), static_cast<unsigned long long>(kRequestHangarRva));
    } else if (!HookFunction(request, sizeof(kRequestPrologue),
                             reinterpret_cast<void*>(&Hook_RequestHangar),
                             reinterpret_cast<void**>(&g_origRequestHangar))) {
        Log("[!] HangarMgr: RequestHangarInstance detour failed at 0x%p", static_cast<void*>(request));
    }

    g_installed = true;
    Log("[HangarMgr] installed: pad predicate RVA 0x%llX, request RVA 0x%llX",
        static_cast<unsigned long long>(kAcceptPadRva),
        static_cast<unsigned long long>(kRequestHangarRva));
}
