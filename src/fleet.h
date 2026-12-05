#pragma once
// Ship terminals (ASOP) offline: the terminal opens its list, Deliver stores a ship at the station,
// Retrieve brings it up on the personal hangar's ship lift, and Store from the hangar terminal takes
// it back down. Sections 5-10 of the research doc "Offline ship terminals (ASOP), ship lifts,
// personal hangars and ATC" (build 4.10.196.36804). Every address is one of sco-core's rows
// (sco/game/asop.h, docs/game/asop.md); each capability group there switches its own part on.
// services.cpp has the hangar half (instances, elevators, ATC tokens).
#include "common.h"

// sc-offline.ini `asop = on|off` (SC_OFFLINE_ASOP from the launcher; unset = on). Off: nothing of
// this module or of services.cpp's hangar module is installed.
bool AsopEnabled();
// sc-offline.ini `asop_fleet_list = game|ships` (SC_OFFLINE_ASOP_FLEET_LIST; unset = game). True with
// ASOP on and `game`: hooks.cpp leaves the game's own ship list alone instead of listing ships.txt.
bool Fleet_UseGameList();

// The rows of one sco::game::asop capability ("asop.terminal") are all OK. Otherwise false, with
// "needs <row> (<STATE>)" in why.
bool AsopCapabilityRows(const char* capability, char* why, size_t n);

// After host resolution (the rows match the game's original bytes, so they are
// resolved before any hook or the OnRequestOpen patch). Installs what each ready group needs.
void ResolveFleetApi();
void LogFleet();       // one [+] / [!] line per feature, for LogStartup
void SetFleetCaps();   // the same readiness as capabilities, for SetFeatureCaps
void ProcessFleet(DWORD now);   // game thread, every 100 ms

// For services.cpp's ATC token hooks; any thread.
// The player's entity id when vehicle is a ship this module retrieved, else 0 (rc20).
uint64_t Fleet_RetrievedShipOwner(uint64_t vehicle);
// A pad token now holds vehicle: a retrieved ship moves to that ATC and pad (rc22).
void Fleet_OnPadVehicle(uint64_t atcEntity, uint64_t padEntity, uint64_t vehicle);
// hooks.cpp: while this module's Retrieve runs, the fleet manager's retrieve leaves the ATC alone
// and runs the game's own code (asking the ATC directly for a ship that isn't stored locks every
// terminal at the station).
bool Fleet_RetrieveActive();
// The hangar instance a retrieved ship was spawned into (0 = unknown). Keyed by the live vehicle
// entity id, which is also what the pad token carries, so the take-off path can find the hangar
// that is about to be emptied.
uint64_t Fleet_PadInstanceFor(uint64_t vehicle);
// True when no retrieve/store/swap is in flight (rc29b semantics: g_retrieving is not a gate).
bool Fleet_RecheckAllowed();
// rc39: what the hangar instance is holding, for the leave-store decision.
//  NoEntry   - this module has no live record of a ship spawned into that instance (an empty pad, or
//              the ship was already stored)
//  NotLinked - a record exists but no candidate's zone chain reaches the instance: either the ship
//              flew out, or it has not been linked to the zone yet (the spawn window)
//  Parked    - at least one candidate is still inside the instance
enum class FleetParked { NoEntry, NotLinked, Parked };
FleetParked Fleet_ParkedState(uint64_t instance);
// rc37: the player left a hangar with one of our ships still parked on its pad. Submit the same
// minimal StoreVehicle the swap path uses (no lift, no pad choice) so the ship is in the ATC's
// vehicles-being-stored list before the engine's unregister stow runs -- that stow is refused
// otherwise ("was not in vehicles-being-stored list") and the ship dies with the instance.
// rc39: candidates that are no longer inside the instance are skipped, not fatal, so one pad holding
// several ships can be emptied by repeated calls. True = one store was submitted.
// `now` is the caller's tick, not GetTickCount(): the record's storedAt is compared against the same
// tick later in this frame, and a storedAt from a later GetTickCount() reads as a negative age.
// Game thread only (services.cpp's leave watch runs there).
bool Fleet_StoreParkedOnLeave(uint64_t instance, DWORD now);
// hooks.cpp's lobby retrieve entry (换船, rc27): arms the swap with the ship the panel asked for.
// Arming only -- the retrieve runs unchanged; fleet.cpp's call-site detour answers the engine's own
// A/B query on the pad's occupant with 0, so the token is overwritten (B) instead of the occupant
// being despawned through the ShardApi (A, dead offline), and the occupant is stored through the
// ordinary store once the platform is shut. No fitting ship / off / unreadable -> nothing armed.
// Game thread only (the hook runs there).
void Fleet_ArmPadSwap(int ship);
