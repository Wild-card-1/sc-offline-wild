#pragma once
#include "common.h"

// Hangar manager: the single place that decides which pad a request is given.
//
//   uint64_t ResolveHangar(int shipSize, uint64_t vehicle)
//       shipSize   demand from sub_144B3B5A0: 2 Small, 3/4 Medium, 5 Large, 6 XL
//       vehicle    requesting ship (used to release the assignment once it is stored)
//       return     pad id, 0 = refuse. The pad is committed to this request (dedup table).
//
//   uint64_t HangarProbe(int shipSize)
//       same search, but read-only: the arrival gate uses it to decide whether to let a request
//       through without claiming a pad.
//
//   void HangarReleasePad(uint64_t vehicle)
//       give a committed pad back to the pool when that ship is stored or leaves. Entries also
//       expire after a few seconds so a refused/aborted request cannot leak a pad forever.
//
// Allocation policy: smallest capacity that is >= shipSize (engine sub_1439BFD20), then the first
// registered free pad in that capacity group. No session preference, no IIM reuse change, no
// gateway rotation, no queueing, no replacement -- a full pool refuses the request.
//
// Size semantics (IDA, see docs/q3-entityid-layout.md): ship size is a DEMAND; the pad's docking
// class is *(int*)( *(payload + 0x18) + 0x68 ) with signed >= 0 valid (sub_145ED7870). entity+4 is
// the entity KIND enum (0..4), used only to tell landing pads (KIND 2) from docking tubes.

// Size of a ship: IEntityClass* and / or its vehicle entity id (either may be 0). 0 = unknown.
int HangarShipSize(uintptr_t entityClass, uint64_t vehicleId);

// Capacity of a pad (landing-area entity id). 0 = unknown.
unsigned HangarPadCapacity(uint64_t padId);

// Q4: readiness of one pad for a ship of the given size, on top of the three-state capacity read.
// NotReady = entity db not streamed in / read fault / no asset class (negative) / class below the
// demand (all of these share the Fail return); Occupied = valid docking class that can take the
// ship. The class comes from params+0x68 (sub_145ED7870), never from entity record+4.
enum class PadReadyState : unsigned { NotReady = 0, Empty = 1, Occupied = 2 };
PadReadyState CheckPadReadyState(uint64_t padId, uint32_t shipSize) noexcept;

uint64_t ResolveHangar(int shipSize, uint64_t vehicle);
uint64_t HangarProbe(int shipSize);
void     HangarReleasePad(uint64_t vehicle);
// Free the ATC pad token still bound to this (stored) vehicle id: state -> Free via the engine's
// ChangeTokenState. Call after a successful Store, with AtcTokenFixSuppressed held.
void     HangarFreePadToken(uint64_t vehicle);

// P3: rebind the token still bound to the stored id to the entity just spawned on its pad. The
// unstow takeover skips the engine's own Occupied -> Occupied rebind, so without this the token
// keeps the stored id and the ATC never accepts the live ship (IsVehiclePermittedInArea, no Store
// in the terminal). Matched by VEHICLE (token+0x10 == stored): the fleet side only knows the
// landing-area entity id, while token+0x00 holds the area in pointer form and never matches.
// owner 0 keeps the token's own owner. A token not Occupied, or already holding this vehicle, is
// left alone; no ATC resolvable is logged and skipped.
void     HangarRebindPadToken(uint64_t stored, uint64_t vehicle, uint64_t owner);
bool     HangarManagerEnabled();

// Gate for the retrieve entry, where only the ship's class *name* is known: true when at least one
// registered pad is free (no size filtering is possible there). Logs its own refusal.
bool HangarManagerGateAny(const char* what);

// Gate for the arrival body (called from atc_communication_fix.cpp's landing detour, the only
// detour on 0x51FF5A0). idA is the landing area, idB the player; the ship size is taken from
// whichever of them resolves as a vehicle, then from the ship parked on one of our tokens, then from
// the session cache. A player already parked on their own pad is departing and always allowed.
// false -> drop the request.
bool HangarManagerGateLanding(uintptr_t atc, uint64_t idA, uint64_t idB);

// Detours 0x50B6CF0 (pad predicate) and 0x51FE3D0 (RequestHangarInstance). SCO_HANGAR_MANAGER=0
// leaves both uninstalled and makes every gate allow.
void InstallHangarManager();
