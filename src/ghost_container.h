#pragma once
#include "common.h"

// Offline ghost container (see analysis/plan/交接_1209_晚间_幽灵容器方案.md).
// Step 1: spawn a native SCArmoryManager entity below the player (the ghost host).
// Step 2: detour the Location config ctor so the Orison Location inventory's ownerId
//         resolves to that real entity -> real InventoryContainerComponent -> 80B item table.
// Both halves are gated by SCO_GHOST_CONTAINER=0; depth/location are tunable via env.
// Once the ghost is alive, RefreshTick() asks the engine to re-read the Location inventory and
// waits for the ctor ACK (10 s per try, 5 tries per ghost id), so the cache stops holding playerGEID.

// Install the ctor detour. Call once from StartOffline(), after the signature rows resolve.
void InstallGhostContainer();
// Game-thread tick: spawn the ghost when the player/zone are live, re-spawn if it unloads.
// Call from OnMainThreadTick(); self-throttled.
void GhostContainerTick();
