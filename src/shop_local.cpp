// Offline purchase: grant the confirmed purchase locally into the ghost container.
//
// Rationale (static proof: analysis/plan/assist/1210-1835 / 1210-1845):
//   * sub_145223880 (CEntityComponentShopUIProvider::SendShopBuyRequest) is the client's confirm
//     entry. It never delivers anything: it builds an SShopBuyRequest and waits for the authority's
//     RmShopFlowResponse, which does not exist offline, so the transaction modal spins forever.
//   * Its arguments are already everything we need: rdx = the 2480-byte shop item entry, whose
//     +0x970 is the 16-byte EntityClassGUID, and r8 = the quantity.
//   * The class registry turns that GUID into an entity class pointer directly
//     (registry->vtbl[0x18], the same slot the fleet manager validates its ship GUIDs with), so the
//     native spawner can create the item with no name round-trip.
//   * Stowing is CInventoryContainerComponent::StowItem (sub_1445224F0), the component's own public
//     API: it takes m_snapshotInventoryLock, rejects a double stow, calls the 80B-table kernel and
//     updates the mass counters. Its quantity is hard-wired to 1, so N units means N entities.
//
// Hook shape: CALL-SITE patches, not an entry detour.
//   sub_145223880 begins with `mov [rsp+18h], r8` -- a spill into the caller's shadow space. A
//   detour trampoline runs the stolen bytes with rsp 8 bytes lower (the call into the trampoline
//   pushed a return address), so that spill would land inside our own frame instead. The two E8
//   rel32 call sites are re-pointed at our wrapper through a 14-byte absolute-jump relay: the return
//   address, the stack frame and the three register arguments are then bit-identical to the engine's
//   own call, so nothing has to be relocated and no rsp-relative access changes meaning.
//
// What is deliberately NOT done:
//   * No EntityGraph write, no fake SEntityNode: that is the authority's job and the offline graph
//     has no write channel at all.
//   * No bare call to sub_1403B2450 (the table kernel): it takes no lock, does no duplicate check,
//     raises no event and has no return value.
//   * No hand-poking of the shop UI's binding state: the modal's pending look after a purchase is
//     the engine's own, and the request state is reset instead so the next purchase is accepted.
// ---------------------------------------------------------------------------------------------
#include "shop_local.h"
#include "ghost_container.h"   // GhostContainerId
#include "hooks.h"             // NearData
#include "spawner.h"           // SpawnEntityNearPlayerClass, EntityComponent
#include "teleport.h"          // g_tp
#include "sco/game/actors.h"

