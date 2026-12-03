// Hangar manager -- pad-token utilities only.
//
// The best-fit pad allocation this module used to own (size hierarchy, capacity reads,
// best-fit ChoosePad, the FindValidToken predicate detour 0x50B6CF0, the
// RequestHangarInstance detour 0x51FE3D0, and the retrieve/landing gates) was ARCHIVED
// on 2026-12-03: retrieve/departure pad choice now runs the engine's native
// FindValidToken first-fit, unchanged. See docs/hangar-bestfit-archived.md for the full
// policy, the field map below, and the three in-game failures that led to the rollback.
//
// What remains here is the token tooling the ASOP fixes still need:
//   HangarFreePadToken   Store success path: free the token the wipe guard kept Occupied.
//   HangarRebindPadToken P3: bind the token to the entity the unstow takeover spawned.
// Both walk the ATC token lists directly and call the engine's ChangeTokenState; neither
// steers or filters pad choice.
//
// Verified layout kept for future work (IDA 4.10.201.48085 / CL 13220821, ImageBase 0x140000000):
//   PAD CAPACITY -- what the field actually is (three wrong candidates, one right):
//     * landing area component object+0x20C (524): the FINAL docking class, InitProperties
//       result (sub_145ED7870): the asset class (params+0x68 >= 0), else the geometry
//       fallback sub_144B38760 (max over "LandingPadSize" entries), else the
//       "[DOCKING CLASS OVERRIDE]" from the REFERENCED entity (this+968). Getter
//       sub_145EB9E70(this,1); candidate comparison sub_1431C9E30 reads exactly this.
//       Ship sizes 2/4/5/6 (sub_144B3B5A0) compare against this scale.
//     * params+0x68 is only the ASSET value (int32; negative on the whole Orison pad
//       family -> geometry fallback), NOT the decision input.
//     * params+0x18 is a generic size/sorting tick (float, reads 1.0 on all five Orison
//       pads), NOT a capacity -- sub_143474C60 yields a size only when applied to the
//       REFERENCED entity, never to the pad itself.
//   EntityId two-layer semantics: the C++ object base is the EntityId PAYLOAD
//   (id & 0xFFFFFFFFFFFF) for both encodings (vtable reads: sub_1451F2AE0@0x1451f2b57,
//   sub_143201580@0x143201b2d). EntityFromId (sub_1403DA8D0) returns the IDENTITY RECORD
//   (payload-6 plain ids; the 16MB pool region base for tag-encoded ids, HIWORD & 0xF000
//   != 0 -- e.g. Orison pads) and is only valid for record fields (+2 generation, +4 KIND,
//   KIND 2 = landing area). record+6 is NOT the object in general. See
//   docs/q3-entityid-layout.md.
//   SATCPermissionToken: +0x00 LandingArea COMPONENT EntityId (pointer-encoded; NOT the
//       hangar entity id and NOT a raw object pointer), +0x08 owner, +0x10 vehicle,
//       +0x94 state (0 Free, 3 PlayerChangingShip, 4 Occupied, 6 Reserved).
//       Token+0x00 and the fleet-side landing-area entity id are DIFFERENT encodings of
//       the same area and never compare equal (P3, 2026-12-03 17:18) -- match tokens by
//       vehicle/owner, never by pad id.
//   ATC token lists: +0x3B8/+0x3C0 landing, +0x410/+0x418 docking, +0x448/+0x450 loading;
//       16-byte shared_ptr entries, payload at [p]; ATC registry qword_14A253578 /
//       xmmword_14A253580, stride 8.
//   Engine-native pad choice (FindValidToken): a pad occupied by the SAME player that can
//   hold the new ship is offered as ChangingShipOnPad (offline this flow dies in
//   ATC_CleanupFailed_ShardApiUnavailable -- "Not storing" the parked ship); a pad too
//   small for the new ship is skipped, so a larger ship always opens another pad. First
//   fit otherwise.
//   changeState consumes (releases) the shared_ptr argument: every call needs a fresh
//   CopyTokenRef, and releasing again would destroy the token (crash +0x397D5B).
#include "hangar_manager.h"
#include "hooks.h"
#include "common.h"

