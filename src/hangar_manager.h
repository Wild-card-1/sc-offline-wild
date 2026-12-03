#pragma once
#include "common.h"

// Hangar manager -- pad-token utilities only (since 2026-12-03).
//
// The best-fit pad allocation (ResolveHangar / HangarProbe / HangarReleasePad /
// HangarShipSize / HangarPadCapacity / CheckPadReadyState / the retrieve and landing
// gates / the 0x50B6CF0 + 0x51FE3D0 detours) was archived: retrieve and departure pad
// choice runs the engine's native FindValidToken first-fit. See
// docs/hangar-bestfit-archived.md for the policy, the verified field map (pad capacity =
// landing area component +0x20C, the FINAL docking class) and the in-game failures that
// led to the rollback.

// Free the ATC pad token still bound to this (stored) vehicle id: state -> Free via the
// engine's ChangeTokenState. Call after a successful Store; the ghost-Reserved guard in
// services.cpp keeps a later engine cleanup from re-reserving the freed token.
void     HangarFreePadToken(uint64_t vehicle);

// P3: rebind the token still bound to the stored id to the entity just spawned on its pad. The
// unstow takeover skips the engine's own Occupied -> Occupied rebind, so without this the token
// keeps the stored id and the ATC never accepts the live ship (IsVehiclePermittedInArea, no Store
// in the terminal). Matched by VEHICLE (token+0x10 == stored): the fleet side only knows the
// landing-area entity id, while token+0x00 holds the area in pointer form and never matches.
// owner 0 keeps the token's own owner. A token not Occupied, or already holding this vehicle, is
// left alone; no ATC resolvable is logged and skipped.
void     HangarRebindPadToken(uint64_t stored, uint64_t vehicle, uint64_t owner);
