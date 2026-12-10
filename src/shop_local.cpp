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
using StowFn     = char(__fastcall*)(uintptr_t comp, uint64_t* entityId, void* cb);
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

constexpr size_t   kRelaySize = 14;    // FF 25 00000000 + 8-byte absolute target
constexpr uint32_t kMaxBuyQty = 100;   // sanity bound on one confirmed purchase
constexpr double   kItemDrop  = 0.3;   // metres below the player: close, but still inside the zone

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
uintptr_t GhostContainer() {
    const uint64_t ghost = GhostContainerId();
    if (!ghost || !g_base) return 0;
    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return 0;
    uintptr_t handle = 0;
    VCall<void>(reg, kResolveEntitySlot, &handle, ghost);
    const uintptr_t entity = handle & kPtrMask;
    if (!entity) return 0;
    return EntityComponent(entity, "InventoryContainerComponent");
}

// One unit into the container. True only when the engine's own callback reported success.
bool StowOne(uintptr_t comp, uint64_t entityId) {
    StowCb cb = { reinterpret_cast<void*>(&OnStowResult), 1 };
    t_stowed = false;
    g_stow(comp, &entityId, &cb);
    return t_stowed;
}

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

        // StowItem's quantity is hard-wired to 1, so one entity per unit -- which is also how the
        // authority delivers a purchase: one entity node per item.
        const double at[3] = { 0.0, 0.0, -kItemDrop };
        uint32_t stowed = 0;
        uint32_t spawned = 0;
        for (uint32_t i = 0; i < want; ++i) {
            uint64_t id = 0;
            const char* const err = SpawnEntityNearPlayerClass(cls, at, id);
            if (err || !id) {
                Log("[!] shop: spawn failed for class 0x%llx: %s (%u of %u done)",
                    static_cast<unsigned long long>(cls), err ? err : "no entity id",
                    stowed, want);
                break;
            }
            ++spawned;
            if (StowOne(comp, id)) {
                ++stowed;
            } else {
                Log("[!] shop: stow refused for entity 0x%llx (component 0x%llx)",
                    static_cast<unsigned long long>(id), static_cast<unsigned long long>(comp));
            }
        }

        if (stowed) {
            ResetRequestState(provider);
            FlashSuccess(provider);
            Log("[+] shop: bought %u x GUID %016llX%016llX -> ghost 0x%llx (spawned %u, stowed %u)",
                want, static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo),
                static_cast<unsigned long long>(ghost), spawned, stowed);
            return;   // consumed: no dead SShopBuyRequest is sent
        }

        // Nothing landed in the container. Fall back to the engine so a purchase attempt still
        // behaves exactly as it did before this hook existed.
        Log("[!] shop: nothing stowed (%u spawned) - request left to the engine", spawned);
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