namespace {

constexpr uintptr_t kChangeTokenRva   = 0x50D2FB0;  // ChangeTokenState(atc, tokenRef, state, owner, veh, ..)
constexpr uintptr_t kAtcBeginRva      = 0xA253578;  // qword_14A253578
constexpr uintptr_t kAtcEndRva        = 0xA253580;  // xmmword_14A253580

constexpr uintptr_t kTokenPadOffset     = 0x00;
constexpr uintptr_t kTokenOwnerOffset   = 0x08;
constexpr uintptr_t kTokenVehicleOffset = 0x10;
constexpr uintptr_t kTokenStateOffset   = 0x94;

constexpr size_t kLists = 3;
constexpr uintptr_t kListBegin[kLists] = {0x3B8, 0x410, 0x448};
constexpr uintptr_t kListEnd[kLists]   = {0x3C0, 0x418, 0x450};

constexpr unsigned kStateFree     = 0;
constexpr unsigned kStateReserved = 6;
constexpr unsigned kStateOccupied = 4;

uintptr_t ImageBase() {
    return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
}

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

uintptr_t CurrentAtc() {
    return AtcFromRegistry();
}

// The landing area component object behind a token (token+0x00 is a pointer-encoded EntityId).
// The same base the archived capacity reader and the engine's sub_145EBE920 (+0x3C8) both use;
// q3-entityid-layout.md proved the object is (id & mask) - 6, and Hex-Rays folds that into the
// pointer form already stored in token+0x00, so no further -6 is applied here.
constexpr uintptr_t kObjectDockingClassOff = 0x20C;  // final docking class (2/4/5/6)
constexpr uintptr_t kObjectInteriorRefOff  = 0x3C8;  // referenced interior entity id

// Find the token holding this live vehicle. Shared by the two read-only probes below; returns the
// token object (not the list entry) or 0. Call under __try.
uintptr_t TokenForVehicle(uint64_t vehicle) {
    const uintptr_t atc = CurrentAtc();
    if (!atc) return 0;
    for (size_t i = 0; i < kLists; ++i) {
        const uintptr_t begin = Rd<uintptr_t>(atc + kListBegin[i]);
        const uintptr_t end   = Rd<uintptr_t>(atc + kListEnd[i]);
        if (!begin || end <= begin || (end - begin) > 0x40000) continue;
        for (uintptr_t p = begin; p + 16 <= end; p += 16) {
            const uintptr_t token = Rd<uintptr_t>(p);
            if (!token) continue;
            if ((Rd<uint64_t>(token + kTokenVehicleOffset) & kPtrMask) == (vehicle & kPtrMask)) return token;
        }
    }
    return 0;
}

}  // namespace

// Swap-decision probes. Read-only: no ChangeTokenState, no state writes, no pad steering. Both
// fail open to 0 so callers treat an unreadable value as "fits" (the P2 lesson) / "unknown".
int HangarPadClassOfVehicle(uint64_t vehicle) {
    if (!vehicle) return 0;
    __try {
        const uintptr_t token = TokenForVehicle(vehicle);
        if (!token) return 0;
        const uintptr_t area = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
        if (!area) return 0;
        const int32_t cls = Rd<int32_t>(area + kObjectDockingClassOff);
        return cls >= 0 ? cls : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint64_t HangarPadInteriorRef(uint64_t vehicle) {
    if (!vehicle) return 0;
    __try {
        const uintptr_t token = TokenForVehicle(vehicle);
        if (!token) return 0;
        const uintptr_t area = Rd<uint64_t>(token + kTokenPadOffset) & kPtrMask;
        if (!area) return 0;
        return Rd<uint64_t>(area + kObjectInteriorRefOff) & kPtrMask;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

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
// at all), and the later 4 -> 6 cleanup is re-asserted with that dead stored id.
//
// Find the token still bound to the stored id and rebind it to the entity just spawned on that
// pad. Matched by VEHICLE (token+0x10 == stored), not by pad: the fleet side only has the
// engine's landing-area entity id (e.g. HangarLargeTop 200004055802) while token+0x00 holds the
// area in pointer form (0x32F580xxxxx), so a pad-id key never matched (in-game 17:18:54.416).
// Same shared_ptr discipline as HangarFreePadToken: changeState consumes the copy made by
// CopyTokenRef, so it must not be released here.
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