namespace {

namespace actors = sco::game::actors;

using BuyFn      = void(__fastcall*)(uintptr_t provider, uintptr_t item, uint32_t quantity);
// SStowItemRequestParams, as sub_1445224F0 actually reads it: rsi = a2 (0x144522512), then
// `mov r8,[rsi]` (0x144522605) and `lea rdx,[rsi+8]` (0x144522781) -- nothing past +0x10. The
// engine's own caller sub_1443C6940 builds the two fields as adjacent stack locals (rsp+80h /
// rsp+88h), so +0x08 is a CryString BY VALUE: the data pointer whose -8 holds the length.
struct StowItemRequestParams {
    uint64_t    entityId;   // +0x00
    const void* name;       // +0x08  CryString data pointer
};
static_assert(sizeof(StowItemRequestParams) == 16, "StowItem reads exactly +0 and +8");
using StowFn     = char(__fastcall*)(uintptr_t comp, StowItemRequestParams* params, void* cb);
using SetStateFn = void(__fastcall*)(uintptr_t shopComp, uint64_t playerId, uint8_t state);
using FlashFn    = void(__fastcall*)(uintptr_t provider, int* result);

// sub_145223880 CEntityComponentShopUIProvider::SendShopBuyRequest. Not detoured -- see the note on
// the call-site patches above; this address is only used to verify the two call sites still reach it.
constexpr uintptr_t kBuyRva      = 0x5223880;
constexpr uintptr_t kBuyCallRvaA = 0x50DA16C;   // in ClConfirmTransactionModal (quantity from +0x1048)
constexpr uintptr_t kBuyCallRvaB = 0x51A12D7;   // in the other caller (quantity fixed at 1)

// The shop item entry (one element of the provider's 2480-byte array at provider+840).
constexpr size_t kItemGuidOff = 0x970;   // 16 B EntityClassGUID  (vmovups xmm0,[r13+970h])
// CEntityComponentShopUIProvider fields.
constexpr size_t kProvShopCompOff = 392;   // EntityComponentShop handle; & 0xFFFFFFFFFFFF = component
constexpr size_t kProvPlayerOff   = 5936;  // local player EntityId
constexpr size_t kProvStateOff    = 5928;  // transaction state (2 = idle, 3 = request sent)

// CInventoryContainerComponent::StowItem(const SStowItemRequestParams&, CigMoveOnlyFunction<void(bool)>&&)
constexpr uintptr_t kStowItemRva = 0x45224F0;
// CEntityComponentShop::SetPlayerRequestState(EntityId, EShopRequestState); state 0 deletes the entry.
constexpr uintptr_t kSetStateRva = 0x5229D30;
// Transaction result -> "Engine_TransactionSuccess_Flash" / "...Failed_Flash".
constexpr uintptr_t kFlashRva    = 0x3D61580;
// qword_14A22EA70 = SCVars instance; ui_shopping.fake_purchase_result is its +0x260 int.
constexpr uintptr_t kScVarsPtrRva  = 0xA22EA70;
constexpr size_t    kFakeResultOff = 0x260;
// qword_149E68B88 = the entity registry the engine itself resolves ids with; vtbl+296 turns an
// EntityId into a handle whose low 48 bits are the entity pointer (same call sub_1445224F0 makes).
constexpr uintptr_t kEntityRegRva      = 0x9E68B88;
constexpr size_t    kResolveEntitySlot = 296;
// qword_149E54F5C+4: the engine's shared empty CryString data pointer. Its length at -8 is 0, so
// sub_140378630 returns early (0x140378657) without allocating, copying or taking ownership.
constexpr uintptr_t kEmptyCryStringRva = 0x9E54F60;

constexpr size_t   kRelaySize = 14;    // FF 25 00000000 + 8-byte absolute target
constexpr uint32_t kMaxBuyQty = 100;   // sanity bound on one confirmed purchase
// Spawn height for every item the mod creates (verification AND confirmed purchases), relative to
// the player, in metres on Z. -0.3 put the item at the player's feet where it visibly popped into
// view; -10 is below the floor of view (the ghost container itself sits at -30) so the item is
// never seen before the deferred stow pulls it into the container. Still deep inside the zone.
constexpr double   kItemDrop  = 10.0;

bool       g_enabled   = true;
bool       g_hint      = true;
bool       g_installed = false;
uintptr_t  g_base      = 0;
BuyFn      g_buy       = nullptr;
StowFn     g_stow      = nullptr;
SetStateFn g_setState  = nullptr;
FlashFn    g_flash     = nullptr;

// CigMoveOnlyFunction<void(bool)>: the engine reads {fn, tag} and, when tag == 1, calls fn(bool)
// directly (sub_1445224F0). StowItem's own return value is that callback's return, not the outcome,
// so the outcome has to be captured here.
thread_local bool t_stowed = false;
void __fastcall OnStowResult(char ok) { t_stowed = ok != 0; }
struct StowCb { void* fn; uintptr_t tag; };

void __fastcall Hook_ShopBuy(uintptr_t provider, uintptr_t item, uint32_t quantity);

void ReadOptions() {
    char buf[32] = {};
    if (GetEnvironmentVariableA("SCO_SHOP_LOCAL", buf, sizeof(buf)) > 0)
        g_enabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_SHOP_HINT", buf, sizeof(buf)) > 0)
        g_hint = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
}

// The ghost container's live CInventoryContainerComponent, or 0. Two engine calls, both guarded:
// the registry resolves the EntityId to an entity handle, then the component is looked up by class
// name -- the same pair sub_143753870 performs for the player's own container.
uintptr_t ContainerById(uint64_t ghostOrId) {
    if (!ghostOrId || !g_base) return 0;
    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return 0;
    uintptr_t handle = 0;
    VCall<void>(reg, kResolveEntitySlot, &handle, ghostOrId);
    const uintptr_t entity = handle & kPtrMask;
    if (!entity) return 0;
    return EntityComponent(entity, "InventoryContainerComponent");
}

uintptr_t GhostContainer() { return ContainerById(GhostContainerId()); }

// One unit into the container. True only when the engine's own callback reported success.
bool StowOne(uintptr_t comp, uint64_t entityId) {
    StowCb cb = { reinterpret_cast<void*>(&OnStowResult), 1 };
    StowItemRequestParams params = {
        entityId, reinterpret_cast<const void*>(g_base + kEmptyCryStringRva) };
    t_stowed = false;
    g_stow(comp, &params, &cb);
    return t_stowed;
}

// ---- the engine's own store path --------------------------------------------------------------
// StowItem on its own never tells the UI. Its success path takes m_snapshotInventoryLock, resolves
// the handle, calls the 80B-table kernel and invokes the caller's callback -- no event, no
// broadcast, no <OnUpdateInventoryContainer>. The panel's model is therefore never updated, which is
// why items stowed that way are invisible and the used volume stays 0 even though the component
// holds them.
//
// The real entry is the event the inventory grid raises when an item is dropped into a container:
// SCEvtControl_OnInventoryStoreItem (PersonalThoughtEvents.h:45). Its listener is
//   CSCLocalPlayerPersonalThoughtComponent::HandleComponentEvent::<lambda_1>::operator()
//   (const SInventoryId &) const   -- sub_1461AE5C0
// and for a type-3 (Location) id the engine's dispatcher ForEachRealContainer (sub_1461E4200) calls
// it exactly once with that id. The listener does everything:
//   * takes the tree lock at this+752,
//   * looks the id up in the std::map at this+736 (key at node+0x20, mapped
//     InventoryGridCommons::SPersonalThoughtInventoryContainer at node+0x38) and, when the node is
//     missing, logs "Attempt to store Entity[$$] in Inventory[$$] but container is missing",
//   * calls sub_1462769A0(this, node+0x38, gridIndex, itemHandle, EMoveItemTo), which validates the
//     item and then calls CSCLocalPlayerPersonalThoughtComponent::StoreItem (sub_146272890),
//   * on success raises the engine's own container-changed notification sub_14627E9E0(this, node+0x38).
// Nothing is added here: no callback, no notification, no queue of our own.
//
// Calling AddInventoryManagementMove (sub_1461BAE80) directly -- what this file used to do -- is not
// the same thing. That function only registers a pending-move record and logs "New Request[N]"; it
// never submits, so the request is later reverted as out of order and the item is re-attached to the
// world. StoreItem's own gate on the source id is not in the way either: StoreItem passes
// SInventoryId::Invalid as the source for a store out of the world, and the gate
// "source != Invalid && (node missing || node+347 busy)" is skipped for an Invalid source.
//
// gridIndex and EMoveItemTo are free for this container. The ghost Location container has no grid
// options (begin == end at container+0x70), so StoreItem's grid branch is not taken for any
// gridIndex, and every EMoveItemTo branch of sub_1461E3320 ends in the same sub_1403CF3C0 default:
// the {0,2} branch calls it directly, and every other branch reaches it through sub_1461F6E00, which
// falls straight through to it when the grid-option vector is empty.
struct SInventoryId {
    uint64_t ownerId;      // +0x00
    uint32_t type;         // +0x08  EInventoryContext
    uint32_t _pad;         // +0x0C
    uint64_t locationId;   // +0x10
};
static_assert(sizeof(SInventoryId) == 24, "SInventoryId is copied as xmm0(16) + qword(8)");

// What SCEvtControl_OnInventoryStoreItem carries. The sender (sub_14620CF70) reads +0x00 as the item
// handle and +0x08 as the target SInventoryId; the listener reads +0x00, +0x20 and +0x24. The
// dispatcher hands the listener a CigTemporaryFunction<bool(const SInventoryId &)> = {context, fn,
// userData} and calls fn(context, id), so the listener sees the thought component at capture[0], the
// payload at capture[1] and the echoed id at capture[2].
struct StoreEventPayload {
    uint64_t     itemHandle;   // +0x00
    SInventoryId inventory;    // +0x08
    int32_t      gridIndex;    // +0x20
    int32_t      moveItemTo;   // +0x24  EMoveItemTo
};
static_assert(sizeof(StoreEventPayload) == 0x28, "the listener reads payload+0x20 and payload+0x24");

constexpr uintptr_t kStoreListenerRva = 0x61AE5C0;   // sub_1461AE5C0, the OnInventoryStoreItem listener
constexpr uint32_t  kCtxLocation      = 3;            // EInventoryContext::Location

using StoreListenerFn = bool(__fastcall*)(void** capture, const SInventoryId* inventory);

// The local player's CSCLocalPlayerPersonalThoughtComponent, or 0. The component-class registry
// takes the registered name "SCLocalPlayerPersonalThoughtComponent" (sub_143C71480 resolves and
// caches it through qword_149E68B90 slot 16, the same lookup EntityComponent performs).
uintptr_t LocalPlayerThought() {
    if (!g_base) return 0;
    const uint64_t playerId = LocalPlayerEntityId();
    if (!playerId) return 0;
    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return 0;
    uintptr_t handle = 0;
    VCall<void>(reg, kResolveEntitySlot, &handle, playerId);
    const uintptr_t entity = handle & kPtrMask;
    if (!entity) return 0;
    return EntityComponent(entity, "SCLocalPlayerPersonalThoughtComponent");
}

// Hand one item to the engine's own OnInventoryStoreItem listener. True only when the listener
// reported success; the stow itself, and the notification that follows it, are the engine's.
bool StowViaEngine(uint64_t itemId) {
    if (!g_base || !itemId) return false;
    const uint64_t ghost = GhostContainerId();
    const uint32_t loc   = GhostContainerLocation();
    if (!ghost || !loc) return false;

    const uintptr_t self = LocalPlayerThought();
    if (!self) return false;

    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return false;
    uint64_t handle = 0;
    VCall<void>(reg, kResolveEntitySlot, &handle, itemId);
    if (!handle) return false;

    StoreEventPayload payload = {};
    payload.itemHandle = handle;
    payload.inventory  = { ghost, kCtxLocation, 0, loc };
    payload.gridIndex  = -1;   // no grid index; the container has no grid options either way
    payload.moveItemTo = 0;

    SInventoryId echoed = {};
    void* capture[3] = { reinterpret_cast<void*>(self), &payload, &echoed };
    return reinterpret_cast<StoreListenerFn>(g_base + kStoreListenerRva)(capture, &payload.inventory);
}

// Is this item entity stowable right now? Both halves are what the engine's store path needs before
// it can do anything: the registry must resolve the EntityId, and the IAttachableComponent the stow
// looks up as its very first act must actually be on the entity.
bool ItemStowable(uint64_t entityId) {
    if (!entityId || !g_base) return false;
    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return false;
    __try {
        uintptr_t handle = 0;
        VCall<void>(reg, kResolveEntitySlot, &handle, entityId);
        const uintptr_t entity = handle & kPtrMask;
        if (!entity) return false;
        return EntityComponent(entity, "IAttachableComponent") != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- deferred stow ------------------------------------------------------------------------------
// An item the mod's native spawner creates is still inside its replicated creation batch when the
// spawner returns. Game.log logs <ReplicatedCreationBatchNoCallback> at the exact millisecond of every
// immediate stow attempt, and the item's PhysicalProxy is still "between registration and
// RegisterWithExternalSystems" 108 ms later. In that window the registry does not resolve the
// EntityId and sub_1403B2450's first act has nothing to find, so an immediate stow can only fail.
// The stow is therefore queued and retried from the game-thread tick until the entity is usable.
// Game thread only, both ends: enqueue from ShopLocalGrantByName, drain from ShopLocalDrainPending.
struct PendingStow {
    uint64_t    itemId;
    uint64_t    containerId;   // ghost EntityId; the component is re-resolved every tick, never cached
    const char* label;
    char        className[64];
    DWORD       queuedAt;
};
constexpr int   kMaxPendingStows    = 16;
constexpr DWORD kStowReadyTimeoutMs = 20000;   // conservative: the batch can retry and the game hitches
PendingStow g_pending[kMaxPendingStows];
int         g_pendingCount = 0;

bool QueueStow(uint64_t itemId, uint64_t containerId, const char* label, const char* className) {
    if (g_pendingCount >= kMaxPendingStows) return false;
    PendingStow& p = g_pending[g_pendingCount++];
    p.itemId      = itemId;
    p.containerId = containerId;
    p.label       = label;
    strncpy_s(p.className, sizeof(p.className), className ? className : "?", _TRUNCATE);
    p.queuedAt    = GetTickCount();
    return true;
}

}  // namespace

// Game-thread tick: retry every queued stow whose item entity has become stowable. Entries whose
// container is gone, or that never became stowable inside the timeout, are dropped with a log.
void ShopLocalDrainPending() {
    if (!g_pendingCount) return;
    const DWORD now = GetTickCount();
    for (int i = 0; i < g_pendingCount; ) {
        PendingStow& p = g_pending[i];
        const DWORD age = now - p.queuedAt;

        const uintptr_t comp = ContainerById(p.containerId);
        if (!comp) {
            Log("[!] cargo_test: %s -> %s dropped: container 0x%llx is gone (entity 0x%llx)",
                p.className, p.label, static_cast<unsigned long long>(p.containerId),
                static_cast<unsigned long long>(p.itemId));
            p = g_pending[--g_pendingCount];
            continue;
        }

        if (!ItemStowable(p.itemId)) {
            if (age < kStowReadyTimeoutMs) { ++i; continue; }
            Log("[!] cargo_test: %s -> %s gave up after %u ms: entity 0x%llx never became stowable",
                p.className, p.label, static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.itemId));
            p = g_pending[--g_pendingCount];
            continue;
        }

        // Preferred: the engine's own OnInventoryStoreItem listener -- it takes the tree lock,
        // runs StoreItem and raises the inventory notification, so an open panel updates live.
        // That listener looks the target up in the thought component's +0x736 container tree,
        // which only carries the ghost's Location node after the terminal UI has been opened once.
        // When that node is absent, fall back to the component's own StowItem: it writes the same
        // 80B snapshot table but never touches the UI tree, so a headless stow still lands.
        // The next UI open runs our cache-flag refresh and shows everything already stowed.
        bool ok = false;
        const char* via = nullptr;
        __try {
            ok = StowViaEngine(p.itemId);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] cargo_test: %s -> %s faulted inside the OnInventoryStoreItem listener "
                "(SEH 0x%08X); trying the component fallback",
                p.className, p.label, static_cast<unsigned>(GetExceptionCode()));
        }
        if (ok) {
            via = "OnInventoryStoreItem listener";
        } else {
            __try {
                ok = g_stow ? StowOne(comp, p.itemId) : false;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Log("[!] cargo_test: %s -> %s faulted inside StowItem (SEH 0x%08X)",
                    p.className, p.label, static_cast<unsigned>(GetExceptionCode()));
                ok = false;
            }
            if (ok) via = "StowItem component fallback";
        }

