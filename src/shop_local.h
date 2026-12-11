#pragma once
#include "common.h"

// Offline purchase (see analysis/plan/assist/1210-1835-物品购买链路静态定案_是否走snapshot.md and
// 1210-1845-购买改本地发放_方案定案.md).
//
// Buying is server-authoritative: the client only sends SShopBuyRequest and waits for
// RmShopFlowResponse, and the delivery itself is an EntityGraph node push from the authority --
// the same persistence channel that does not exist offline. So a confirmed purchase is taken over
// at the client's own confirm entry: the item's entity class is resolved from the request's
// EntityClassGUID, the class is spawned with the mod's native spawner, and the new entity is stowed
// into the ghost container's real CInventoryContainerComponent. From then on the item is an ordinary
// entry in a real 80B snapshot table, which is exactly what the Location grid and the freight
// elevator panel read.
//
// Call once from StartOffline(), after InstallGhostContainer().
// Switches: SCO_SHOP_LOCAL=0 disables the grant; SCO_SHOP_HINT=0 keeps the grant but skips the
// native "Engine_TransactionSuccess_Flash".
void InstallShopLocal();

// Verification branch (verify-cargo-location) only. Spawn one entity of `className` next to the
// player and queue its stow into the ghost container, using the same native chain a confirmed
// purchase uses. Game thread only. Writes a short human-readable Chinese result into `out`
// (outSize bytes) and returns true when the spawn was queued. The stow itself happens later, from
// ShopLocalDrainPending. Used by the cargo_test verification panel.
bool ShopLocalGrantByName(const char* className, char* out, size_t outSize);

// Verification branch: game-thread tick. Retries every queued stow whose item entity has become
// stowable, and drops entries whose container is gone or that never became stowable. Call from
// OnMainThreadTick().
void ShopLocalDrainPending();

// Verification branch: the live ghost container component pointer (0 if absent).
uintptr_t ShopLocalGhostContainer();
