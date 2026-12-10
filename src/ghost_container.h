#pragma once
#include "common.h"

// Offline ghost container (see analysis/plan/交接_1209_晚间_幽灵容器方案.md).
// Step 1: spawn a native SCArmoryManager entity below the player (the ghost host).
// Step 2: detour the Location config ctor so the Orison Location inventory's ownerId
//         resolves to that real entity -> real InventoryContainerComponent -> 80B item table.
// Both halves are gated by SCO_GHOST_CONTAINER=0; depth/location are tunable via env.
// Step 3: bypass the ProcessStoreItem type-check so any item can be stowed offline.
// Step 4: detour RequestLocationInventory (called on zone entry, not just after 3 failed moves) to
//         capture its args; once the ghost is alive, RefreshTick() replays them through the original
//         so the engine re-queries -> ctor hook swaps owner to ghostId. Waits for the ctor ACK
//         (SCO_GHOST_CONFIRM ms per try, SCO_GHOST_MAXTRY tries per ghost id), so the cache stops
//         holding playerGEID without needing any failed move or manual UI open.

// Install the ctor detour. Call once from StartOffline(), after the signature rows resolve.
void InstallGhostContainer();
// Game-thread tick: spawn the ghost when the player/zone are live, re-spawn if it unloads.
// Call from OnMainThreadTick(); self-throttled.
void GhostContainerTick();