        if (ok)
            Log("[+] cargo_test: %s -> %s accepted via %s after %u ms (entity 0x%llx)",
                p.className, p.label, via, static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.itemId));
        else
            Log("[!] cargo_test: %s -> %s REFUSED by both the OnInventoryStoreItem listener and "
                "StowItem after %u ms (entity 0x%llx)",
                p.className, p.label, static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.itemId));
        p = g_pending[--g_pendingCount];
    }
}

// Unified spawn+stow entry (defined below, after the purchase hook). Every "create an item and put
// it into the ghost container" action goes through this: verification AND confirmed purchases share
// one path -- spawn out of sight, queue the stow, let the tick store once the entity is usable.
static bool SpawnAndQueueStow(uint64_t containerId, uintptr_t cls, const char* className,
                              const char* label);

namespace {

// The engine's "transaction finished" feedback. sub_143D61580(a1, &result) reads
// ui_shopping.fake_purchase_result first and only falls back to *result when that is 0, then sends
// Engine_TransactionSuccess_Flash for 1 and Engine_TransactionFailed_Flash otherwise. a1 is the shop
// UI provider -- the same object the rest of the shop flow passes (+8 shop handle, +392 shop
// component, +5928 state, +5936 player). The value is forced to 1 for the duration of the call and
// put back immediately, so a real purchase path is never left seeing a fake result.
void FlashSuccess(uintptr_t provider) {
    if (!g_hint || !g_flash || !provider) return;
    int* fake = nullptr;
    int prev = 0;
    __try {
        const uintptr_t scVars = *reinterpret_cast<const uintptr_t*>(g_base + kScVarsPtrRva);
        if (scVars) {
            fake = reinterpret_cast<int*>(scVars + kFakeResultOff);
            prev = *fake;
            *fake = 1;
        }
        int one = 1;
        g_flash(provider, &one);
        Log("[shop] success flash sent (Engine_TransactionSuccess_Flash)");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: success flash faulted (ignored; the item was already stowed)");
    }
    // Restored outside the guarded block, so a fault inside the flash can never leave the cvar faked.
    if (fake) {
        __try { *fake = prev; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

// The shop's per-player request state gates the next purchase ("Player Request State not idle").
// The client sets it when a request goes out and only the authority's reply clears it, so offline
// it stays set and the confirm button stops working after the first buy. State 0 deletes the entry,
// so this is idempotent and safe to call on every purchase.
void ResetRequestState(uintptr_t provider) {
    if (!g_setState) return;
    const uintptr_t shopComp = *reinterpret_cast<const uintptr_t*>(provider + kProvShopCompOff) & kPtrMask;
    const uint64_t playerId = *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff);
    if (!shopComp || !playerId) return;
    const unsigned before = *reinterpret_cast<const unsigned*>(provider + kProvStateOff);
    g_setState(shopComp, playerId, 0);
    Log("[shop] request state reset for player 0x%llx (provider transaction state was %u)",
        static_cast<unsigned long long>(playerId), before);
}

// Replacement for both `call sub_145223880` sites. Same three arguments, same stack, same return
// address; on any doubt the engine's own function runs and offline behaviour is exactly as before.
void __fastcall Hook_ShopBuy(uintptr_t provider, uintptr_t item, uint32_t quantity) {
    if (!g_enabled || !g_buy || !provider || !item) {
        g_buy(provider, item, quantity);
        return;
    }

    const uint64_t ghost = GhostContainerId();
    if (!ghost) {   // no ghost yet: nothing to stow into, so keep today's behaviour
        g_buy(provider, item, quantity);
        return;
    }

    __try {
        const uint8_t* const guid = reinterpret_cast<const uint8_t*>(item + kItemGuidOff);
        const uint64_t lo = *reinterpret_cast<const uint64_t*>(guid);
        const uint64_t hi = *reinterpret_cast<const uint64_t*>(guid + 8);
        if (!lo && !hi) {   // the engine itself rejects this ("Item class GUID not set")
            g_buy(provider, item, quantity);
            return;
        }

        const uintptr_t registry = VCall<uintptr_t>(*g_tp.entitySystem, actors::kEsClassRegistry);
        const uintptr_t cls = registry
            ? VCall<uintptr_t>(registry, 0x18, reinterpret_cast<const uint64_t*>(guid))
            : 0;
        if (!cls) {
            Log("[!] shop: no entity class for GUID %016llX%016llX - request left to the engine",
                static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
            g_buy(provider, item, quantity);
            return;
        }

        const uintptr_t comp = GhostContainer();
        if (!comp) {
            Log("[!] shop: ghost 0x%llx has no InventoryContainerComponent - request left to the engine",
                static_cast<unsigned long long>(ghost));
            g_buy(provider, item, quantity);
            return;
        }

        uint32_t want = quantity ? quantity : 1;
        if (want > kMaxBuyQty) {
            Log("[shop] quantity %u clamped to %u", quantity, kMaxBuyQty);
            want = kMaxBuyQty;
        }

        // One entry for every "create an item and put it in the ghost container" action: the
        // verification panel and confirmed purchases both go through SpawnAndQueueStow. It spawns
        // the item out of sight and QUEUES the stow for the game-thread tick -- a synchronous
        // StowOne never lands because the fresh entity is still in its replicated creation batch.
        // StowItem's quantity is hard-wired to 1, so one entity per unit, same as the authority.
        uint32_t queued = 0;
        for (uint32_t i = 0; i < want; ++i) {
            if (SpawnAndQueueStow(ghost, cls, "shop-buy", "ghost1/local"))
                ++queued;
        }

        if (queued) {
            ResetRequestState(provider);
            FlashSuccess(provider);
            Log("[+] shop: bought %u x GUID %016llX%016llX -> ghost 0x%llx (queued %u; stow on tick)",
                want, static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo),
                static_cast<unsigned long long>(ghost), queued);
            return;   // consumed: no dead SShopBuyRequest is sent
        }

        // Nothing queued. Fall back to the engine so a purchase attempt still behaves exactly as
        // it did before this hook existed.
        Log("[!] shop: nothing queued - request left to the engine");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: purchase hook faulted (ignored)");
    }
    g_buy(provider, item, quantity);
}

void InstallCallSite(uintptr_t rva, const char* what) {
    uint8_t* const site = reinterpret_cast<uint8_t*>(g_base + rva);
    if (*site != 0xE8) {
        Log("[!] shop: %s call site at RVA 0x%llX is not an E8 call - not patched",
            what, static_cast<unsigned long long>(rva));
        return;
    }
    const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
    const uintptr_t target = reinterpret_cast<uintptr_t>(site) + 5 +
                             static_cast<uintptr_t>(static_cast<int64_t>(rel));
    if (target != g_base + kBuyRva) {
        Log("[!] shop: %s call site at RVA 0x%llX reaches 0x%llX, not SendShopBuyRequest - not patched",
            what, static_cast<unsigned long long>(rva), static_cast<unsigned long long>(target));
        return;
    }
    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) {
        Log("[!] shop: %s has no relay cave within rel32 - not patched", what);
        return;
    }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_ShopBuy);
    memcpy(jmp + 6, &fn, sizeof(fn));
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                               (reinterpret_cast<uintptr_t>(site) + 5));
    uint8_t patch[5] = { 0xE8, 0, 0, 0, 0 };
    memcpy(patch + 1, &newRel, sizeof(newRel));
    DWORD err = 0;
    if (!WriteCode(relay, jmp, sizeof(jmp), err) || !WriteCode(site, patch, sizeof(patch), err)) {
        Log("[!] shop: %s call-site write failed (err %lu)", what, err);
        return;
    }
    Log("[+] shop: %s -> local grant (RVA 0x%llX -> relay 0x%p)", what,
        static_cast<unsigned long long>(rva), static_cast<void*>(relay));
}

} // namespace

