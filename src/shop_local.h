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
