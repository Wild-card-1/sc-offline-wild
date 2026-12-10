#pragma once
#include "common.h"

// Offline ghost container (see analysis/plan/交接_1209_晚间_幽灵容器方案.md).
// Step 1: spawn a native SCArmoryManager entity below the player (the ghost host).
// Step 2: detour the Location config ctor so the Orison Location inventory's ownerId
//         resolves to that real entity -> real InventoryContainerComponent -> 80B item table.
// Both halves are gated by SCO_GHOST_CONTAINER=0; depth/location are tunable via env.
// Step 3: bypass the ProcessStoreItem type-check so any item can be stowed offline.
// Step 4 (v12): detour ShowLocationInventory at its entry to record the engine's LIVE locationId.
//         The ctor hook (Step 2) then targets that live loc, so opening the inventory UI once after
//         landing makes the engine's own not-cached -> RequestInventoryData -> QueryInventory chain
//         re-read with ghostId. No snapshot/replay/callback copy: the engine uses live stack params
//         and builds its own callback, so the v10 "replay faulted" and the v11 crash are impossible.
//         Generic for any Location, not just Orison. Trades away "no UI needed" for stability.
// Step 5 (v13): maintain the engine's Location cache cached-flag (node+348). QueryInventory writes
//         ghostId into the node but leaves the flag at 0, so each UI open re-queries and shows an
//         empty snapshot. On UI open we clear the flag if the node still holds playerGEID (forces
//         the engine's own re-query), and restore it to 1 in the tick once the node holds ghostId.
//         One-byte writes under SEH only: no request/callback/r15/control-flow is touched.
// Step 7 (v15): the freight-elevator kiosk panel, which has its own state machine and its own read
//         path (nothing to do with Location). 7a: the panel only fills once provider+0x12C0 leaves
//         2, and only sub_145150390 moves it -- an event raised by the authority's reply, which does
//         not exist offline. We call that same function once per kiosk open from the tick.
//         7b: Client_GetInventoryContent queries entity->vtbl[1]'s SInventoryId (kiosk entity); we
//         re-target that single call site's owner to ghostId so the query lands on the ghost's real
//         container. Call-site patch only -- no prologue relocation inside a 0x1F2C-byte function.
//         Switches: SCO_ELEV_SKIP=0 / SCO_ELEV_GHOST=0.

// Install the ctor detour. Call once from StartOffline(), after the signature rows resolve.
void InstallGhostContainer();
// Game-thread tick: spawn the ghost when the player/zone are live, re-spawn if it unloads.
// Call from OnMainThreadTick(); self-throttled.
void GhostContainerTick();
