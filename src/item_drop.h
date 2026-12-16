#pragma once
#include "common.h"

// Offline "drag an item to the ground".
//
// The engine's own path cannot work here: dropping to the ground is not an inventory-to-inventory
// move, so CSCLocalPlayerPersonalThoughtComponent::DropItemFromContainerImpl only logs
// "Inventory Drop From Container" and then asks the authority to spawn a world entity -- and there
// is no authority offline. Measured 2026-12-12 20:48:51: the log line appears, Game.log never shows
// a Type[Drop] request, and the container's 80B table keeps every row.
//
// This module finishes the gesture locally, on the game thread, with primitives that are already
// proven offline: erase the row from its container's 80B table (the same engine eraser the shop
// sell path uses) and spawn that item's class in front of the player (the same native spawn chain
// the shop and the freight elevator use). Nothing is attached, which is exactly what "on the
// ground" means.
//
// Switch: SCO_ITEM_DROP=0 turns it off and every drop behaves as before.
void InstallItemDrop();
