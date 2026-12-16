#pragma once
#include <cstdint>

// The engine's warehouse-order answer, taken over offline.
//
// A HaulCargo contract asks the warehouse service to register its orders ("add warehouse orders").
// Offline that service is unimplemented, so the answer is always the failure branch of
// CMissionWarehouseOrderHandler's callback (sub_141BF2700): the order is dropped from the handler's
// map, the mission state is written as failure, and CMissionEntity::DestroyMissionObjectiveMarker
// runs -- the pickup/deliver objectives disappear and the contract can never be finished.
//
// This module answers "registered" instead, for orders that belong to a contract WE accepted, so the
// engine keeps its own objectives and its own map entry, while the boxes themselves are stocked by
// contracts.cpp into the container the player can reach.
//
// SCO_WAREHOUSE_READY=0 turns it off (for the one time the real branch needs to be compared).

bool WarehouseOfflineInstall();     // resolve the callback and hook its ok argument; false = not found
bool WarehouseOfflineActive();
int  WarehouseOfflineReadyCount();  // how many orders were answered "ready" in this session

// Tell the hook that `entityId` is a box we stocked ourselves for a contract, so an engine spawn for
// it is not needed twice. Game thread.
void WarehouseOfflineNoteOwnBox(uint64_t entityId);

// Register the mission entity our contract runs on. The callback hands us this exact component, and
// only missions registered here get the "registered" answer -- every other mission keeps the engine's
// own outcome. Called by contracts.cpp when it builds (or joins) a HaulCargo mission.
void WarehouseOfflineNoteMission(uint64_t meId, uint64_t meComponent);
