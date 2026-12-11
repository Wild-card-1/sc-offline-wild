// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "common.h"

// v20 (VERIFY BRANCH verify-cargo-location): the freight-elevator kiosk's missing authority.
//
// Offline there is no server, so the kiosk request the client produces never gets an answer:
//   * the authority handler (sub_14514FCB0) never runs, so the response object
//     (+0x1488 response id / +0x1490 result code) is never written, and
//   * the event SCEvtNotify_Client_OnFreightElevatorKioskRequestResponseUpdated is therefore never
//     raised, so the client handler (sub_145150390) is never entered,
//   * and every kiosk open then replays the stale +0x1470 "server state update" through the
//     handler's no-response branch, which parks the panel in state 10 (nothing filled, buttons
//     grey, platform stuck at OpenIdle).
// This module supplies exactly the two missing pieces, both with engine functions only:
//   1. UNSTICK (kiosk open): zero the phantom server-state / response echo (+0x1470 / +0x1488 /
//      +0x1490) so the panel's own no-request branch can run and fill the panel.
//   2. LOCAL DELIVER (tail of Client_SendRequest, sub_1450EE4D0): after the engine has finished
//      packing the request into +0x13D0.. and set state=8, write the response echo the authority
//      would have written (+0x1488 = the pending id, +0x1490 = 2 "accepted") and let the engine's
//      own RequestCloseLoadingPlatform (sub_1451FE080) lower the platform. That is the whole
//      "authority accepted a stow" prefix; the rest of the loop (platform -> ClosedIdle -> case 7
//      -> StowEntities -> OnStowCompleted -> code 1) is the engine's own native chain.
//   3. RESPONSE PUMP (tick): deliver the response object to sub_145150390 whenever it becomes
//      non-zero and the panel is in a state that accepts one. That is the event the authority
//      would have raised; we call the engine's own handler, we do not invent a notification.
//      v21: the pump NEVER clears the fields on its own. Clearing +0x1490 while the platform is
//      still moving makes kiosk case 7 take its else branch and call RequestOpen, i.e. the lift
//      bounces straight back up. Only an idle panel (2/3) or the next kiosk open resets them, and
//      an in-flight request is never stomped on open.
//
// Nothing here moves cargo, invents ids, or fakes a success code that the engine did not produce:
// the pump only forwards codes the engine itself wrote into +0x1490.
// Switch: SCO_ELEV_CHAIN=0 disables all three.

// Install the tail call-site patch. Call once from StartOffline(), after InstallGhostContainer().
void InstallElevatorChain();
// Game-thread tick (already throttled by GhostContainerTick): deliver pending responses.
void ElevatorChainTick();
// Called from the kiosk-open detour (ghost_container.cpp) on the game thread, after the bad-state
// lock is cleared and before the content kick is queued.
void ElevatorChainOnKioskOpen(uintptr_t provider);
