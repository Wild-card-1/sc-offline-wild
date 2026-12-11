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
bool InstallElevatorTake();
bool ElevatorTakeReady();
// Spawn + attach one entry of the ghost snapshot table to `dstComp` (the platform grid container).
// Returns the new entity id, or 0 when nothing was created (the caller then keeps the entry).
uint64_t ElevatorTakeSpawnAttach(uintptr_t dstComp, const uint8_t* entry);
