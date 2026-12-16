#pragma once
#include "common.h"
#include <vector>

// Snapshot-container persistence.
//
// A snapshot inventory's 80B table lives inside a natively spawned entity's
// InventoryContainerComponent. When that entity is streamed out, rebuilt or the game restarts,
// its id changes and the table starts empty, so everything stowed into it evaporates. This module
// keeps a crash-safe SQLite mirror of those tables (WAL + synchronous FULL) and replays it into
// every new host.
//
// The mirror is a PROJECTION of the live table, not an event log. The tick walks the table
// read-only (ContainerSnapshotRead) and, when its signature changes, rewrites the live rows inside
// one transaction. That covers every writer without hooking any of them -- our own stow drain, the
// freight elevator's local take, the engine's own transfer, a terminal drag-and-drop -- and it
// drops rows for items that left the table without needing an erase hook.
//
// Rows are keyed by a logical owner, not by a runtime entity id, and several owners are mirrored
// at once: a player seated in a ship still wears a backpack, and the armory ghost can be alive in
// a hangar at the same time.
//   LOCATION (0): owner_key = location id read from CSCPlayerState+0xC0; host = the armory ghost.
//   SHIP     (1): owner_key = hash(ship_index | class guid); host = the ship the player sits in.
//   BACKPACK (2): owner_key = hash(equipped backpack CLASS); host = the entity on the player's
//                 "backpack" item port. The class, not the entity id, is the key: the loadout
//                 replay spawns a NEW entity for the same backpack every session, so the id
//                 cannot identify a basin across a respawn. Two backpacks of one class share a
//                 basin -- the same accepted limit as two ships of one class.
// Every load, projection and replay addresses one owner's rows and no other's. A host that was
// built for another owner is left alone until the engine rebuilds it.
//
// Replay happens only when the host changes. Every row is spawned and queued through the same path
// a confirmed purchase uses, and a row is marked live only once its stow really succeeded. A row
// whose replay fails is demoted to an orphan on the spot and retried on the next rebuild; the
// projection only ever rewrites live rows, so cargo a failed replay left out of the new host can
// never be deleted from disk.
//
// All of it runs on the game thread, next to ShopLocalDrainPending.

void GhostPersistInit();   // open the mirror once, from StartOffline()

// Game-thread tick: replay into every new host, then project each live table. Self-throttled.
void GhostPersistTick();

// Called by the stow drain for every queued replay (token > 0) when it resolves: ok = the item is
// really stowed. A token from an earlier host generation is ignored.
void GhostPersistOnRestoreResult(int64_t token, bool ok);

bool GhostPersistReady();

// The player's own location id, straight from CSCPlayerState+0xC0 (the dword the Update detour
// copies every frame). False until that component has been seen once -- there is no guessed value
// behind it, so a caller that needs a key must decide for itself what "not read yet" means.
bool GhostPersistLiveLocation(uint32_t& out);

// Container id a new stow should target right now: the ship entity while seated (dual mode on),
// otherwise the armory ghost. Never a cached runtime id. The backpack is deliberately not offered:
// it is its own basin, not a shop shelf.
uint64_t GhostPersistActiveContainerId();

// Read-only copy of any entity's live 80B snapshot table (thin public wrapper over the module's own
// ContainerSnapshotRead). Used by the shop sell list to build 184B rows from local inventory without
// touching the async query path. Returns false when the entity/component/table cannot be read.
bool GhostPersistReadContainer(uint64_t entityId, std::vector<uint8_t>& out);

// Which mirrored owner holds snapshot item `itemId` right now. Fills the host entity, the row's
// 16-byte class GUID and its quantity; `kind` is 0 LOCATION / 1 SHIP / 2 BACKPACK. False when no
// live table holds it (a container this module does not mirror). Used by the drop hook, which knows
// the item but not the container behind it.
bool GhostPersistLocateItem(uint64_t itemId, uint64_t& hostId, uint8_t guid[16], int64_t& qty,
                            int& kind);

// Contracts v4.2+: check whether spawned entity `entityId` is currently mirrored in LOCATION
// `locKey`'s ghost (owner_kind = 0, state != 2). When `classGuid` is non-null, also requires
// `class_guid` to match (3-tuple verification: owner_key + entity_id + class_guid).
bool GhostPersistHasItemAt(int64_t locKey, uint64_t entityId, const uint8_t* classGuid = nullptr);

// Contracts v4.2+: mark a delivered contract item as taken (state = 2) in LOCATION `locKey`'s
// mirror so it will not be replayed or re-counted.
bool GhostPersistMarkTaken(int64_t locKey, uint64_t entityId);