void InstallShopLocal() {
    ReadOptions();
    if (!g_enabled) { Log("[shop] disabled (SCO_SHOP_LOCAL=0)"); return; }
    if (g_installed) return;
    uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] shop: no game image base"); return; }
    g_base = reinterpret_cast<uintptr_t>(base);

    g_buy      = reinterpret_cast<BuyFn>(base + kBuyRva);
    g_stow     = reinterpret_cast<StowFn>(base + kStowItemRva);
    g_setState = reinterpret_cast<SetStateFn>(base + kSetStateRva);
    g_flash    = reinterpret_cast<FlashFn>(base + kFlashRva);

    InstallCallSite(kBuyCallRvaA, "confirm-transaction-modal");
    InstallCallSite(kBuyCallRvaB, "shop-buy (second caller)");

    g_installed = true;
    Log("[+] shop: local purchase installed (hint=%s); a confirmed purchase spawns the item class "
        "from the request GUID and stows it into the ghost container",
        g_hint ? "on" : "off");
}

uintptr_t ShopLocalGhostContainer() { return GhostContainer(); }

// Spawn ONE item and queue its stow. The stow itself happens from the tick, once the entity exists.
static bool SpawnAndQueueStow(uint64_t containerId, uintptr_t cls, const char* className,
                              const char* label) {
    uint64_t id = 0;
    const double at[3] = { 0.0, 0.0, -kItemDrop };
    const char* const err = SpawnEntityNearPlayerClass(cls, at, id);
    if (err || !id) {
        Log("[!] cargo_test: %s spawn failed for %s (%s)", label, className, err ? err : "no id");
        return false;
    }
    if (!QueueStow(id, containerId, label, className)) {
        Log("[!] cargo_test: %s -> %s dropped: the stow queue is full (entity 0x%llx)",
            className, label, static_cast<unsigned long long>(id));
        return false;
    }
    Log("[cargo_test] queued %s -> %s (entity 0x%llx); stowing once the entity is stowable",
        className, label, static_cast<unsigned long long>(id));
    return true;
}

