#pragma once
#include "common.h"
#include <vector>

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
// Step 8 (v16): the take direction. The panel's transfer request (src id + dst id + the selected
//         entity ids) reaches Branch B of sub_1451D7140, which hands it to the inventory manager's
//         vtable slot 13 -- the PERSISTENCE transfer, which never completes offline. We do not
//         replace it: the engine call still runs first (today's behaviour, no new failure mode),
//         then the same selection is moved with the engine's own LOCAL snapshot primitives, one
//         item at a time:  sub_1403CC390 (find the 80B entry) -> sub_1443AA900 (capacity check +
//         detach + insert into the destination table) -> sub_1403FD040 (erase from the source
//         table + decrement its counter). None of those three has an authority, dedicated-server
//         or sub_14454F7F0 gate.
//         v17 fix: the destination is NOT sub_143753870's return value. That function is
//         (out)-only -- its second argument is dead -- and it always yields the LOCAL PLAYER's
//         container, so v16 resolved src and dst to the same wrong component and moved nothing.
//         The engine's own builder (sub_14520D720, RmAuthorityRequestRetrieveItems) puts the
//         SInventoryId handed in at req+0x00 and sub_1403D5470(platformEntity+8) at req+0x18,
//         i.e. dst.ownerId is the elevator PLATFORM entity (provider+0x13C0 = m_pPlatform).
//         So both ids are resolved the ordinary way instead:
//         registry vtbl+296 (EntityId -> handle) then vtbl+912 ("InventoryContainerComponent").
//         A type-3 (Location) id has no owning entity; that case is logged and skipped, never
//         downgraded to the player container. Source falls back to the ghost when the request's
//         src id owns no entity container.
//         Because the engine call runs first, a successful engine transfer removes the source
//         entries and the local pass finds nothing -> a double move cannot happen.
//         Call-site patch only (6 bytes at 0x51D7E73 -> E8 rel32 + NOP); the return value of that
//         call is dead, so nothing downstream observes the replacement.
//         Switch: SCO_ELEV_TAKE=0.
// Step 9 (v19): the freight-elevator panel's FillStowRequest reads provider+0x12E0 as the player
//         EntityId. OnLostToken (driven by the v18 bad-state token release) clears that slot before
//         the panel reads it, so the request has no player and the cargo cannot be picked up / the
//         lift never lowers. We detour Client_GetInventoryContent at its entry (rcx = provider) and,
//         if +0x12E0 is 0, restore it from provider+0x1268 (which OnLostToken never clears) before
//         forwarding. One 8-byte write under SEH, no token/authority/callback touched. The two
//         FillStowRequest calls are inside the same synchronous call, so no token event can re-clear
//         the slot between the restore and the read. Switch: SCO_ELEV_STOWID=0.

// Install the ctor detour. Call once from StartOffline(), after the signature rows resolve.
void InstallGhostContainer();
// Game-thread tick: spawn the ghost when the player/zone are live, re-spawn if it unloads.
// Call from OnMainThreadTick(); self-throttled.
void GhostContainerTick();
// The ghost host's EntityId, or 0 while it is not spawned. Any module that wants to put items into
// the ghost container (the offline shop does) resolves the container component from this id.
uint64_t GhostContainerId();
// The locationId to put into an SInventoryId that must resolve to the ghost container: the location
// the engine last opened a Location inventory for, or the configured default before any UI open.
uint32_t GhostContainerLocation();

// Read-only copy of the ghost's live 80B snapshot table (the contiguous [begin, end) block behind
// component+0xE8), for the persistence mirror. False when the ghost, its container component or the
// table cannot be read; `out` is then empty. An empty table is not a failure and leaves `out` empty
// with a true return. Game thread only.
bool GhostSnapshotRead(std::vector<uint8_t>& out);

// Ask the local inventory terminal's Location cache for one cache miss on its next open. A replay
// that landed through the component's own StowItem writes the 80B table without raising the engine's
// inventory notification, so an already-cached node would keep showing the pre-replay contents.
// Safe to call from the persistence tick; the UI hook consumes the request.
void GhostContainerInvalidateUiCache();

// Sell side: erase up to `want` ghost items whose 80B entry carries this 16-byte class GUID.
// Returns the number actually erased (0 when none matched). Game thread only.
int GhostConsumeByGuid(const uint8_t guid[16], int want);

// Contract-cargo side: is this exact item EntityId present in the armory ghost's real 80B table?
// The snapshot entry's +0 is the item EntityId, so this identifies the very entity a contract
// spawned (unlike a class-GUID match, which would also count an unrelated item of the same class).
// Resolves the ghost + component fresh on every call; never caches them. Game thread only.
bool GhostHasItem(uint64_t hostEntityId, uint64_t itemId);

// Drop side: erase ONE entry, named by its snapshot item id, from any entity's 80B table (the
// armory ghost, a ship, a backpack). True when a matching row was found and erased; the container
// counter and mass are updated by the engine's own eraser, exactly as in GhostConsumeByGuid.
bool ContainerEraseItem(uint64_t hostEntityId, uint64_t itemId);
