#pragma once
#include "common.h"

// v24: the take direction ("retrieve") cannot use the local snapshot move. Storing works because
// the SOURCE is a real entity -- moving its inventory entry out is enough. Retrieving is the mirror
// image: the DESTINATION is the platform's cargo grid, and a grid entry without a spawned entity is
// invisible and ungrabbable -- worse, CSCLoadingPlatformManager::ValidateAndRepairCargoGrid sees
// "0 entities stowed" on the next raise and dumps the data as an orphan. That is exactly how the
// first successful-looking retrieve lost its crate (Game.log: AsyncQueryEntities result was empty,
// then "still has 0 entities stowed").
//
// So the retrieve has to create the entity and let the engine attach it, in this order:
//   1. spawn a cargo entity of the entry's class on the platform grid
//   2. CInventoryContainerComponent::AttachToOpenInventory(grid, entity, name)
//      -- this inserts the snapshot entry itself, so we must NOT also move the data
//   3. only after 2 returns true, erase the entry from the ghost
// Any failure leaves the ghost entry untouched, so nothing is ever lost.
//
// v28: a freshly spawned entity does not exist in the entity system yet. The engine registers it
// with external systems about 108 ms later, and until then neither the entity system's handle-by-id
// nor the id registry can find it (mod.log: "alive 0"). The verification page already works around
// that by queuing its stow from the game-thread tick; retrieve now uses the same structure:
//   1. spawn + QUEUE the attach, leaving the ghost row in place
//   2. the tick waits until the entity is alive, then attaches with the engine's own call
//   3. only after the attach returns true does the tick erase the ghost row
bool InstallElevatorTake();
bool ElevatorTakeReady();
// Spawn one entity for `entry` and queue its attach to `dstComp`. `srcMap`/`srcCnt` are the ghost's
// snapshot table and counters; the tick erases `entry`'s id there only after a successful attach.
// Returns false only when even the spawn failed, so the caller can keep the row either way.
bool ElevatorTakeSpawnAttach(uintptr_t dstComp, const uint8_t* entry,
                             uintptr_t srcMap, uintptr_t srcCnt);
// Game-thread tick: attach queued entities once they are really usable. Call next to the shop's
// ShopLocalDrainPending().
void ElevatorTakeDrainPending();