// ---- verification branch: cargo_test panel -> spawn by class name -> the ghost container ---------
// One click spawns one item and queues its stow into ghost1. Nothing is stowed here: a freshly
// spawned entity is not stowable yet (see the deferred-stow block above), so this only queues, and
// the tick logs the real outcome once the item is usable.
bool ShopLocalGrantByName(const char* className, char* out, size_t outSize) {
    auto say = [&](const char* s) {
        if (out && outSize) { strncpy_s(out, outSize, s, _TRUNCATE); }
    };
    if (!className || !*className) { say("失败：类名为空"); return false; }
    if (!g_installed || !g_stow || !g_base) { say("失败：本地发放未安装"); return false; }
    const uint64_t ghost = GhostContainerId();
    if (!ghost) { say("失败：幽灵容器尚未生成"); return false; }

    const uintptr_t registry = VCall<uintptr_t>(*g_tp.entitySystem, actors::kEsClassRegistry);
    if (!registry) { say("失败：类注册表不可用"); return false; }
    const uintptr_t cls = VCall<uintptr_t>(registry, 0x20, className);  // FindClassByName
    if (!cls) { say("失败：找不到类"); return false; }

    bool ok = false;
    __try {
        ok = SpawnAndQueueStow(ghost, cls, className, "ghost1/local");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("失败：调用引擎时异常");
        return false;
    }

    say(ok ? "已排队" : "失败：生成或排队被拒");
    Log("[cargo_test] queued %s: %s (the outcome is logged when the queue drains)",
        className, ok ? "queued" : "failed");
    return ok;
}
