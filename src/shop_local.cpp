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
#include "ghost_container.h"   // GhostContainerId, GhostConsumeByGuid
#include "contracts.h"         // WalletApply
#include "ghost_persist.h"    // GhostPersistOnRestoreResult
#include "hooks.h"             // NearData
#include "spawner.h"           // SpawnEntityNearPlayerClass, EntityComponent
#include "teleport.h"          // g_tp
#include "sco/game/actors.h"
#include <string>
#include <cstring>
#include <map>
#include <vector>
#include <algorithm>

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
// CEntityComponentShoppingProvider::m_clientState (0..8). The standard-buy request gate reads it:
// `cmp dword [rbx+278h],1` -> store the request at +0x280, set 4, return without sending.
constexpr size_t kProvClientStateOff = 0x278;
// +0x1728 EShopTransactionState. The engine's own name table is at RVA 0x8A40D80, six 16-byte
// {int value; pad; char* name} rows, and sub_14521745E indexes it with movsxd rcx,[rsi+1728h]:
//   0 Closed / 1 RequestingToken / 2 WaitingForItemSelection
//   3 BuyRequestProcessing / 4 SellRequestProcessing / 5 ReleasingToken
// Buy writes 3, sell writes 4 (both at the end of their Send*Request), the flow-response handlers
// write 2. Writing the pair (processing -> waiting) is what keeps the modal from spinning.
constexpr size_t kProvStateOff    = 5928;  // = 0x1728 EShopTransactionState
constexpr int    kTxClosed        = 0;
constexpr int    kTxWaitingSelect = 2;     // WaitingForItemSelection
constexpr int    kTxBuyProcessing = 3;     // BuyRequestProcessing
constexpr int    kTxSellProcessing = 4;    // SellRequestProcessing
// Selling side vectors and load flags (see the sell section below).
constexpr size_t kProvSellWrap   = 0x14E0;  // wrapper -> +0x14E8 sellingItems   (352-byte rows)
constexpr size_t kProvSubLocWrap = 0x1560;  // wrapper -> +0x1568 SubLocations   (136-byte rows)
constexpr size_t kProvLoadCount  = 0x17B0;  // in-flight inventory query counter
constexpr size_t kProvModeByte   = 0x1694;  // != 5 -> LoadSellingInfo also clears SubLocations
// CEntityComponentShop +0xF0 bit0: "this shop accepts sells". CanBeSoldInShop (0x50CED50) returns
// 0 for every row when it is clear and the class is not provider+5968 -- and RcvLoadSellingItems
// then drops the row with NO log at all. Nothing in this file used to set it.
constexpr size_t kCompSellAllow  = 0xF0;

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

// CEntityComponentShoppingProvider::OnShopFlowResponse(this, EntityId playerId, EShopFlowResult
// flow, int transactionResult). THIS is the "transaction finished" callback that offline never runs:
// the shop service answers it, and offline there is no service, so nothing ever closes the request.
// Consequences seen in game: the HUD keeps showing the KioskTransactionPending hint and the next
// long-press F is refused. r8b == 0 is the normal-completion path inside the function
// (`test r14b,r14b / jne skip`), which
//   * sets m_clientState through its own state machine (sub_143F9F4D0),
//   * clears the 60.0f timer at +0x2A0,
//   * calls CEntityComponentShop::SetPlayerRequestState(shopComp, playerId, 0),
//   * drops the pending marker at +0x368,
//   * and calls sub_143F6AEF0, which is what clears the KioskTransactionPending hint
//     (the +0x198 / SetClientState(6) pair at 0x143F6B0F2..0x143F6B106).
// Call convention verified from its 16 call sites, e.g. OnStandardItemBuyRequest at 0x3F6E6D2 and
// 0x3F6E70A: `rdx = [provider+0x2A8]`, `r9d = 1`, `r8b = <result>`, `rcx = provider`.
constexpr uintptr_t kFlowResponseRva = 0x3F99F60;
using FlowResponseFn = void(__fastcall*)(uintptr_t provider, uint64_t playerId, uint8_t flow,
                                         int transactionResult);
FlowResponseFn g_flowResponse = nullptr;
// The last CEntityComponentShoppingProvider seen. The UI provider cannot answer OnShopFlowResponse
// (different class), so the panel hooks use this to reach the shopping provider of the same shop.
uintptr_t g_shopProvider = 0;
// Which UI provider `g_shopProvider` was resolved from. Each kiosk has its own ShopUIProvider, so a
// cached shopping provider is only valid for the same UI provider; changing terminals re-resolves.
uintptr_t g_cachedUiForShopping = 0;
// Authoritative CEntityComponentShoppingProvider captured at its RegisterEvents virtual. See the
// block above ResolveShoppingProvider for why this is the stable source every provider fix should
// use instead of guessing field offsets off a ShopUIProvider.
uintptr_t g_capturedProvider = 0;

constexpr size_t   kRelaySize = 14;    // FF 25 00000000 + 8-byte absolute target
constexpr uint32_t kMaxBuyQty = 100;   // sanity bound on one confirmed purchase
// Spawn height for every item the mod creates (verification AND confirmed purchases), relative to
// the player, in metres on Z. -0.3 put the item at the player's feet where it visibly popped into
// view; -10 is below the floor of view (the ghost container itself sits at -30) so the item is
// never seen before the deferred stow pulls it into the container. Still deep inside the zone.
constexpr double   kItemDrop  = 10.0;

// Sell side. sub_145224280 = CEntityComponentShopUIProvider::SendShopSellRequest:
//   rcx = provider, rdx = 2480-byte shop item entry, r8 = quantity (int), r9b = whole-stack flag.
// The entry's +0x970 is the EntityClassGUID (same as the buy side); +0x304 is a float client_price
// (the value the engine logs as client_price when it builds SShopSellRequest). Offline there is no
// authority to take the items or pay us, so we erase matching entries from the ghost container and
// credit the wallet locally through the same ledger entry point the contract rewards use.
using SellFn = void(__fastcall*)(uintptr_t provider, uintptr_t item, int quantity, uint8_t wholeStack);
constexpr uintptr_t kSellRva          = 0x5224280;
constexpr uintptr_t kSellCallRvaA     = 0x50DA19B;   // confirm-transaction modal
constexpr uintptr_t kSellCallRvaB     = 0x51A10A2;   // second caller
constexpr size_t    kItemPriceOff     = 0x304;       // float client_price on the shop item entry
constexpr uint32_t  kMaxSellQty       = 1000;        // sanity bound on one confirmed sell

// CEntityComponentShopUIProvider of the open panel. RmAuthoritySetTransactionMode, SendShopBuy-
// Request and SendShopSellRequest all receive it, so it is cached from each of them. The standard-
// buy hook's provider is CEntityComponentShoppingProvider instead -- a different class, where +392
// and +5936 mean nothing -- so anything that has to touch the UI provider (the success flash, the
// EShopTransactionState at +0x1728, the local player id) goes through this cached pointer.
uintptr_t g_uiProvider = 0;
// shopComp -> the ShopUIProvider that owns it. The panel takeover records every mapping it sees, so
// a long-press-F buy that happens while the panel is closed (and g_uiProvider is therefore 0) can
// still find the UI object it needs to send the success flash and clear +0x1728.
std::map<uintptr_t, uintptr_t> g_uiByShopComp;
uintptr_t ShopCompOf(uintptr_t provider, bool uiProvider);   // defined further down
// Re-entrancy guards. Spawning an entity and crediting the wallet both run engine code that can
// call back into the shop UI on the same thread; without these the hook re-enters itself.
thread_local bool t_inBuyHook  = false;
thread_local bool t_inSellHook = false;

struct ReentryGuard {
    bool& flag;
    explicit ReentryGuard(bool& f) : flag(f) { flag = true; }
    ~ReentryGuard() { flag = false; }
    ReentryGuard(const ReentryGuard&) = delete;
    ReentryGuard& operator=(const ReentryGuard&) = delete;
};

// ---- offline shop gates ---------------------------------------------------------------------------
// The shop panel renders nothing offline for two independent reasons, both keyed off the same
// network-state block:
//   * CShopManager::RegisterShop (0x51F62E0) skips its whole body when byte[0x9E690E6] != 0
//     ("not connected"), so the shop never registers and its location list stays empty;
//   * the three UI converters stack sub_1450BCB00/BCD00/BCF10 return early when byte[0x9E690E5] == 0
//     ("not connected"), so the panel gets no rows at all -- only its frame.
// Each of the four sites is a single short jump; replacing it with NOPs lets the engine's own code
// run. Nothing else in the network-state block is touched, so no other online-only path wakes up.
constexpr uintptr_t kGateRva_ShopEnabled = 0x9E68D88;   // byte 0: the shop system is enabled
constexpr uintptr_t kGateRva_Connected   = 0x9E690E5;   // byte 0: services connected (UI renders)
constexpr uintptr_t kGateRva_NotConn     = 0x9E690E6;   // byte 1: not connected (RegisterShop skips)
constexpr uintptr_t kGateRva_Register    = 0x51F6390;   // jnz 0x51F66A4 (6 B)
constexpr uintptr_t kGateRva_UiBuy       = 0x50BCB0B;   // jz  0x50BCB4F (2 B)
constexpr uintptr_t kGateRva_UiSell      = 0x50BCD0B;   // jz  0x50BCD52 (2 B)
constexpr uintptr_t kGateRva_UiLoc       = 0x50BCF17;   // jz  0x50BCF25 (2 B)
constexpr uintptr_t kShopReqRva          = 0x5250010;   // sub_145250010: sends sss-shop.inventory.get

// ---- panel takeover: drive the UI provider instead of waiting for the authority ---------------
// sub_14520DEE0 = CEntityComponentShopUIProvider::RmAuthoritySetTransactionMode. It is the one
// engine entry that selects buy/sell mode, calls LoadBuyingInfo/LoadSellingInfo and sets the
// provider's 5952 state. We replace its 5-byte prologue with an E9 to our own implementation:
// no authority packet is involved and no trampoline is needed (we never call the original).
// Shared wrappers / vectors, all relative to the provider:
//   +0x1580 wrapper -> +0x1588 = transaction mode
//   +0x1568 begin / +0x1570 end  : 136-byte SLocation list filled by ClReceiveShopInventory
//   +0x5696                     : selected SLocation (136 bytes, copied field by field)
//   +0x298 wrapper -> +0x2A0/+0x2A8 : 352-byte SItem rows built by LoadBuyingInfo
//   +0x14C0 wrapper -> +0x14C8/+0x14D0 : the 352-byte rows ClLoadItemList actually reads
constexpr uintptr_t kSetModeRva        = 0x520DEE0;
constexpr uint8_t   kSetModePrologue[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };
constexpr size_t    kProvModeWrap      = 0x1580;
constexpr size_t    kProvState         = 5952;
constexpr size_t    kProvLocBegin      = 0x1568;
constexpr size_t    kProvLocEnd        = 0x1570;
constexpr size_t    kProvSelectedLoc   = 5696;
constexpr size_t    kProvBuyWrap       = 0x298;
constexpr size_t    kProvUiBuyWrap     = 0x14C0;
constexpr size_t    kUiItemSize        = 352;

// ---- sell list: drive RcvLoadSellingItems directly (no async query) ---------------------------
// LoadSellingInfo (0x51783C0) queries a ShardGraphQueryApi that is null offline, so it always ends
// at "ShardGraphQueryApi unavailable (shard not persisted)" with zero rows. Its real row builder is
// CEntityComponentShopUIProvider::RcvLoadSellingItems (0x51E3320): a plain synchronous function that
// takes an array of 184-byte query rows, builds the 352-byte UI rows (name / price / stack / icon
// via the item definition) and fills BOTH the sell vector (+0x14E8) and the location vector (+0x1568).
// The 184-byte row is zero-initialised by 0x50355F0 (SItemRow ctor) and only needs +8 entity id,
// +16 entity class, +24 qword 0, +32 quantity, +72/+73 flags. That is exactly the cargo-elevator
// pattern: feed the engine's own real function from the local snapshot, never fake a future/callback.
constexpr uintptr_t kRcvSellingRva   = 0x51E3320;   // RcvLoadSellingItems(provider, name24, vec*, n5)
constexpr uintptr_t kInitSellRowRva  = 0x50355F0;   // SItemRow ctor over a 184-byte buffer
constexpr size_t    kSellRowSize     = 184;
constexpr size_t    kSnapEntrySize   = 80;          // one live snapshot row
constexpr size_t    kSnapEntityOff   = 0x00;
constexpr size_t    kSnapClassOff    = 0x10;        // 16B EntityClassGUID
constexpr size_t    kSnapQtyOff      = 0x28;
constexpr size_t    kClassFromGuidSlot = 0x18;      // class registry: EntityClassGUID -> class
constexpr size_t    kCompSellFlagOff = 832;         // CEntityComponentShop: "sell data loaded"

using WrapFn      = uintptr_t(__fastcall*)(uintptr_t*);          // sub_14040E4E0
using LoadListFn  = void(__fastcall*)(uintptr_t);                // LoadBuyingInfo / LoadSellingInfo
using SelectLocFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);// sub_145045220
using ClearVecFn  = void(__fastcall*)(uintptr_t*);               // sub_145268C40 (352-byte vector)
using ClearVec136Fn = void(__fastcall*)(uintptr_t*);             // sub_145268C90 (136-byte vector)
using InsertVecFn = void(__fastcall*)(uintptr_t*, uintptr_t, uintptr_t, size_t); // sub_144FBFE40
using InitRowFn   = uintptr_t(__fastcall*)(uintptr_t);           // sub_1450355F0
using RcvSellFn   = void(__fastcall*)(uintptr_t, const void*, void*, char); // sub_1451E3320
// The two shop-dependent gates RcvLoadSellingItems runs per row. Both are silent on refusal, and the
// one message the engine does emit goes to Game.log on a channel the release build filters out -- so
// a "4 rows handed, 0 landed" run leaves no trace anywhere. Probed for the log only.
using SellGateAFn = uint8_t(__fastcall*)(uintptr_t comp, uintptr_t cls);            // sub_14516C670
using SellGateBFn = uint8_t(__fastcall*)(uintptr_t provider, uintptr_t cls, uintptr_t); // sub_1450CED50
using ShopCompFn  = uintptr_t(__fastcall*)(uintptr_t);           // sub_143F3C190: provider -> Shop comp
// CEntityComponentShopUIProvider::RmShopFlowResponse (sub_145217310 / RVA 0x5217310).
// This is the ONLY thing that closes the confirm-modal spinner. With result==0 (Success) it
// writes +0x1728=2 then, at LABEL_55, calls sub_14283EB00(uiProvider+0x15A0, playerId,
// [+0x220]) which posts the UI event that dismisses the modal. The engine invokes it from
// inside SendShopBuyRequest / SendShopSellRequest (sub_145223880 / sub_145224280) -- exactly
// the calls our hooks consume -- so offline it is never called and the modal spins forever.
// ShoppingProvider::OnShopFlowResponse (g_flowResponse) is a DIFFERENT class: it closes the
// server transaction but never touches the UI modal. Call convention, from the engine's own
// site at 0x145223ACB: rcx=uiProvider, rdx=[uiProvider+0x1730]=playerId, r8b=result, r9d=1.
// The entry gate is `if (auth_byte == 0) return`; offline auth=1 so the call proceeds.
using UiFlowResponseFn = void(__fastcall*)(uintptr_t uiProvider, uint64_t playerId,
                                            uint8_t result, int transactionResult);
constexpr uintptr_t kUiFlowResponseRva = 0x5217310;
// ClLoadItemList: the only builder of the panel's 2480-byte UI vector at provider+0x2D0.
constexpr uintptr_t kClLoadItemListRva = 0x50DA990;
using LoadItemListFn = void(__fastcall*)(uintptr_t, int);
LoadItemListFn g_loadItemList = nullptr;
// ClGetSelectedLocationData: returns &vector[idx] (216-byte rows) or a fallback/0.
constexpr uintptr_t kGetSelectedLocRva = 0x50DA7F0;
using GetSelectedLocFn = uintptr_t(__fastcall*)(uintptr_t);

// ---- the confirm button: repair the three gate inputs the canvas never writes ------------------
// CEntityComponentShopUIProvider::ClConfirmTransactionModal (0x50D9EB0) is the ONLY thing that ever
// calls SendShopBuyRequest / SendShopSellRequest from the panel. It has exactly one caller:
// OnBindingsTrigger at 0x51A0F18 (`call sub_1450D9EB0`, the shopUI/transactionModal/confirm binding).
// Three gates run before it reaches the buy/sell call sites we already patched, and all three read
// state that offline is never filled:
//
//   +0x1048 quantity   `v29 = *(_DWORD *)(a1 + 4168); if (v29 <= 0)` -> "called with invalid quantity"
//   +0xD78  disabled   `mov rax,[rbx+0D78h] / shr rax,3Fh / jnz ok` -- the SIGN BIT must be set, so
//                      the value must be NEGATIVE, otherwise "called while transaction was disabled"
//   +0x3F8  selection  `v18 < 0 || v18 >= (+0x350 - +0x348)/2480` -> "invalid item selection index"
//
// +0x1048 and +0xD78 are only ever written by ClModalQuantityMultiplied (0x50DBA90), which is reached
// from the 288-byte location rows (+0xE78 / +0xEF0) and bails at its own first gate:
//   `if (!SInventoryId::IsValid(ClGetSelectedLocationData(a1) + 0x14))` -> "Invalid inventory
//    selection at CEntityComponentShopUIProvider::ClSetModalIsActive"
// Offline every SLocation carries `owner=0, type=11` at +0xA0, which IsValid rejects (valid is
// `owner==0 && type==0xA` or `owner!=0 && type!=0xC`). So the quantity is never set, the disabled
// state is never cleared, and the confirm button does exactly nothing -- the reported "the panel has
// a full buy and sell list but nothing can be bought". The modal row list at +0x348 IS built (50 rows
// for buy at Kel-To, 4 for sell), so only these two scalars are missing.
//
// So we take the single call site over, repair the inputs, and hand the call straight back to the
// engine: its own modal logic then runs, reaches the already-patched buy/sell call sites, and our
// local transaction implementation does the rest. Nothing is faked and no behaviour is duplicated.
constexpr uintptr_t kConfirmModalRva = 0x50D9EB0;
constexpr uintptr_t kConfirmCallRva  = 0x51A0F18;   // in OnBindingsTrigger, the confirm binding
constexpr size_t    kUiDirOff        = 0x220;       // 0 = buying, 1 = selling
constexpr size_t    kUiQtyOff        = 0x1048;      // transaction quantity (int)
constexpr size_t    kUiDisabledOff   = 0xD78;       // negative == enabled
constexpr size_t    kUiSelIndexOff   = 0x3F8;       // index into the +0x348 modal rows
constexpr size_t    kUiModalBegin    = 0x348;       // the 2480-byte rows the modal confirms against
constexpr size_t    kUiModalEnd      = 0x350;
constexpr size_t    kUiListBegin     = 0x14C8;      // the full 352-byte panel rows, for the log only
constexpr size_t    kUiListEnd       = 0x14D0;
constexpr size_t    kUiListRowSize   = 352;
constexpr size_t    kUiRowSize       = 2480;
using ConfirmModalFn = void(__fastcall*)(uintptr_t provider);
ConfirmModalFn g_confirmModal = nullptr;

// ---- authority: the shop system believes this client runs the server --------------------------
// Every shop mutation starts with ShopUtilities::CheckAuthority (0x50D4BF0):
//   if (entity is not a live handle || vtbl[0x7A8](entity) != 0) return 1;  // allowed
//   log "Tried to execute ... without Authority"; return 0;                 // refused
// Offline the client entity is never authoritative, so the answer is always 0 and 45 call sites
// across the shop system bail out -- including UpdateInventoryFromServiceData, which then never
// reaches LoadInventoryFromJSON (a 2026-12-12 Game.log shows one refusal per shop, and the feed
// ends at "0 items nothing was accepted"). There is no server to defer to, so the honest answer
// offline is "yes" for every one of them.
//
// The 3-byte patch is `mov al,1; ret`: the function returns a char, so this is its whole contract.
// Only the first bytes are checked before writing, so a moved function is skipped, not corrupted.
constexpr uintptr_t kCheckAuthorityRva = 0x50D4BF0;   // ShopUtilities::CheckAuthority
constexpr uintptr_t kShopAvailRva      = 0x516DCF0;   // CEntityComponentShop::IsShopAvailableForInventoryUpdates
// ClReceiveShopInventory starts with `entity->vtbl[1968](); if (al) return;` -- an authority
// gate that drops the whole inventory packet. Offline the patched entity answers non-zero, so
// without this NOP the receive chain never builds the 136B locations or the 352B selling rows.
// The jump is 6 bytes at 0x50DDE71: 0F 85 57 04 00 00.
constexpr uintptr_t kClReceiveGateRva  = 0x50DDE71;
constexpr uint8_t   kClReceiveGate[6]  = { 0x0F, 0x85, 0x57, 0x04, 0x00, 0x00 };
constexpr uint8_t   kAlwaysTrue[3]     = { 0xB0, 0x01, 0xC3 };          // mov al,1 ; ret
constexpr uint8_t   kFnPrologue[5]     = { 0x48, 0x89, 0x4C, 0x24, 0x08 };  // mov [rsp+8], rcx

bool       g_enabled   = true;
bool       g_hint      = true;
bool       g_installed = false;
uintptr_t  g_base      = 0;
BuyFn      g_buy       = nullptr;
SellFn     g_sell      = nullptr;
StowFn     g_stow      = nullptr;
SetStateFn g_setState  = nullptr;
FlashFn    g_flash     = nullptr;
ClearVec136Fn g_clearVec136 = nullptr;
ShopCompFn    g_shopComp    = nullptr;
UiFlowResponseFn g_uiFlowResponse = nullptr;

// ---- offline shelf: feed the engine's own CShopInventory on the global-shop RPC failure ---------
// Ordinary NPC shops share ONE CShopInventory, loaded by CEntityComponentShop::AsyncQueryGlobalShopInventory
// (sub_1450AD9A0) -> callback sub_1450512F0. Offline the `sss-shop.inventory.global.get` RPC fails,
// so the callback takes its failure branch and never calls CShopInventory::LoadInventoryFromJSON
// (sub_1451750E0). The callback decides success/failure with `cmp [rdx+0x30],0; jnz fail` at RVA
// 0x5051318 (10 bytes). We replace those 10 bytes with a call to our hook: on failure it zeroes
// the error code and points +0x40 at a small locally-generated Inv JSON, then returns straight to
// the success branch (RVA 0x5051322) -- so the engine parses the shelf with its own code, builds its
// own 880-byte entries and resolves every GUID through its own class registry. On success we do
// nothing, so an online RPC is never disturbed.
//
// The JSON is a FIXED, small set (tools/gen_shop_inventory.py -> data/shop_inventory.json, ~126
// items), never the whole UEX feed: loading everything at once would blow the game up. It is read
// once into a process-lifetime string so the pointer handed to the engine stays valid.
constexpr uintptr_t kRpcCbPatchRva  = 0x5051318;   // cmp [rdx+30],r12d ; jnz fail  (10 bytes)
constexpr uintptr_t kRpcCbResumeRva = 0x5051322;   // mov rcx,[rbx+40] -- success branch entry
constexpr size_t    kRpcCbPatchLen  = 10;
constexpr size_t    kRpcErrOff      = 0x30;        // a2+0x30: RPC error code, 0 = success
constexpr size_t    kRpcDataOff     = 0x40;        // a2+0x40: JSON data pointer on success

bool       g_shelfEnabled = true;
bool       g_feedEnabled  = true;
bool       g_authEnabled  = true;
bool       g_panelEnabled = true;
std::string g_shelfJson;                          // process-lifetime JSON buffer for the engine

// ---- per-shop feed: the panel's own receive chain ---------------------------------------------
// RegisterShop's request hook proves the shop registered, but suppressing `sss-shop.inventory.get`
// leaves the panel with nothing to show (a 2026-12-12 run logged 20 shops registered, every one with
// `CEntityComponentShop 0x0`, and the panel empty). The service's answer is applied by
// CEntityComponentShop::HandleComponentEvent (0x5157BE0): it reads root["Collection"]["Inventory"],
// hands the array to UpdateInventoryFromServiceData (0x524B320) -> CShopInventory::LoadInventoryFromJSON
// (0x51750E0), which builds the 880-byte entries at comp+0x2A8 and rebuilds the 112-byte temp vector
// the UI reads. Feeding that same entry point with our shelf is therefore the engine's own path, not
// a re-implementation: GUIDs resolve through the class registry, prices land where the buy/sell hooks
// read them, and the categories/locations are derived by the engine.
//
// ClReceiveShopInventory (0x50DDE40) is then called to push the freshly built entries into the
// shopping providers the open panel listens on.
constexpr uintptr_t kJsonParseRva       = 0x7A34BE0;   // sub_147A34BE0(char* text, 0, 0) -> DOM root
constexpr uintptr_t kJsonMemberRva      = 0x7A342F0;   // sub_147A342F0(node, key) -> member node or 0
constexpr uintptr_t kJsonReleaseRva     = 0x7A33F00;   // sub_147A33F00(node): drop the root
constexpr uintptr_t kCompHandleEventRva = 0x5157BE0;   // CEntityComponentShop::HandleComponentEvent
constexpr uintptr_t kCompReceiveRva     = 0x50DDE40;   // CEntityComponentShop::ClReceiveShopInventory
constexpr size_t    kCompInvBegin       = 0x2A8;       // vector<880B ShopInventoryEntry> begin
constexpr size_t    kCompInvEnd         = 0x2B0;       // ... end
constexpr size_t    kShopEntrySize      = 880;         // sizeof(ShopInventoryEntry)

using JsonParseFn   = uintptr_t(__fastcall*)(const char* text, uintptr_t a2, uintptr_t a3);
using JsonMemberFn  = uintptr_t(__fastcall*)(uintptr_t node, const char* key);
using JsonReleaseFn = void(__fastcall*)(uintptr_t node);
using ShopEventFn   = void(__fastcall*)(uintptr_t comp, void* ev);
using ShopRecvFn    = char(__fastcall*)(uintptr_t comp);

// The service payload the panel expects: root -> "Collection" -> "Inventory". Our shelf file is the
// bare {"Inventory":[...]}, so the wrapper is added once. Two id spellings are prepared because the
// reader has to accept both: the shipped Inv_*.json spells an item id as {"ID":{"ID":["<guid>"]}},
// while LoadInventoryFromJSON reads the "ID" member as a string node.
std::string g_shelfWrappedNested;   // as shipped:  "ID":{"ID":["<guid>"]}
std::string g_shelfWrappedFlat;     // flattened:  "ID":"<guid>"

// {"ID":{"ID":["<guid>"]}} -> {"ID":"<guid>"} for the whole shelf. Only that exact literal is
// touched, so nothing else in the JSON can be damaged.
std::string FlattenShelfIds(const std::string& in) {
    static const char kFrom[] = "\"ID\":{\"ID\":[\"";
    constexpr size_t kFromLen = sizeof(kFrom) - 1;
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        if (in.compare(i, kFromLen, kFrom) == 0) {
            i += kFromLen;
            out += "\"ID\":\"";
            while (i < in.size() && in[i] != '"') out += in[i++];
            if (i < in.size()) ++i;                          // the guid's closing quote
            if (in.compare(i, 2, "]}") == 0) i += 2;          // the wrapper's ]}
            out += '"';
            continue;
        }
        out += in[i++];
    }
    return out;
}

// ---- per-terminal shelves from UEX items_prices_all (all eligible rows, no cap) ---------------
// shop_shelves.txt is generated by tools/gen_shop_shelves.py. Its layout is deliberately
// line-oriented: an "ID <terminal> <count> <name>" header followed by one bare JSON object.
// shop_index.txt maps the game's shop entity name (IEntity vtbl+120) to a UEX terminal id.
struct ShelfPayload {
    std::string nested;   // {"Collection":{"Inventory":[...nested ID...]}}
    std::string flat;     // {"Collection":{"Inventory":[...flat ID...]}}
};
std::map<std::string, std::string>   g_shelfIdByName;
std::map<std::string, std::string>   g_terminalName;     // id -> normalised UEX terminal name
std::map<std::string, ShelfPayload>  g_terminalShelves;
// Shops the binding table declares as having NO items shelf (bar, landing service, ship showroom,
// rental desk, commodity exchange). Recorded explicitly so ShelfForEntity can say "known empty"
// instead of falling through to a name guess.
std::map<std::string, std::string>   g_noShelf;          // entity name -> reason
// shopKey (entity id) -> UEX terminal id, captured at RegisterShop so the feed tick can pick the
// same shelf without re-deriving the entity name; guid -> buy price for the standard-buy hook.
std::map<uint64_t, std::string>      g_keyToTerminal;
std::map<std::string, int64_t>       g_guidBuyPrice;
// Sell price per GUID. The engine's own client_price (+0x304 on the 2480-byte entry) is 0 for sell
// rows built out of the ghost container, so the wallet credit had nothing to work from and every
// sale logged "sell price 0.000 out of range - items removed, no credit". UEX carries SellPrice on
// the same row as BuyPrice, so index it here and use it as the fallback.
std::map<std::string, int64_t>       g_guidSellPrice;

// Pull every "ID":{"ID":["<guid>"]} ... "BuyPrice":<n> pair out of a shelf. The generator writes
// one flat line per terminal in a fixed order, so a simple forward scan is enough; the standard
// buy hook needs only this number (auction-free UEX price_buy, already filtered > 0).
void IndexPrices(const std::string& raw) {
    static const char kIdKey[] = "\"ID\":[\"";
    static const char kPrice[] = "\"BuyPrice\":";
    static const char kSell[]  = "\"SellPrice\":";
    size_t pos = 0;
    while ((pos = raw.find(kIdKey, pos)) != std::string::npos) {
        const size_t g0 = pos + sizeof(kIdKey) - 1;
        const size_t g1 = raw.find('"', g0);
        if (g1 == std::string::npos) break;
        const size_t p1 = raw.find(kPrice, g1);
        if (p1 == std::string::npos || p1 - g1 > 512) break;
        const std::string guid = raw.substr(g0, g1 - g0);
        const char* const num = raw.c_str() + p1 + sizeof(kPrice) - 1;
        char* end = nullptr;
        const long long v = strtoll(num, &end, 10);
        if (end && end != num && v > 0) g_guidBuyPrice[guid] = v;
        // SellPrice sits immediately after BuyPrice in the same object the generator writes.
        const size_t p2 = raw.find(kSell, p1);
        if (p2 != std::string::npos && p2 - p1 < 96) {
            const char* const snum = raw.c_str() + p2 + sizeof(kSell) - 1;
            char* send = nullptr;
            const long long sv = strtoll(snum, &send, 10);
            if (send && send != snum && sv > 0) g_guidSellPrice[guid] = sv;
        }
        pos = g1 + 1;
    }
}

ShelfPayload WrapShelf(const std::string& raw) {
    ShelfPayload p;
    IndexPrices(raw);
    p.nested = "{\"Collection\":" + raw + "}";
    p.flat   = "{\"Collection\":" + FlattenShelfIds(raw) + "}";
    return p;
}

const char* ShopEntityName(uintptr_t entity) {
    if (!entity) return nullptr;
    __try {
        return reinterpret_cast<const char*>(VCall<uintptr_t>(entity, 120));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool LoadTerminalShelves() {
    char path[MAX_PATH];
    if (!ModLogSibling(path, sizeof(path), "shop_shelves.txt")) {
        Log("[!] shop shelves: no data folder (SC_OFFLINE_MOD_LOG unset) - per-shop shelves disabled");
        return false;
    }
    FILE* f = _fsopen(path, "rb", _SH_DENYNO);
    if (!f) { Log("[!] shop shelves: cannot open %s", path); return false; }
    // One shelf is ~100 KB; a 1 MB stack array would blow the default thread stack. Use the heap.
    const size_t kLineCap = 1 << 20;
    std::vector<char> buf(kLineCap);
    char* const line = buf.data();
    std::string pending;
    size_t terminals = 0;
    while (fgets(line, static_cast<int>(kLineCap), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (line[0] == '#') continue;
        if (strncmp(line, "ID ", 3) == 0) {
            char id[32] = {}, nm[128] = {};
            // "ID <id> <count> <terminal name>" -- parse id, then the remainder after two tokens.
            if (sscanf_s(line + 3, "%31s", id, static_cast<unsigned>(sizeof(id))) == 1) {
                pending = id;
                const char* p = line + 3;
                while (*p && !isspace(static_cast<unsigned char>(*p))) ++p;   // skip id
                while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
                while (*p && !isspace(static_cast<unsigned char>(*p))) ++p;   // skip count
                while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
                strncpy_s(nm, sizeof(nm), p, _TRUNCATE);
                // Normalise the terminal name the SAME way the shop entity name is normalised
                // before matching: lower-case, alphanumerics only. The old code only lower-cased
                // and kept spaces/apostrophes ("cousin crow's orison"), while the matcher stripped
                // every non-alphanumeric from the shop name -- the two could never be substrings of
                // each other, so the fuzzy branch was dead code and every shop fell back.
                std::string normName;
                for (const char* c = nm; *c; ++c) {
                    const unsigned char u = static_cast<unsigned char>(*c);
                    if (isalnum(u)) normName += static_cast<char>(tolower(u));
                }
                if (normName.size() >= 3) g_terminalName[pending] = normName;
            }
            continue;
        }
        if (!pending.empty() && line[0] == '{') {
            g_terminalShelves[pending] = WrapShelf(line);
            pending.clear();
            ++terminals;
        }
    }
    fclose(f);

    if (ModLogSibling(path, sizeof(path), "shop_index.txt")) {
        f = _fsopen(path, "rb", _SH_DENYNO);
        if (f) {
            while (fgets(line, static_cast<int>(kLineCap), f)) {
                size_t len = strlen(line);
                while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
                if (line[0] == '#' || line[0] == 0) continue;
                // "<entity name>|<terminal id>|<note>"  -- id 0 means "explicitly no items shelf".
                char* bar = strchr(line, '|');
                if (!bar) continue;
                *bar = 0;
                char* id = bar + 1;
                char* note = strchr(id, '|');
                if (note) *note = 0;
                if (!*line || !*id) continue;
                const long tid = strtol(id, nullptr, 10);
                if (tid > 0) g_shelfIdByName[line] = id;
                else g_noShelf[line] = note ? note + 1 : "";
            }
            fclose(f);
        }
    }
    Log("[+] shop shelves: %zu UEX terminals, %zu bound shops, %zu declared empty", terminals,
        g_shelfIdByName.size(), g_noShelf.size());
    return terminals > 0;
}

std::string NormalizeName(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char ch : in) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (isalnum(u)) out += static_cast<char>(tolower(u));
    }
    return out;
}

// Return this shop's shelf, or nullptr when the binding table says it has none.
// The returned strings are stored in the map, so pointers stay valid.
//
// Resolution order, and every step is an EQUALITY test -- there is no prefix, substring or
// similarity guess anywhere:
//   1. terminal captured at RegisterShop for this exact entity id (fast path)
//   2. shop_index.txt binding            "<entity name>|<terminal id>"
//   3. shop_index.txt declared-empty     "<entity name>|0|<reason>"
//   4. fully normalised name equality against a UEX terminal name
//   5. nothing -> empty shop + a log line naming the shop
//
// The 125-item shop_inventory.json shelf used to be the fallback here. It is NOT a shelf: it is the
// global CShopInventory payload for the RPC-failure hook, and using it as every shop's stock hid
// the two real matching bugs behind plausible-looking data. Unmatched shops now stay empty.
ShelfPayload* ShelfForEntity(uintptr_t entity, uint64_t shopKey = 0) {
    // First: a terminal captured at RegisterShop for this exact entity id.
    if (shopKey) {
        auto k = g_keyToTerminal.find(shopKey);
        if (k != g_keyToTerminal.end()) {
            auto s = g_terminalShelves.find(k->second);
            if (s != g_terminalShelves.end()) {
                Log("[shop] shelf: key 0x%llX -> UEX terminal %s",
                    static_cast<unsigned long long>(shopKey), k->second.c_str());
                return &s->second;
            }
        }
    }
    const char* name = entity ? ShopEntityName(entity) : nullptr;
    if (!name) {
        Log("[!] shop shelf: no name for entity 0x%llx / key 0x%llX - shop left empty",
            static_cast<unsigned long long>(entity), static_cast<unsigned long long>(shopKey));
        return nullptr;
    }
    const std::string key(name);

    // Binding table (shop_index.txt), with and without the SCShop_ prefix.
    auto it = g_shelfIdByName.find(key);
    if (it == g_shelfIdByName.end() && key.compare(0, 7, "SCShop_") == 0)
        it = g_shelfIdByName.find(key.substr(7));
    if (it != g_shelfIdByName.end()) {
        auto s = g_terminalShelves.find(it->second);
        if (s != g_terminalShelves.end()) {
            if (shopKey) g_keyToTerminal[shopKey] = it->second;
            Log("[shop] shelf: %s -> UEX terminal %s (bound)", key.c_str(), it->second.c_str());
            return &s->second;
        }
        Log("[!] shop shelf: %s bound to terminal %s but that shelf is not loaded",
            key.c_str(), it->second.c_str());
    }

    // Declared empty: a bar, a landing service, a ship showroom, a rental desk, the commodity
    // exchange. Saying so out loud is the whole point -- these used to silently inherit whatever
    // the matcher guessed.
    auto none = g_noShelf.find(key);
    if (none == g_noShelf.end() && key.compare(0, 7, "SCShop_") == 0)
        none = g_noShelf.find(key.substr(7));
    if (none != g_noShelf.end()) {
        Log("[shop] shelf: %s is declared empty (%s) - nothing to feed", key.c_str(),
            none->second.c_str());
        return nullptr;
    }

    // Exact normalised terminal name (e.g. SCShop_CousinCrows_Orison -> "cousincrowsorison"
    // matches UEX "Cousin Crow's Orison" exactly). Full equality only.
    const std::string norm = NormalizeName(key);
    for (const auto& kv : g_terminalName) {
        if (kv.second == norm) {
            auto s = g_terminalShelves.find(kv.first);
            if (s != g_terminalShelves.end()) {
                if (shopKey) g_keyToTerminal[shopKey] = kv.first;
                Log("[shop] shelf: %s -> UEX terminal %s (exact name)", key.c_str(), kv.first.c_str());
                return &s->second;
            }
        }
    }

    Log("[!] shop shelf: '%s' is not in shop_index.txt (%zu bound, %zu declared empty) - shop "
        "stays empty. If UEX really stocks this shop, add a BINDINGS line in "
        "tools/gen_shop_shelves.py; do not add a name-matching rule.", key.c_str(),
        g_shelfIdByName.size(), g_noShelf.size());
    return nullptr;
}

size_t ShopInventoryCount(uintptr_t comp) {
    if (!comp) return 0;
    __try {
        const uintptr_t b = *reinterpret_cast<uintptr_t*>(comp + kCompInvBegin);
        const uintptr_t e = *reinterpret_cast<uintptr_t*>(comp + kCompInvEnd);
        if (!b || e < b) return 0;
        return (e - b) / kShopEntrySize;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// One pass of the engine's own apply: parse the payload, take Collection.Inventory, run the handler.
size_t ApplyShelf(uintptr_t comp, const std::string& json) {
    uintptr_t root = 0;
    __try {
        root = reinterpret_cast<JsonParseFn>(g_base + kJsonParseRva)(json.c_str(), 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        root = 0;
    }
    if (!root) { Log("[!] shop feed: the shelf JSON did not parse"); return 0; }

    uintptr_t inv = 0;
    __try {
        const uintptr_t coll = reinterpret_cast<JsonMemberFn>(g_base + kJsonMemberRva)(root, "Collection");
        inv = reinterpret_cast<JsonMemberFn>(g_base + kJsonMemberRva)(coll ? coll : root, "Inventory");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        inv = 0;
    }
    if (!inv) {
        Log("[!] shop feed: no Collection.Inventory in the shelf");
        __try { reinterpret_cast<JsonReleaseFn>(g_base + kJsonReleaseRva)(root); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return 0;
    }

    // The handler only reads *ev (the DOM root); a 32-byte stand-in is enough.
    uintptr_t ev[4] = { root, 0, 0, 0 };
    __try {
        reinterpret_cast<ShopEventFn>(g_base + kCompHandleEventRva)(comp, ev);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop feed: HandleComponentEvent faulted");
    }
    const size_t n = ShopInventoryCount(comp);
    __try { reinterpret_cast<JsonReleaseFn>(g_base + kJsonReleaseRva)(root); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

// M1 diagnostic. "Missing Inventory EntityClassGUID" in the buy path has two causes that look
// identical in the log: an empty shelf, or a shelf whose GUIDs LoadInventoryFromJSON skipped. Only
// the component can tell them apart, so probe the built entries once per feed.
void DiagnoseShelf(uintptr_t comp, size_t n) {
    if (!comp || !n) return;
    __try {
        const uintptr_t b = *reinterpret_cast<uintptr_t*>(comp + kCompInvBegin);
        const uintptr_t e = *reinterpret_cast<uintptr_t*>(comp + kCompInvEnd);
        if (!b || e <= b) { Log("[shop] shelf probe: the 880-byte vector is empty"); return; }
        size_t withGuid = 0, shown = 0;
        for (uintptr_t p = b; p + kShopEntrySize <= e; p += kShopEntrySize) {
            const uint64_t* g = reinterpret_cast<const uint64_t*>(p + 0x2B0);
            if (!g[0] && !g[1]) continue;
            ++withGuid;
            if (shown < 3) {
                Log("[shop] shelf probe: entry %zu guid %016llX%016llX",
                    static_cast<size_t>((p - b) / kShopEntrySize),
                    static_cast<unsigned long long>(g[1]), static_cast<unsigned long long>(g[0]));
                ++shown;
            }
        }
        Log("[shop] shelf probe: %zu entries, %zu carry a class GUID%s", n, withGuid,
            withGuid ? "" : " - every buy will report 'Missing Inventory EntityClassGUID'");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: shelf probe faulted");
    }
}

// Which terminal a shop component was last fed for. UpdateInventoryFromServiceData REPLACES the
// whole 880-byte vector (sub_144FAFCA0), so re-feeding does not stack shelves; the old `have > 0`
// early-out only existed to avoid the per-entry re-init, and it also froze the shelf of any shop
// that registered twice under a different identity.
std::map<uintptr_t, uint64_t> g_compFedKey;

// Fill this shop's component with the offline shelf, then push it to the panel's providers.
size_t FeedShop(uintptr_t comp, uintptr_t entity, uint64_t shopKey = 0) {
    if (!comp || !g_base) return 0;
    ShelfPayload* shelf = ShelfForEntity(entity, shopKey);
    if (!shelf || shelf->flat.empty()) {
        // ShelfForEntity already logged why. Keep one line here so a "shop is empty" report can be
        // matched to the entity id without scrolling.
        Log("[shop] feed: nothing to feed for entity 0x%llx / key 0x%llX (no UEX shelf)",
            static_cast<unsigned long long>(entity), static_cast<unsigned long long>(shopKey));
        return 0;
    }
    const size_t have = ShopInventoryCount(comp);
    if (have > 0) {
        auto it = g_compFedKey.find(comp);
        if (it != g_compFedKey.end() && it->second == shopKey) {
            Log("[shop] feed: shop already holds %zu items for key 0x%llX - left alone", have,
                static_cast<unsigned long long>(shopKey));
            return have;
        }
        Log("[shop] feed: shop holds %zu items from key 0x%llX, now key 0x%llX - re-feeding",
            have, static_cast<unsigned long long>(it == g_compFedKey.end() ? 0 : it->second),
            static_cast<unsigned long long>(shopKey));
    }
    size_t n = ApplyShelf(comp, shelf->flat);
    const char* which = "flat id";
    if (n == 0) { n = ApplyShelf(comp, shelf->nested); which = "nested id"; }
    // CEntityComponentShop::IsItemTypeSellAllowed (0x516C670) short-circuits to "not sellable" when
    // byte[comp+832]==0 ("Shop has not loaded any sell data"), which would drop every sell row we
    // build. The empty allow-list at +712/+720 already means "everything allowed", so only this
    // one-byte "sell data loaded" flag has to be set once the shelf is in place.
    if (n > 0) {
        __try { *reinterpret_cast<uint8_t*>(comp + kCompSellFlagOff) = 1; }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        g_compFedKey[comp] = shopKey;
        DiagnoseShelf(comp, n);
    }
    // Deliberately DO NOT call ClReceiveShopInventory here. Offline it walks IEntityComponent-
    // ShoppingProvider / token callbacks that are not fully built, threw 23 times in the 13:33
    // run and left a bad token callback that crashed OnGrantedToken when the panel opened. The
    // 6-byte drop-gate NOP stays: if the engine ever delivers a real inventory packet, it can go
    // through the panel's own receive chain. Our 352B rows are bridged by Hook_RmSetMode instead.
    Log("[shop] feed: %zu items on the shop component (%s shelf)%s", n, which,
        n ? "" : " - nothing was accepted, the panel stays empty");
    return n;
}

// ---- retry list: shops that registered before the shelf could be applied -----------------------
// Registration happens once per shop as the location streams in, so anything that keeps the shelf
// out at that instant (a still-closed gate, a missing component) would leave the panel empty for the
// rest of the session -- and re-entering the shop does not register it again. Every shop key seen at
// registration is remembered here and re-resolved from the registry by the game tick: a key whose
// component now holds items is dropped, one that still holds none is fed again, with a floor on how
// often and how many times, so nothing spins.
constexpr size_t kMaxFeedTargets = 64;
constexpr DWORD  kFeedRetryMs    = 3000;
constexpr int    kMaxFeedTries   = 8;
struct FeedTarget { uint64_t key; DWORD lastTry; int tries; };
FeedTarget g_feedTargets[kMaxFeedTargets];
size_t     g_feedTargetCount = 0;

void RememberShop(uint64_t key) {
    if (!key) return;
    for (size_t i = 0; i < g_feedTargetCount; ++i)
        if (g_feedTargets[i].key == key) return;
    if (g_feedTargetCount >= kMaxFeedTargets) return;   // a retry aid, not a registry
    g_feedTargets[g_feedTargetCount++] = FeedTarget{ key, 0, 0 };
}

void DropFeedTarget(size_t i) { g_feedTargets[i] = g_feedTargets[--g_feedTargetCount]; }

// Game-thread tick, same shape as ShopLocalDrainPending: drive the retry list above.
void FeedTickImpl() {
    if (!g_feedEnabled || !g_base || !g_feedTargetCount) return;
    const DWORD now = GetTickCount();
    for (size_t i = 0; i < g_feedTargetCount; ) {
        FeedTarget& t = g_feedTargets[i];
        if (t.tries >= kMaxFeedTries) {
            Log("[shop] feed: gave up on shop key 0x%llX after %d tries (still empty)",
                static_cast<unsigned long long>(t.key), t.tries);
            DropFeedTarget(i);
            continue;
        }
        if (t.lastTry && now - t.lastTry < kFeedRetryMs) { ++i; continue; }
        t.lastTry = now;
        ++t.tries;
        bool keep = true;
        __try {
            const uintptr_t entity = static_cast<uintptr_t>(EntityHandleById(t.key)) & kPtrMask;
            const uintptr_t comp = entity ? EntityComponent(entity, "EntityComponentShop") : 0;
            if (!entity || !comp) {
                keep = entity != 0;          // streamed out: forget it; not component-ready: retry
            } else if (ShopInventoryCount(comp) > 0) {
                keep = false;                // it holds the shelf now
            } else if (FeedShop(comp, entity, t.key) > 0) {
                keep = false;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] shop feed: retry for key 0x%llX faulted (dropped)",
                static_cast<unsigned long long>(t.key));
            keep = false;
        }
        if (keep) ++i; else DropFeedTarget(i);
    }
}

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
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_SHOP_SHELF", buf, sizeof(buf)) > 0)
        g_shelfEnabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_SHOP_FEED", buf, sizeof(buf)) > 0)
        g_feedEnabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_SHOP_AUTH", buf, sizeof(buf)) > 0)
        g_authEnabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_SHOP_PANEL", buf, sizeof(buf)) > 0)
        g_panelEnabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
}

// Read data/shop_inventory.json once into a process-lifetime buffer. Its c_str() is what we hand
// to the engine as the RPC's "success" payload.
bool LoadShelfJson() {
    char path[MAX_PATH];
    if (!ModLogSibling(path, sizeof(path), "shop_inventory.json")) {
        Log("[!] shop shelf: no data folder (SC_OFFLINE_MOD_LOG unset) - shelf disabled");
        return false;
    }
    FILE* f = _fsopen(path, "rb", _SH_DENYNO);
    if (!f) { Log("[!] shop shelf: cannot open %s - shelf disabled", path); return false; }
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 2 || n > 4 * 1024 * 1024) {
        Log("[!] shop shelf: %s is %ld bytes - shelf disabled", path, n);
        fclose(f);
        return false;
    }
    g_shelfJson.resize(static_cast<size_t>(n));
    const size_t got = fread(&g_shelfJson[0], 1, static_cast<size_t>(n), f);
    fclose(f);
    g_shelfJson.resize(got);
    if (got < 2 || g_shelfJson.front() != '{') {
        Log("[!] shop shelf: %s is not a JSON object - shelf disabled", path);
        g_shelfJson.clear();
        return false;
    }
    Log("[+] shop shelf: loaded %zu bytes of offline inventory from %s", got, path);
    // Two payload shapes for the two readers: the global CShopInventory takes the file as-is, the
    // per-shop panel chain wants it under "Collection".
    g_shelfWrappedNested = "{\"Collection\":";
    g_shelfWrappedNested += g_shelfJson;
    g_shelfWrappedNested += '}';
    g_shelfWrappedFlat = "{\"Collection\":";
    g_shelfWrappedFlat += FlattenShelfIds(g_shelfJson);
    g_shelfWrappedFlat += '}';
    return true;
}

// The 10-byte patch at kRpcCbPatchRva is `E8 <rel32> <5x NOP>`. The E8's return address is
// kRpcCbPatchRva+5 (the first NOP), so returning from this hook falls through the NOPs into the
// success branch at kRpcCbResumeRva -- with rbx still = a2 (callee-saved) and the RPC result intact.
// Called with the original registers: rcx = lambda's +8, rdx = the RPC result object (a2).
void __fastcall Hook_ShopInventoryRpc(uintptr_t, uintptr_t a2) {
    if (!g_shelfEnabled || g_shelfJson.empty() || !a2) return;   // no valid shelf: leave it to the engine
    __try {
        const uint32_t err = *reinterpret_cast<const uint32_t*>(a2 + kRpcErrOff);
        if (err == 0) return;   // the RPC really succeeded online - do not touch it
        *reinterpret_cast<uint32_t*>(a2 + kRpcErrOff) = 0;
        *reinterpret_cast<const char**>(a2 + kRpcDataOff) = g_shelfJson.c_str();
        Log("[shop] offline global-shop RPC failed (err %u): fed %zu-byte local shelf to the engine",
            err, g_shelfJson.size());
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop shelf: faulted injecting the offline shelf (ignored)");
    }
}

// Patch the two instructions that choose RPC success vs failure. Verified original bytes:
//   44 39 62 30                 cmp [rdx+30h], r12d
//   0F 85 ED 01 00 00           jnz loc_14505150F  (failure branch)
void InstallOfflineShelf() {
    if (!g_shelfEnabled) { Log("[shop] shelf disabled (SCO_SHOP_SHELF=0)"); return; }
    if (!g_base) return;
    // Load first: the per-shop feed needs the JSON even if this global-RPC patch has to be skipped.
    const bool haveGlobal = LoadShelfJson();
    LoadTerminalShelves();   // per-terminal UEX shelves; global shelf remains the fallback
    if (!haveGlobal && g_terminalShelves.empty()) return;
    static const uint8_t kExpect[kRpcCbPatchLen] = {
        0x44, 0x39, 0x62, 0x30, 0x0F, 0x85, 0xED, 0x01, 0x00, 0x00 };
    uint8_t* const site = reinterpret_cast<uint8_t*>(g_base + kRpcCbPatchRva);
    if (memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        Log("[!] shop shelf: bytes at RVA 0x%llX are not the expected cmp/jnz - global shelf patch "
            "skipped (the per-shop feed still runs)",
            static_cast<unsigned long long>(kRpcCbPatchRva));
        return;
    }

    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) { Log("[!] shop shelf: no relay cave within rel32 - not patched"); return; }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0, 0, 0, 0 };
    const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_ShopInventoryRpc);
    memcpy(jmp + 6, &fn, sizeof(fn));

    uint8_t patch[kRpcCbPatchLen] = { 0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90 };
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                             (reinterpret_cast<uintptr_t>(site) + 5));
    memcpy(patch + 1, &rel, sizeof(rel));
    DWORD err = 0;
    if (!WriteCode(relay, jmp, sizeof(jmp), err) || !WriteCode(site, patch, sizeof(patch), err)) {
        Log("[!] shop shelf: patch write failed (err %lu)", err);
        return;
    }
    Log("[+] shop shelf: offline inventory hook installed at RVA 0x%llX (relay 0x%p)",
        static_cast<unsigned long long>(kRpcCbPatchRva), static_cast<void*>(relay));
}

// Replace a short conditional jump with NOPs so the offline gate stops skipping the block it guards.
// The original bytes are checked first: a build whose layout moved is left alone instead of getting
// a stray patch, and no other byte of the network-state block is touched.
bool OpenGate(uintptr_t rva, const uint8_t* expect, size_t n, const char* what) {
    if (!g_base) return false;
    uint8_t* const at = reinterpret_cast<uint8_t*>(g_base + rva);
    if (memcmp(at, expect, n) != 0) {
        Log("[!] shop gate: %s at RVA 0x%llX is not the expected bytes - not patched", what,
            static_cast<unsigned long long>(rva));
        return false;
    }
    uint8_t nops[8] = {};
    for (size_t i = 0; i < n; ++i) nops[i] = 0x90;
    DWORD err = 0;
    if (!WriteCode(at, nops, n, err)) {
        Log("[!] shop gate: %s write failed (err %lu)", what, err);
        return false;
    }
    Log("[+] shop gate: %s opened (RVA 0x%llX, %zu bytes NOPed)", what,
        static_cast<unsigned long long>(rva), n);
    return true;
}

// See the kCheckAuthorityRva note: offline there is no server to defer to, so every shop mutation
// belongs on the authoritative branch. Two functions have to agree before an inventory update lands:
// CheckAuthority (called first inside UpdateInventoryFromServiceData) and
// IsShopAvailableForInventoryUpdates (the special-event gate around it, which answers 0 whenever no
// event data is loaded -- as in a 2026-12-12 run, where it also kept the call from being made).
bool ForceTrue(uintptr_t rva, const char* what) {
    if (!g_base) return false;
    uint8_t* const at = reinterpret_cast<uint8_t*>(g_base + rva);
    if (memcmp(at, kFnPrologue, sizeof(kFnPrologue)) != 0) {
        Log("[!] shop authority: %s at RVA 0x%llX does not start as expected - not patched", what,
            static_cast<unsigned long long>(rva));
        return false;
    }
    DWORD err = 0;
    if (!WriteCode(at, kAlwaysTrue, sizeof(kAlwaysTrue), err)) {
        Log("[!] shop authority: %s write failed (err %lu)", what, err);
        return false;
    }
    Log("[+] shop authority: %s answers true (RVA 0x%llX)", what,
        static_cast<unsigned long long>(rva));
    return true;
}

void InstallShopAuthority() {
    if (!g_authEnabled) { Log("[shop] authority patches disabled (SCO_SHOP_AUTH=0)"); return; }
    ForceTrue(kCheckAuthorityRva, "CheckAuthority");
    ForceTrue(kShopAvailRva, "IsShopAvailableForInventoryUpdates");
    // NOP the 6-byte `jnz` that would discard the whole ClReceiveShopInventory packet. Reuse
    // OpenGate so this site gets the same 0x90 fill and byte check as every other gate. A
    // zero-filled buffer is NOT a NOP: `00 00` decodes as `add [rax], al`, and rax right here holds
    // the authority call's return value, so the old hand-rolled version wrote through it and crashed
    // the game at 0x50DDE71 (2026-12-13).
    OpenGate(kClReceiveGateRva, kClReceiveGate, sizeof(kClReceiveGate), "ClReceiveShopInventory");
}

// RegisterShop now passes its gate, so it reaches its inventory request. That request leaves over
// gRPC, which cannot answer offline; the function only formats {"ShopSuperGuid":"%s"} and sends it,
// so taking the whole function leaves RegisterShop's own bookkeeping untouched. The shop still
// registers -- that is what fills the UI's location list -- and nothing goes out on the wire.
void __fastcall Hook_ShopInventoryRequest(uintptr_t manager, uint64_t shopKey, const char* shopName) {
    char name[96] = {};
    __try { if (shopName) strncpy_s(name, sizeof(name), shopName, _TRUNCATE); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    Log("[shop] inventory request for '%s' (key 0x%llX) taken offline; shop stays registered",
        name, static_cast<unsigned long long>(shopKey));
    // The key is the shop entity's own id; resolve its component and hand it the shelf. The registry
    // spells this component "EntityComponentShop" (that is what CShopManager::Initialize looks up);
    // "CEntityComponentShop" is the C++ class name and resolves to nothing.
    if (!g_feedEnabled || (g_shelfWrappedFlat.empty() && g_terminalShelves.empty())) return;
    RememberShop(shopKey);   // the tick retries it; registration itself never happens twice
    __try {
        const uint64_t handle = EntityHandleById(shopKey);
        const uintptr_t entity = static_cast<uintptr_t>(handle) & kPtrMask;
        if (!entity) {
            Log("[shop] shop key 0x%llX is not an entity id - no shelf for it",
                static_cast<unsigned long long>(shopKey));
            return;
        }
        const uintptr_t comp = EntityComponent(entity, "EntityComponentShop");
        if (!comp) {
            Log("[!] shop feed: entity 0x%llX has no EntityComponentShop - panel left empty",
                static_cast<unsigned long long>(entity));
            return;
        }
        const char* const ename = ShopEntityName(entity);
        // FeedShop -> ShelfForEntity records the resolved terminal in g_keyToTerminal, so the
        // retry tick reuses the same shelf without re-deriving the entity name.
        const size_t n = FeedShop(comp, entity, shopKey);
        Log("[shop] feed: entity 0x%llX name='%s' -> %s", static_cast<unsigned long long>(entity),
            ename ? ename : "(null)",
            g_keyToTerminal.count(shopKey) ? g_keyToTerminal[shopKey].c_str() : "GLOBAL fallback");
        Log("[+] shop feed: shop entity 0x%llX (component 0x%llX) now holds %zu items",
            static_cast<unsigned long long>(entity), static_cast<unsigned long long>(comp), n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop feed: faulted while taking the shelf to the shop (ignored)");
    }
}

void InstallShopGates() {
    static const uint8_t kReg[6]  = { 0x0F, 0x85, 0x0E, 0x03, 0x00, 0x00 };
    static const uint8_t kBuy[2]  = { 0x74, 0x42 };
    static const uint8_t kSell[2] = { 0x74, 0x45 };
    static const uint8_t kLoc[2]  = { 0x74, 0x0C };
    OpenGate(kGateRva_Register, kReg,  sizeof(kReg),  "register-shop");
    OpenGate(kGateRva_UiBuy,    kBuy,  sizeof(kBuy),  "ui-buyingItems");
    OpenGate(kGateRva_UiSell,   kSell, sizeof(kSell), "ui-sellingItems");
    OpenGate(kGateRva_UiLoc,    kLoc,  sizeof(kLoc),  "ui-locations");
}

// Take the inventory-request sender whole (14-byte absolute jmp at its entry). It returns void and
// RegisterShop ignores its result, so a bare ret lands back in RegisterShop cleanly.
void InstallShopInventoryRequest() {
    if (!g_base) return;
    uint8_t* const at = reinterpret_cast<uint8_t*>(g_base + kShopReqRva);
    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) { Log("[!] shop: no relay cave for the inventory-request hook - leaving the gate closed"); return; }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0, 0, 0, 0 };
    const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_ShopInventoryRequest);
    memcpy(jmp + 6, &fn, sizeof(fn));
    DWORD err = 0;
    if (!WriteCode(relay, jmp, sizeof(jmp), err) || !WriteCode(at, jmp, sizeof(jmp), err)) {
        Log("[!] shop: inventory-request hook write failed (err %lu)", err);
        return;
    }
    Log("[+] shop: inventory request taken offline (RVA 0x%llX -> relay 0x%p)",
        static_cast<unsigned long long>(kShopReqRva), static_cast<void*>(relay));
}

// Build a valid 136-byte SLocation and make it the provider's selected location. Offline nobody
// fills provider+0x1568, so both LoadBuyingInfo and LoadSellingInfo bail at SLocation::IsValid().
// SLocation+16 is the 24-byte SInventoryId {owner(+0) qword, type(+8) dword, locationId(+16) qword};
// sub_1406C26F0 accepts owner==0 && type==10 (and owner!=0 && type!=12). +96 is the dword state the
// panel reads (2 = ready, never the state=0 async path). +104 is a 24-byte CryString + flag byte that
// sub_145045220 deep-copies; point it at the engine's shared empty string so no null is dereferenced.
void EnsureSelectedLocation(uintptr_t provider) {
    uint8_t loc[136] = {};
    *reinterpret_cast<uint64_t*>(loc + 16) = 0;                        // SInventoryId.owner
    *reinterpret_cast<uint32_t*>(loc + 24) = 10;                       // SInventoryId.type  (owner==0 -> 10)
    *reinterpret_cast<uint64_t*>(loc + 32) = 0;                        // SInventoryId.locationId
    *reinterpret_cast<uint32_t*>(loc + 96) = 2;                        // state
    *reinterpret_cast<uint64_t*>(loc + 104) = g_base + kEmptyCryStringRva; // name: shared empty CryString
    loc[128] = 0;                                                      // CryString "inline" flag
    reinterpret_cast<SelectLocFn>(g_base + 0x5045220)(
        provider + kProvSelectedLoc, reinterpret_cast<uintptr_t>(loc));
}

// Two silent doors stand between a built row and the panel, and neither logs when it refuses:
//   * sub_14516C670 (IsItemTypeSellAllowed) needs byte[comp+832] != 0, or it short-circuits with
//     "Shop has not loaded any sell data" and every row is dropped;
//   * sub_1450CED50 (CanBeSoldInShop) needs class==0 || (byte[comp+0xF0] & 1) || class==provider+5968.
//     A 0 return drops the row with no message at all. Nothing else in this file ever set +0xF0.
// Both are flags meaning "this shop may sell", so setting them is the offline truth, not a bypass of
// a real check.
uintptr_t PrepSellDoors(uintptr_t provider) {
    const uintptr_t comp = g_shopComp ? g_shopComp(provider) : 0;
    if (!comp) {
        Log("[!] shop sell: no Shop component for provider 0x%llx - the sell list will be empty",
            static_cast<unsigned long long>(provider));
        return 0;
    }
    __try {
        const uint8_t loaded = *reinterpret_cast<const uint8_t*>(comp + kCompSellFlagOff);
        const uint8_t allow  = *reinterpret_cast<const uint8_t*>(comp + kCompSellAllow);
        *reinterpret_cast<uint8_t*>(comp + kCompSellFlagOff) = 1;
        *reinterpret_cast<uint8_t*>(comp + kCompSellAllow) |= 1;
        Log("[shop] sell doors: comp+0x340 %u->1, comp+0xF0 0x%02X->0x%02X (shop 0x%llx)",
            loaded, allow, static_cast<unsigned>(allow | 1),
            static_cast<unsigned long long>(comp));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop sell: door flags faulted");
    }
    return comp;
}

// Feed the local ghost container's live 80B snapshot table into RcvLoadSellingItems (0x51E3320).
// Each 184-byte row is zero-initialised by the engine's own SItemRow ctor (0x50355F0) and then only
// gets the fields the row builder reads: +8 entity id, +16 class pointer (GUID -> class registry
// vtbl[0x18]), +24 qword 0 (CanBeSoldInShop short-circuit), +32 quantity, +72/+73 flags. The engine
// builds the 352-byte UI rows and fills both the sell vector (+0x14E8) and the location vector.
size_t BuildSellRowsFromSnapshot(uintptr_t provider) {
    const uint64_t host = GhostPersistActiveContainerId();
    if (!host) { Log("[!] shop sell: no ghost container to read"); return 0; }
    std::vector<uint8_t> table;
    if (!GhostPersistReadContainer(host, table) || table.size() < kSnapEntrySize) {
        Log("[!] shop sell: snapshot table empty or unreadable (host 0x%llx)",
            static_cast<unsigned long long>(host));
        return 0;
    }
    const size_t n = table.size() / kSnapEntrySize;
    const uintptr_t reg = EntityClassRegistry();
    if (!reg) { Log("[!] shop sell: no class registry"); return 0; }

    // The engine's own sequence is LoadSellingInfo -> clear +0x14E8 -> build rows. We skip that
    // function entirely (it dies at the null ShardGraphQueryApi), so the clearing has to happen
    // here; RcvLoadSellingItems only APPENDS, and without this every tab switch doubles the list.
    const auto wrap = reinterpret_cast<WrapFn>(g_base + 0x40E4E0);
    __try {
        reinterpret_cast<ClearVecFn>(g_base + 0x5268C40)(
            reinterpret_cast<uintptr_t*>(wrap(reinterpret_cast<uintptr_t*>(provider + kProvSellWrap))));
        if (g_clearVec136 && *reinterpret_cast<const uint8_t*>(provider + kProvModeByte) != 5)
            g_clearVec136(
                reinterpret_cast<uintptr_t*>(wrap(reinterpret_cast<uintptr_t*>(provider + kProvSubLocWrap))));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop sell: clearing the sell vectors faulted");
    }

    std::vector<uint8_t> rows(n * kSellRowSize);
    const auto initRow = reinterpret_cast<InitRowFn>(g_base + kInitSellRowRva);
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* const e = table.data() + i * kSnapEntrySize;
        uintptr_t cls = 0;
        __try {
            cls = VCall<uintptr_t>(reg, kClassFromGuidSlot,
                                   reinterpret_cast<const uint64_t*>(e + kSnapClassOff));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            cls = 0;
        }
        if (!cls) continue;
        uint8_t* const row = rows.data() + kept * kSellRowSize;
        initRow(reinterpret_cast<uintptr_t>(row));
        *reinterpret_cast<uint64_t*>(row + 8)  = *reinterpret_cast<const uint64_t*>(e + kSnapEntityOff);
        *reinterpret_cast<uint64_t*>(row + 16) = cls;
        *reinterpret_cast<uint64_t*>(row + 24) = 0;
        *reinterpret_cast<uint32_t*>(row + 32) =
            static_cast<uint32_t>(*reinterpret_cast<const uint64_t*>(e + kSnapQtyOff));
        row[72] = 0;   // ePIGF_UnSellable
        row[73] = 0;   // no child rows
        ++kept;
    }
    if (!kept) { Log("[!] shop sell: no rows built (class lookup failed for all %zu)", n); return 0; }

    // Probe the two shop-dependent gates before handing the rows over. RcvLoadSellingItems drops a row
    // with no message at all when any of these refuse:
    //   * row+104 (item-type id) is not 193/136/17 -- the ctor writes 193, so this one never bites
    //   * the class has no InventoryContainerComponent
    //   * the class lookup at qword_149E68B80->vtbl[664] returns 0
    //   * sub_1450CED50 (CanBeSoldInShop) returns 0   <- shop specific, this is the one that differs
    //     between terminals, and the only one we can influence (comp+0xF0 bit 0)
    {
        const uintptr_t comp = g_shopComp ? g_shopComp(provider) : 0;
        const auto gateA = reinterpret_cast<SellGateAFn>(g_base + 0x516C670);
        const auto gateB = reinterpret_cast<SellGateBFn>(g_base + 0x50CED50);
        const size_t probe = kept < 3 ? kept : 3;
        for (size_t i = 0; i < probe; ++i) {
            const uint8_t* const row = rows.data() + i * kSellRowSize;
            const uintptr_t cls = *reinterpret_cast<const uintptr_t*>(row + 16);
            int a = -1, b = -1;
            __try {
                if (comp) a = gateA(comp, cls);
                b = gateB(provider, cls, *reinterpret_cast<const uintptr_t*>(row + 24));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            Log("[shop] sell row %zu: cls=0x%llx typeId=%u unsellable=%u gateA(comp+0x340)=%d "
                "gateB(CanBeSoldInShop)=%d", i, static_cast<unsigned long long>(cls),
                *reinterpret_cast<const uint32_t*>(row + 104), static_cast<unsigned>(row[72]), a, b);
        }
    }

    // name24: 24-byte CryString (data ptr + len + cap) followed by the inline flag byte at +24.
    uint8_t name24[32] = {};
    *reinterpret_cast<uint64_t*>(name24) = g_base + kEmptyCryStringRva;
    uintptr_t vec[3] = {
        reinterpret_cast<uintptr_t>(rows.data()),
        reinterpret_cast<uintptr_t>(rows.data()) + kept * kSellRowSize,
        reinterpret_cast<uintptr_t>(rows.data()) + rows.size(),
    };
    reinterpret_cast<RcvSellFn>(g_base + kRcvSellingRva)(provider, name24, vec, 1);
    // The row builder filters silently (two doors, an item-type whitelist and the unsellable flag),
    // so report what actually landed in the UI vector -- that count, not `kept`, is what the panel
    // will show.
    size_t landed = 0;
    __try {
        const uintptr_t w = wrap(reinterpret_cast<uintptr_t*>(provider + kProvSellWrap));
        const uintptr_t b = *reinterpret_cast<const uintptr_t*>(w);
        const uintptr_t e = *reinterpret_cast<const uintptr_t*>(w + 8);
        if (b && e > b) landed = (e - b) / kUiItemSize;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        landed = 0;
    }
    Log("[+] shop sell: %zu rows handed to RcvLoadSellingItems, %zu landed in +0x14E8 (host 0x%llx)",
        kept, landed, static_cast<unsigned long long>(host));
    if (!landed)
        Log("[!] shop sell: nothing landed - check the doors above (comp+0x340 / comp+0xF0), the "
            "item-type id at row+104 (must be 193/136/17) and ePIGF_UnSellable at row+72");
    return kept;
}

// ---- one-shot panel state dump ----------------------------------------------------------------
// Everything that has to be known before ClLoadItemList can be driven from our side, printed in one
// line per panel open so a single in-game session answers all the open questions:
//   * does [+0x1588] equal [+0x220]?  (ClOnTransactionModeChanged's gate)
//   * is ClGetSelectedLocationData able to resolve a location? (its +0x920/+0x7c0 indices and the
//     +0x878 / +0x718 216-byte vectors -- NOT the +0x1640 SLocation we used to build)
//   * how many rows are in each of the four vectors the panel path touches
size_t VecCount(uintptr_t beginPtr, uintptr_t endPtr, size_t stride) {
    if (!beginPtr || endPtr <= beginPtr || !stride) return 0;
    return (endPtr - beginPtr) / stride;
}

void DumpProviderState(const char* where, uintptr_t provider) {
    if (!provider || !g_base) return;
    __try {
        const auto i32 = [&](size_t off) { return *reinterpret_cast<const int*>(provider + off); };
        const auto u64 = [&](size_t off) { return *reinterpret_cast<const uint64_t*>(provider + off); };

        // sub_14040E4E0 returns a1+8, so the vector's begin/end/cap sit at X+8 of the wrapper.
        const uintptr_t uiBuyWrap =
            reinterpret_cast<WrapFn>(g_base + 0x40E4E0)(reinterpret_cast<uintptr_t*>(provider + kProvUiBuyWrap));
        const uintptr_t sellWrap =
            reinterpret_cast<WrapFn>(g_base + 0x40E4E0)(reinterpret_cast<uintptr_t*>(provider + kProvSellWrap));
        const size_t nBuy  = VecCount(*reinterpret_cast<const uintptr_t*>(uiBuyWrap),
                                      *reinterpret_cast<const uintptr_t*>(uiBuyWrap + 8), kUiItemSize);
        const size_t nSell = VecCount(*reinterpret_cast<const uintptr_t*>(sellWrap),
                                      *reinterpret_cast<const uintptr_t*>(sellWrap + 8), kUiItemSize);
        const size_t nUi   = VecCount(u64(0x2D0), u64(0x2D8), 2480);
        const size_t nModal = VecCount(u64(0x348), u64(0x350), 2480);
        const size_t nSubLoc = VecCount(u64(0x878), u64(0x880), 216);
        const size_t nLoc    = VecCount(u64(0x718), u64(0x720), 216);
        // The 136-byte location rows LoadBuyingInfo fills. These ARE populated offline; it is the
        // 216-byte UI projection at +0x718 that nobody ever builds.
        const size_t nLocRaw    = VecCount(u64(0x1548), u64(0x1550), 136);
        const size_t nSubLocRaw = VecCount(u64(0x1568), u64(0x1570), 136);

        const uint8_t connected = *reinterpret_cast<const uint8_t*>(g_base + kGateRva_Connected);

        // Resolve the location exactly the way ClLoadItemList does, and report whether it is usable.
        uintptr_t loc = 0;
        __try { loc = reinterpret_cast<GetSelectedLocFn>(g_base + kGetSelectedLocRva)(provider); }
        __except (EXCEPTION_EXECUTE_HANDLER) { loc = 0; }

        Log("[panel] %s: prov=0x%llx vtbl=0x%llx +8=0x%llx connected=%u",
            where, static_cast<unsigned long long>(provider), static_cast<unsigned long long>(u64(0)),
            static_cast<unsigned long long>(u64(0x8)), static_cast<unsigned>(connected));
        Log("[panel] %s: +220=%lld +1588=%d +1740=%d +1728=%d +3F8=%lld +1048=%d +D78=0x%llx",
            where, static_cast<long long>(u64(0x220)), i32(0x1588), i32(0x1740), i32(kProvStateOff),
            static_cast<long long>(u64(0x3F8)), i32(0x1048),
            static_cast<unsigned long long>(u64(0xD78)));
        Log("[panel] %s: rows buy(+14C8)=%zu sell(+14E8)=%zu ui(+2D0)=%zu modal(+348)=%zu",
            where, nBuy, nSell, nUi, nModal);
        Log("[panel] %s: locRows 136B loc(+1548)=%zu subLoc(+1568)=%zu  216B loc(+718)=%zu "
            "subLoc(+878)=%zu", where, nLocRaw, nSubLocRaw, nLoc, nSubLoc);
        Log("[panel] %s: idx subLoc(+920)=%d loc(+7C0)=%d  vec subLoc(+878)=%zu loc(+718)=%zu  "
            "ClGetSelectedLocationData=0x%llx",
            where, i32(0x920), i32(0x7C0), nSubLoc, nLoc,
            static_cast<unsigned long long>(loc));
        if (loc) {
            const uint64_t* inv = reinterpret_cast<const uint64_t*>(loc + 0xA0);
            Log("[panel] %s: loc+0xA0 inventoryId owner=0x%llx type=%u id=0x%llx", where,
                static_cast<unsigned long long>(inv[0]), *reinterpret_cast<const uint32_t*>(loc + 0xA8),
                static_cast<unsigned long long>(inv[2]));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] panel: state dump faulted for 0x%llx", static_cast<unsigned long long>(provider));
    }
}

// Full replacement for RmAuthoritySetTransactionMode. The original only writes the mode, calls
// one of the two loaders and sets state 2/3. Offline both loaders need a valid selected location
// (which nobody builds), and LoadSellingInfo additionally needs a live ShardGraphQueryApi (null
// offline). We build the location ourselves; buy goes through the real LoadBuyingInfo + a deep copy
// of its 352B rows into the UI vector, sell goes straight through RcvLoadSellingItems from the local
// snapshot. No authority packet, no AsyncQueryInventoryData round trip.
void __fastcall Hook_RmSetMode(uintptr_t provider, uint64_t, int mode) {
    __try {
        // No state gate here. The old code bailed when +0x1740 == 0, but a live dump of the panel
        // crash showed +0x1740 == 1 at the moment the original would have run, so the gate only
        // ever fired on the paths we actually need (first open of a session) and silently left the
        // panel empty. The original function has no such check either.
        if (!provider || !g_base) return;
        g_uiProvider = provider;   // the UI provider is the one object that carries the player id
        if (const uintptr_t sc = ShopCompOf(provider, true)) g_uiByShopComp[sc] = provider;

        const auto wrap = reinterpret_cast<WrapFn>(g_base + 0x40E4E0);
        *reinterpret_cast<int*>(wrap(reinterpret_cast<uintptr_t*>(provider + kProvModeWrap))) = mode;

        // A valid selected location is the precondition for both loaders. Build it unconditionally
        // instead of hoping the receive chain left one in the +0x1568 vector (offline it does not).
        EnsureSelectedLocation(provider);

        if (mode == 0) {
            // LoadBuyingInfo writes the UI buy vector (+0x14C8) itself: clear -> location gate ->
            // walk shopComp+0x2A8 (880 B) -> append -> sort. It never touches +0x2A0. The previous
            // bridge cleared +0x14C8 and then copied from +0x2A0, which is always empty here, so it
            // erased every row the engine had just built. Call the loader and count, nothing else.
            reinterpret_cast<LoadListFn>(g_base + 0x516FEC0)(provider);   // LoadBuyingInfo
            *reinterpret_cast<int*>(provider + kProvState) = 2;
            *reinterpret_cast<int*>(provider + kProvStateOff) = kTxWaitingSelect;

            size_t rows = 0;
            __try {
                const uintptr_t w = wrap(reinterpret_cast<uintptr_t*>(provider + kProvUiBuyWrap));
                const uintptr_t b = *reinterpret_cast<const uintptr_t*>(w);
                const uintptr_t e = *reinterpret_cast<const uintptr_t*>(w + 8);
                if (b && e > b) rows = (e - b) / kUiItemSize;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                rows = 0;
            }
            Log("[+] shop panel: buy mode, LoadBuyingInfo left %zu rows in +0x14C8", rows);
            if (!rows)
                Log("[!] shop panel: buy list is empty - the 880-byte shelf at shopComp+0x2A8 is "
                    "empty or the selected location failed its gate");
        } else if (mode == 1) {
            // Do NOT call LoadSellingInfo: offline it always bails at the null ShardGraphQueryApi.
            // The two silent sell doors have to be opened before any row is handed over, otherwise
            // CanBeSoldInShop drops every row without logging anything.
            PrepSellDoors(provider);
            BuildSellRowsFromSnapshot(provider);
            *reinterpret_cast<int*>(provider + kProvState) = 3;
            *reinterpret_cast<int*>(provider + kProvStateOff) = kTxWaitingSelect;
        } else {
            Log("[shop panel: transaction mode %d is not handled locally (buy=0, sell=1)", mode);
        }

        // Build the 2480-byte UI vector at +0x2D0. Its ONLY producer is ClLoadItemList, which the
        // engine reaches through the UI's "transaction mode changed" delegate
        // (ClOnTransactionModeChanged at 0x50BC830). Replacing RmAuthoritySetTransactionMode cut
        // that delegate call out of the chain, so +0x2D0 stayed 0/0/0 and the panel rendered
        // nothing even though +0x14C8 held 117 real rows.
        //
        // Safe to call with an unresolved location: the fill path at 0x50DACA0 does NOT test
        // SInventoryId::IsValid. It just copies [+0xA0..+0xB7] out of whatever
        // ClGetSelectedLocationData returned -- the static default object when nothing is
        // selected -- and then appends a 2480-byte row to provider+0x2D0.
        if (g_loadItemList && (mode == 0 || mode == 1)) {
            __try {
                g_loadItemList(provider, mode);
                Log("[+] shop panel: ClLoadItemList(%d) returned", mode);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Log("[!] shop panel: ClLoadItemList(%d) faulted - +0x2D0 left as it was", mode);
            }
        }
        // One dump per panel mode change. This is what a live session reads back to close the two
        // remaining unknowns (the +0x220/+0x1588 pair and whether a location resolves) WITHOUT
        // needing ClLoadItemList to be wired up yet.
        DumpProviderState(mode == 0 ? "buy" : (mode == 1 ? "sell" : "other"), provider);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop panel: transaction-mode takeover faulted (ignored)");
    }
}

void InstallPanelTakeover() {
    if (!g_panelEnabled) { Log("[shop] panel takeover disabled (SCO_SHOP_PANEL=0)"); return; }
    if (!g_base) return;
    uint8_t* const at = reinterpret_cast<uint8_t*>(g_base + kSetModeRva);
    if (memcmp(at, kSetModePrologue, sizeof(kSetModePrologue)) != 0) {
        Log("[!] shop panel: RmAuthoritySetTransactionMode at RVA 0x%llX has unexpected bytes "
            "- takeover skipped", static_cast<unsigned long long>(kSetModeRva));
        return;
    }

    // The hook lives in this DLL, far outside rel32 of the game image. A bare E9 to the hook
    // "works" in the assembler and jumps into unmapped memory at runtime: the panel crash dumped
    // exactly that -- the target was 0x7FF6FDE53E90, which is neither the image nor our module.
    // So the site jumps to a cave allocated within rel32 of it, and the cave does an absolute
    // FF 25 [rip+0] + 8-byte target hop into the hook. Same shape as the other cross-module hooks
    // in this file.
    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) {
        Log("[!] shop panel: no relay cave within rel32 of RVA 0x%llX - takeover skipped",
            static_cast<unsigned long long>(kSetModeRva));
        return;
    }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_RmSetMode);
    memcpy(jmp + 6, &fn, sizeof(fn));

    uint8_t patch[5] = { 0xE9, 0, 0, 0, 0 };
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                             (reinterpret_cast<uintptr_t>(at) + 5));
    memcpy(patch + 1, &rel, sizeof(rel));
    DWORD err = 0;
    if (!WriteCode(relay, jmp, sizeof(jmp), err) || !WriteCode(at, patch, sizeof(patch), err)) {
        Log("[!] shop panel: takeover patch write failed (err %lu)", err);
        return;
    }
    Log("[+] shop panel: transaction mode taken over (RVA 0x%llX, relay 0x%p -> hook 0x%p)",
        static_cast<unsigned long long>(kSetModeRva), static_cast<void*>(relay),
        reinterpret_cast<void*>(&Hook_RmSetMode));
}

// One-shot: log what the gate bytes really are this session. A panel that renders only its frame
// reads them, so their values separate "no data" from "no data path".
bool g_gatesLogged = false;
void ShopLocalDiagnoseGatesImpl() {
    if (g_gatesLogged || !g_base) return;
    g_gatesLogged = true;
    __try {
        const uint8_t shopEnabled = *reinterpret_cast<const uint8_t*>(g_base + kGateRva_ShopEnabled);
        const uint8_t connected   = *reinterpret_cast<const uint8_t*>(g_base + kGateRva_Connected);
        const uint8_t notConn     = *reinterpret_cast<const uint8_t*>(g_base + kGateRva_NotConn);
        Log("[shop] gate bytes: shopEnabled=%u connected=%u notConnected=%u (offline usually 1/0/1)",
            shopEnabled, connected, notConn);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// The ghost container's live CInventoryContainerComponent, or 0. Two engine calls, both guarded:
// the registry resolves the EntityId to an entity handle, then the component is looked up by class
// name -- the same pair sub_143753870 performs for the player's own container.
//
// The registry slot 296 only answers for entities it already knows, so a host spawned a moment ago
// reports nothing there and used to be read as "the container is gone" (which is what dropped the
// first replay of a session). EntityHandleById (the entity system's own slot 0x128) answers for
// fresh spawns, so it is the fallback before giving up.
uintptr_t ContainerById(uint64_t ghostOrId) {
    if (!ghostOrId || !g_base) return 0;
    uintptr_t handle = 0;
    __try {
        const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
        if (reg) VCall<void>(reg, kResolveEntitySlot, &handle, ghostOrId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        handle = 0;
    }
    uintptr_t entity = handle & kPtrMask;
    if (!entity) entity = static_cast<uintptr_t>(EntityHandleById(ghostOrId) & kPtrMask);
    if (!entity) return 0;
    return EntityComponent(entity, "InventoryContainerComponent");
}

uintptr_t GhostContainer() { return ContainerById(GhostPersistActiveContainerId()); }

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
// The payload hard-codes the armory ghost's Location id (owner = ghost, type = Location, loc),
// which is what the thought component's +0x736 tree holds. Any other target -- a ship container,
// the player's backpack -- has a different SInventoryId shape, so it must not go through here:
// those basins fall back to the component's own StowItem.
bool StowViaEngine(uint64_t itemId, uint64_t containerId) {
    if (!g_base || !itemId) return false;
    const uint64_t ghost = GhostContainerId();
    const uint32_t loc   = GhostContainerLocation();
    if (!ghost || !loc || containerId != ghost) return false;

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
    int64_t     mirrorToken;   // > 0: this stow replays a persistence row (ghost_persist.h)
};
constexpr int   kMaxPendingStows    = 16;
constexpr DWORD kStowReadyTimeoutMs = 20000;   // conservative: the batch can retry and the game hitches
PendingStow g_pending[kMaxPendingStows];
int         g_pendingCount = 0;

bool QueueStow(uint64_t itemId, uint64_t containerId, const char* label, const char* className,
               int64_t mirrorToken = -1) {
    if (g_pendingCount >= kMaxPendingStows) return false;
    PendingStow& p = g_pending[g_pendingCount++];
    p.itemId      = itemId;
    p.containerId = containerId;
    p.label       = label;
    strncpy_s(p.className, sizeof(p.className), className ? className : "?", _TRUNCATE);
    p.queuedAt    = GetTickCount();
    p.mirrorToken = mirrorToken;
    return true;
}

}  // namespace

// The retry list lives in the anonymous namespace above; this is its entry point for the host tick.
void ShopLocalFeedTick() { FeedTickImpl(); }

// Game-thread tick: retry every queued stow whose item entity has become stowable. Entries whose
// container is gone, or that never became stowable inside the timeout, are dropped with a log.
void ShopLocalDrainPending() {
    ShopLocalDiagnoseGatesImpl();   // one-shot gate-byte read, independent of the stow queue
    if (!g_pendingCount) return;
    const DWORD now = GetTickCount();
    for (int i = 0; i < g_pendingCount; ) {
        PendingStow& p = g_pending[i];
        const DWORD age = now - p.queuedAt;
        const int64_t mirrorToken = p.mirrorToken;   // p is overwritten when the entry is removed

        const uintptr_t comp = ContainerById(p.containerId);
        if (!comp) {
            // Two different things look identical here and only one of them is a drop. A host that
            // streamed out is really gone: drop the entry and let the next host replay its row from
            // the mirror. A host that was spawned a moment ago is alive but not registered yet (slot
            // 296 lags a fresh spawn, and the container component lands after the entity): queueing
            // again next tick costs nothing, so it keeps its place exactly like an item that is not
            // stowable yet. Dropping that case is what lost the first replay of a session.
            if (EntityAlive(p.containerId) && age < kStowReadyTimeoutMs) { ++i; continue; }
            Log("[!] cargo_test: %s -> %s dropped: container 0x%llx is gone (entity 0x%llx)",
                p.className, p.label, static_cast<unsigned long long>(p.containerId),
                static_cast<unsigned long long>(p.itemId));
            GhostPersistOnRestoreResult(mirrorToken, false);
            p = g_pending[--g_pendingCount];
            continue;
        }

        if (!ItemStowable(p.itemId)) {
            if (age < kStowReadyTimeoutMs) { ++i; continue; }
            Log("[!] cargo_test: %s -> %s gave up after %u ms: entity 0x%llx never became stowable",
                p.className, p.label, static_cast<unsigned>(age),
                static_cast<unsigned long long>(p.itemId));
            GhostPersistOnRestoreResult(mirrorToken, false);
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
            ok = StowViaEngine(p.itemId, p.containerId);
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
        GhostPersistOnRestoreResult(mirrorToken, ok);
        p = g_pending[--g_pendingCount];
    }
}

// Unified spawn+stow entry (defined below, after the purchase hook). Every "create an item and put
// it into the ghost container" action goes through this: verification AND confirmed purchases share
// one path -- spawn out of sight, queue the stow, let the tick store once the entity is usable.
// mirrorToken > 0 marks a persistence replay (ghost_persist.h).
static bool SpawnAndQueueStow(uint64_t containerId, uintptr_t cls, const char* className,
                              const char* label, int64_t mirrorToken = -1, uint64_t* itemIdOut = nullptr);

namespace {

// The engine's "transaction finished" feedback. sub_143D61580(a1, &result) reads
// ui_shopping.fake_purchase_result first and only falls back to *result when that is 0, then sends
// Engine_TransactionSuccess_Flash for 1 and Engine_TransactionFailed_Flash otherwise. a1 is the shop
// UI provider -- the same object the rest of the shop flow passes (+8 shop handle, +392 shop
// component, +5928 state, +5936 player). The value is forced to 1 for the duration of the call and
// put back immediately, so a real purchase path is never left seeing a fake result.
// Kept for the day provider+0x1D0 is non-null (it is null offline, see the probe below), but the
// live completion path is ReportFlowComplete: the flash is only the visible half of "the shop
// service answered", and offline the service never answers at all.
[[maybe_unused]] void FlashSuccess(uintptr_t provider) {
    if (!g_hint || !g_flash || !provider) return;
    // sub_143D61580 begins with `mov rax,[rcx+0x1d0]; call qword ptr [rax+0x30]`, i.e. it goes
    // through a notifier interface stored at provider+0x1D0. Offline that member is null, so the
    // very first indirect call faults -- that is the "success flash faulted" line in the log, and
    // it means this function has never actually sent a flash. Probe the member instead of relying
    // on SEH, and say so once.
    __try {
        if (!*reinterpret_cast<const uintptr_t*>(provider + 0x1D0)) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                Log("[!] shop: provider+0x1D0 (flash notifier) is null - Engine_TransactionSuccess_"
                    "Flash is unavailable offline; completion goes through OnShopFlowResponse instead");
            }
            return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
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

// Spell the engine's 16-byte EntityClassGUID the way UEX does: the 128-bit big-endian number lo:hi
// with lo = guid[0..7] and hi = guid[8..15].
//   lo = 0x99123640952746F6 -> 99123640-9527-46f6
//   hi = 0x8FB2E7EAF2E60A42 -> 8fb2-e7ea-f2e60a42
//   => 99123640-9527-46f6-8fb2-e7eaf2e60a42
// Both earlier spellings (RFC-4122 mixed-endian first, then raw byte order) matched ZERO rows, which
// is why every long-press-F purchase logged "no UEX price" and debited nothing even though the item
// really did come from a UEX shelf. Verified against data/shop_shelves.txt: a real purchase of
// GUID A16867377E09B62BC3B7EA0F3EE04A07 spells c3b7ea0f-3ee0-4a07-a168-67377e09b62b, which is the
// row "BuyPrice":3.0 -- and the wallet log said "-3 aUEC", so the price really was 3.
void GuidString(const uint8_t* g, char out[37]) {
    const uint64_t lo = *reinterpret_cast<const uint64_t*>(g);
    const uint64_t hi = *reinterpret_cast<const uint64_t*>(g + 8);
    snprintf(out, 37, "%08x-%04x-%04x-%04x-%04x%08x",
        static_cast<uint32_t>(lo >> 32), static_cast<uint16_t>(lo >> 16),
        static_cast<uint16_t>(lo), static_cast<uint16_t>(hi >> 48),
        static_cast<uint16_t>(hi >> 32), static_cast<uint32_t>(hi));
}

// ---- authoritative provider capture at the RegisterEvents virtual ------------------------------
// sub_143F50560 (RVA 0x3F50560) is CEntityComponentShoppingProvider::RegisterEvents. Its ONLY
// meaningful caller is the virtual slot at VA 0x1487A1800 (RVA 0x87A1800, slot 221 of the
// component vtbl); there are zero direct `call` sites to it in the whole image. Its sole argument
// RCX is the provider itself -- IDA shows `lea rbx,[rcx+50h]` (EventBus) and a run of
// component-registry lookups for "EntityComponentShoppingProvider" -- so every instance of the
// class passes through here exactly once with the exact object OnShopFlowResponse needs.
//
// We replace that one vtable entry rather than detouring the function prologue: the prologue opens
// with `mov [rsp+10],rbx / mov [rsp+18],rsi`, writes into the CALLER's shadow space. An entry E9
// detour runs those stolen bytes 8 bytes lower (our call pushed a return address), corrupting our
// frame. A vtable swap keeps the engine's own call site and stack intact: our wrapper is an
// ordinary __fastcall function with a normal prologue, records RCX, then tail-calls the original
// via a plain C++ call (the original's shadow-space writes now land in OUR frame, which is valid).
// Because the vtbl slot is single and the call is virtual, this captures the current provider with
// no offset guessing, no per-terminal cache and no Terminal-change invalidation to get wrong.
constexpr uintptr_t kRegisterEventsRva    = 0x3F50560;
constexpr uintptr_t kRegisterEventsSlotRva = 0x87A1800;   // VA 0x1487A1800 - image base 0x140000000
using RegisterEventsFn = void(__fastcall*)(uintptr_t provider);
static RegisterEventsFn g_origRegisterEvents = nullptr;

static void __fastcall Hook_RegisterEvents(uintptr_t provider) {
    if (provider) {
        g_capturedProvider = provider;
        g_shopProvider     = provider;   // the resolver fast-path below now serves this directly
        Log("[+] shop: captured CEntityComponentShoppingProvider 0x%llx from RegisterEvents",
            static_cast<unsigned long long>(provider));
    }
    // Always run the engine's original: it registers the eight UI/Kiosk listeners the provider
    // needs. Never skip it -- this hook only observes, it does not take over.
    if (g_origRegisterEvents) g_origRegisterEvents(provider);
}

static void InstallProviderCapture() {
    uintptr_t* slot = reinterpret_cast<uintptr_t*>(g_base + kRegisterEventsSlotRva);
    const uintptr_t expected = g_base + kRegisterEventsRva;
    __try {
        const uintptr_t current = *slot;
        if (current != expected) {
            Log("[!] shop: RegisterEvents slot 0x%p = 0x%llx (expected 0x%llx) - capture skipped",
                static_cast<void*>(slot), static_cast<unsigned long long>(current),
                static_cast<unsigned long long>(expected));
            return;
        }
        DWORD oldProtect = 0;
        if (!VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &oldProtect)) {
            Log("[!] shop: RegisterEvents slot protect failed (%lu)", GetLastError());
            return;
        }
        g_origRegisterEvents = reinterpret_cast<RegisterEventsFn>(current);
        *slot = reinterpret_cast<uintptr_t>(&Hook_RegisterEvents);
        DWORD discarded = 0;
        VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &discarded);
        Log("[+] shop: RegisterEvents virtual captured (slot 0x%p -> wrapper 0x%p)",
            static_cast<void*>(slot), static_cast<void*>(&Hook_RegisterEvents));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: RegisterEvents slot install faulted (ignored)");
    }
}

// Close the transaction the way the shop service would. Without this nothing ever moves the client
// state machine off "request pending": the HUD keeps the KioskTransactionPending hint and the next
// long-press F is refused. Only CEntityComponentShoppingProvider can answer this, so pass the
// shopping provider -- never the UI provider.
//
// g_shopProvider used to be populated ONLY by the long-press-F hook. A player who buys straight from
// the panel never ran that hook, so every panel transaction logged
// "cannot report flow completion (fn=1 prov=0x0)" -- the item was granted and the wallet moved, but
// the engine's state machine was never closed and the HUD span for "processing".
//
// 2026-12-13 root cause of the STILL-spinning panel (Game.log 14:12:30.215):
//   "RmShopFlowResponse> Shop Flow Response ... result[Success]"
//   "RmShopFlowResponse> Missing Shop Component, Aborting"
// same millisecond. The purchase itself succeeded; we injected flow completion with the WRONG
// provider. g_capturedProvider was a GLOBAL singleton left at the last provider to run
// RegisterEvents (CE: 0x588201182a0, whose +0x180 EntityId is 0), so sub_143F3C190 could not find
// its shop component. One opening registers ~23 providers; opening a panel does NOT re-register,
// so a single global can never identify the terminal the player is actually using.
//
// Correct source: the ShopUIProvider and the ShoppingProvider are two components on the SAME entity.
// CE 2026-12-13 measured the UI provider's owning-entity field at +8 (tagged pointer):
//   uiProvider 0x2d7960538c8 +8 = 0x200002d79604f790 -> entity 0x2d79604f790 (vtbl valid)
// NOT at +0x180 -- that offset is CEntityComponentShoppingProvider's EntityId
// (sub_143F3C190 reads provider+0x180). The old fallback read +0x180 off the UI provider, i.e. the
// wrong field of the wrong class. Ask the entity for the shopping component the way the engine does.
// 2026-12-13 23:11 CE breakpoint at OnStandardItemBuyRequest (RVA 0x3F6E3A0) proved:
//   engine-passed ShoppingProvider = 0x57B201182A0 = g_capturedProvider (the LAST provider
//   captured at RegisterEvents -- it is NOT stale; it is exactly the one the engine uses).
//   On the long-press-F path the engine fills provider+0x180 (EntityId) = 0x2E9118C906.
//   On the panel-confirm path that field is still 0, because the panel flow never runs the
//   engine's buy initializer. sub_143F3C190 (what RmShopFlowResponse calls) reads +0x180,
//   gets 0, returns 0 -> "Missing Shop Component, Aborting" -> UI spins forever.
//   The ShopUIProvider's own +0x180 already holds that SAME EntityId (CE: 0x2E9118C906).
//   So panel-confirm only has to copy UI+0x180 into provider+0x180 before reporting completion.
// The previous attempt called EntityComponent(entity, "EntityComponentShoppingProvider") from
// the +8 entity; that path faulted on every purchase (g_sp.components is not usable here) and
// left provider=0. Removed entirely -- this version does only field copy + the engine's own check.
uintptr_t ResolveShoppingProvider(uintptr_t uiProvider) {
    if (!uiProvider || !g_base || !g_capturedProvider) return 0;
    __try {
        uint64_t eid = *reinterpret_cast<const uint64_t*>(g_capturedProvider + 0x180);
        if (!eid) {
            const uint64_t uiEid = *reinterpret_cast<const uint64_t*>(uiProvider + 0x180);
            if (!uiEid) {
                Log("[!] shop: UI provider 0x%llx has no EntityId at +0x180",
                    static_cast<unsigned long long>(uiProvider));
                return 0;
            }
            // Patch the field the engine itself writes on the F path. Safe: this is the engine's
            // own provider object and +0x180 is its normal EntityId slot.
            *reinterpret_cast<uint64_t*>(g_capturedProvider + 0x180) = uiEid;
            eid = uiEid;
            Log("[+] shop: patched ShoppingProvider 0x%llx +0x180 = 0x%llx from UI provider",
                static_cast<unsigned long long>(g_capturedProvider),
                static_cast<unsigned long long>(uiEid));
        }
        // Same gate the engine applies in RmShopFlowResponse: make sure this provider resolves to
        // a shop component now, so we never hand a dead object to the engine and abort the flow.
        const uintptr_t shopComp = g_shopComp ? (g_shopComp(g_capturedProvider) & kPtrMask) : 0;
        if (!shopComp) {
            Log("[!] shop: provider 0x%llx (eid 0x%llx) has no shop component - rejected",
                static_cast<unsigned long long>(g_capturedProvider),
                static_cast<unsigned long long>(eid));
            return 0;
        }
        g_shopProvider = g_capturedProvider;
        g_cachedUiForShopping = uiProvider;
        return g_capturedProvider;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: shopping-provider resolve faulted for UI provider 0x%llx",
            static_cast<unsigned long long>(uiProvider));
        return 0;
    }
}

void ReportFlowComplete(uintptr_t provider, uint64_t playerId, const char* who) {
    if (!g_flowResponse || !provider || !playerId) {
        Log("[!] shop: %s: cannot report flow completion (fn=%d prov=0x%llx player=0x%llx)", who,
            g_flowResponse ? 1 : 0, static_cast<unsigned long long>(provider),
            static_cast<unsigned long long>(playerId));
        return;
    }
    __try {
        g_flowResponse(provider, playerId, 0, 1);
        Log("[+] shop: %s: OnShopFlowResponse(result 0) injected - transaction closed", who);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: %s: OnShopFlowResponse faulted (ignored)", who);
    }
    // The server transaction is closed above on CEntityComponentShoppingProvider, but that is a
    // DIFFERENT object from the confirm modal's provider. The spinner lives on the UI provider
    // (+0x1728 EShopTransactionState) and is dismissed only by that class's own RmShopFlowResponse
    // at 0x5217310 -- normally called from inside SendShopBuyRequest/SendShopSellRequest, which our
    // hooks consume. Driving ShoppingProvider::OnRequestData to state 6 did NOT close it (proven by
    // CE 2026-12-15). So call the UI provider's handler here with result=0 (Success).
    // `provider` here is the ShoppingProvider (callers pass ResolveShoppingProvider(...)); the UI
    // object is g_uiProvider, which every panel buy/sell hook sets before reaching this function.
    // playerId is the same handle both classes use ([uiProvider+0x1730], kProvPlayerOff=0x1730).
    if (g_uiFlowResponse && g_uiProvider) {
        __try {
            g_uiFlowResponse(g_uiProvider, playerId, 0, 1);
            Log("[+] shop: %s: UI RmShopFlowResponse(Success) injected - modal spinner close", who);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] shop: %s: UI RmShopFlowResponse faulted (ignored)", who);
        }
    } else {
        Log("[!] shop: %s: UI modal close skipped (uip=0x%llx fn=%d)", who,
            static_cast<unsigned long long>(g_uiProvider), g_uiFlowResponse ? 1 : 0);
    }
}

// The engine's per-player request state gates the next purchase ("Player Request State not idle").
// The client sets it when a request goes out and only the authority's reply clears it, so offline
// it stays set and the confirm button stops working after the first buy. State 0 deletes the entry,
// so this is idempotent and safe to call on every purchase.
//
// The shop component and the player id are passed in, never read off the provider: the three hooks
// this file installs do NOT all receive the same class.
//   * Hook_ShopBuy / Hook_ShopSell replace methods of CEntityComponentShopUIProvider, whose +392
//     (shop component) and +5936 (local player) are real.
//   * Hook_StandardItemBuy replaces CEntityComponentShoppingProvider::SendStandardItemBuyRequest.
//     That class has neither field -- +392 and +5936 there are unrelated data, so reading them
//     wrote a garbage shop handle into the request-state table.
void ResetRequestState(uintptr_t shopComp, uint64_t playerId, const char* who) {
    if (!g_setState || !shopComp || !playerId) return;
    g_setState(shopComp, playerId, 0);
    Log("[shop] %s: request state reset for player 0x%llx (shop comp 0x%llx)", who,
        static_cast<unsigned long long>(playerId), static_cast<unsigned long long>(shopComp));
}

// The shop component behind any provider class: the UI provider keeps it at +392, the shopping
// provider only answers through the engine's own accessor (which is what sub_143F9DF70 uses).
uintptr_t ShopCompOf(uintptr_t provider, bool uiProvider) {
    if (!provider) return 0;
    __try {
        if (uiProvider)
            return *reinterpret_cast<const uintptr_t*>(provider + kProvShopCompOff) & kPtrMask;
        if (g_shopComp) return g_shopComp(provider) & kPtrMask;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

// Local player EntityId, plus the shop component, for a caller that only has the shopping provider.
// The UI provider is remembered from the panel takeover and from every buy/sell hook, because it is
// the only object that carries the player id.
bool UiShopContext(uintptr_t* shopComp, uint64_t* playerId) {
    if (!g_uiProvider) return false;
    __try {
        const uint64_t pid = *reinterpret_cast<const uint64_t*>(g_uiProvider + kProvPlayerOff);
        const uintptr_t comp = ShopCompOf(g_uiProvider, true);
        if (!pid || !comp) return false;
        *shopComp = comp;
        *playerId = pid;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

// Replacement for both `call sub_145223880` sites. Same three arguments, same stack, same return
// address; on any doubt the engine's own function runs and offline behaviour is exactly as before.
void __fastcall Hook_ShopBuy(uintptr_t provider, uintptr_t item, uint32_t quantity) {
    // Entry trace, before every gate. The panel's confirm button only reaches this through
    // ClConfirmTransactionModal (0x50D9EB0), and that function bails out long before the call when
    //   * the modal selection index at +0x3F8 is negative (0x50DA104 `test r8,r8 / js 0x50DA1AB`)
    //   * or >= the number of 2480-byte rows in +0x348 (0x50DA139 `cmp r8,rdx / jae`)
    // In both cases it logs "Invalid inventory selection" and never calls us. Without this line
    // there is no way to tell "the click never arrived" from "the hook refused it".
    if (!t_inBuyHook) {
        __try {
            Log("[shop] confirm-buy entry: prov=0x%llx item=0x%llx qty=%u (+220=%d +3F8=%lld "
                "+1048=%d price=%.3f)",
                static_cast<unsigned long long>(provider), static_cast<unsigned long long>(item),
                quantity, *reinterpret_cast<const int*>(provider + 0x220),
                static_cast<long long>(*reinterpret_cast<const int64_t*>(provider + 0x3F8)),
                *reinterpret_cast<const int*>(provider + 0x1048),
                static_cast<double>(*reinterpret_cast<const float*>(item + kItemPriceOff)));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[shop] confirm-buy entry: prov=0x%llx item=0x%llx qty=%u (fields unreadable)",
                static_cast<unsigned long long>(provider), static_cast<unsigned long long>(item),
                quantity);
        }
    }
    if (!g_enabled || !g_buy || !provider || !item || t_inBuyHook) {
        g_buy(provider, item, quantity);
        return;
    }
    const ReentryGuard reentry(t_inBuyHook);

    const uint64_t ghost = GhostPersistActiveContainerId();
    if (!ghost) {   // no ghost yet: nothing to stow into, so keep today's behaviour
        g_buy(provider, item, quantity);
        return;
    }

    __try {
        // The confirm-modal path is the only place where +0x3F8 / +0x1048 are meaningful, so dump
        // once per session here as well.
        static bool dumpedConfirm = false;
        if (!dumpedConfirm) { dumpedConfirm = true; DumpProviderState("confirm", provider); }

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
            // Offline the authority never bills us, so debit the wallet locally for what we actually
            // granted. client_price is the per-unit figure the UI agreed to (+0x304, same as sell);
            // when the row came out of the ghost container instead of the buy list it is 0, so fall
            // back to the UEX BuyPrice for the same GUID.
            char gs[37] = {};
            GuidString(guid, gs);
            float unit = *reinterpret_cast<const float*>(item + kItemPriceOff);
            const char* priceFrom = "client_price";
            if (!(unit > 0.0f) || unit > 1e9f) {
                auto pb = g_guidBuyPrice.find(gs);
                if (pb != g_guidBuyPrice.end()) {
                    unit = static_cast<float>(pb->second);
                    priceFrom = "UEX BuyPrice";
                } else {
                    priceFrom = nullptr;
                }
            }
            if (priceFrom) {
                const double totalD = static_cast<double>(unit) * static_cast<double>(queued) + 0.5;
                WalletApply(-static_cast<int64_t>(totalD), 1, "shop:buy");
            } else {
                Log("[!] shop: buy price %.3f out of range - items granted, no debit (GUID %s not in "
                    "the UEX shelves either)", unit, gs);
            }
            // This hook replaces a method of the UI provider, so provider+392 / +5936 are valid.
            g_uiProvider = provider;
            ResetRequestState(ShopCompOf(provider, true),
                              *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff), "buy");
            // The engine leaves the transaction in BuyRequestProcessing (3) after a real request and
            // only the authority's reply moves it on. We consumed the request, so put the panel back
            // into WaitingForItemSelection (2) or the modal spins forever.
            *reinterpret_cast<int*>(provider + kProvStateOff) = kTxWaitingSelect;
            // The UI provider cannot answer OnShopFlowResponse (different class). Resolve the
            // shopping provider on the same entity -- the panel-only path never ran the long-press-F
            // hook that used to be the sole source of g_shopProvider, which left the HUD spinning.
            ReportFlowComplete(ResolveShoppingProvider(provider),
                               *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff),
                               "confirm-buy");
            Log("[+] shop: bought %u x GUID %016llX%016llX -> ghost 0x%llx (queued %u; price %.3f "
                "from %s)", want, static_cast<unsigned long long>(hi),
                static_cast<unsigned long long>(lo), static_cast<unsigned long long>(ghost), queued,
                static_cast<double>(unit), priceFrom ? priceFrom : "none");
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

// P1-a: the panel's buy path is OnStandardItemBuyRequest -> sub_143F9DF70(SendStandardItemBuyRequest).
// sub_143F9DF70 has exactly TWO call sites (xrefs_to 0x143F9DF70):
//   0x3F6E7A2  in sub_143F6E3A0 (OnStandardItemBuyRequest), taken only when [+0x278] != 1
//   0x3F020D5  in sub_143F01F20 (OnGainedAuthority) state 4 -- THIS is the long-press F path
// Patching only the first one is why "long press F" never reached the hook: when the provider is
// idle ([+0x278]==1) sub_143F6E3A0 stores the arguments, sets state 4 and returns WITHOUT calling,
// and the call happens later from OnGainedAuthority. Both sites are patched now.
//
// Call-site patches, not an entry detour: sub_143F9DF70 starts with `mov [rsp+8], rbx`, and the
// callee reads those spilled slots back, so a trampoline (which runs the stolen bytes with rsp 8
// bytes lower) would corrupt the caller's frame. Re-pointing the E8 keeps rsp, the shadow space and
// the five arguments bit-identical to the engine's own call. Same reason the sell side stays on its
// two call sites (sub_145224280 starts with `mov [rsp+18h], r9b`, also read back).
using StandardBuyFn = void(__fastcall*)(uintptr_t, uint64_t, uint64_t, const uint8_t*, uint64_t);
constexpr uintptr_t kStandardBuyCallRva  = 0x3F6E7A2;   // OnStandardItemBuyRequest, [+0x278] != 1
constexpr uintptr_t kStandardBuyCallRvaB = 0x3F020D5;   // OnGainedAuthority state 4 (long-press F)
constexpr uintptr_t kStandardBuyRva      = 0x3F9DF70;
StandardBuyFn g_standardBuy = nullptr;

void __fastcall Hook_StandardItemBuy(uintptr_t provider, uint64_t playerId, uint64_t a3,
                                     const uint8_t* guidPtr, uint64_t quantity) {
    if (!g_enabled || !g_standardBuy || !provider || !guidPtr || t_inBuyHook) {
        g_standardBuy(provider, playerId, a3, guidPtr, quantity);
        return;
    }
    const ReentryGuard reentry(t_inBuyHook);
    const uint64_t ghost = GhostPersistActiveContainerId();
    if (!ghost) { g_standardBuy(provider, playerId, a3, guidPtr, quantity); return; }

    __try {
        const uint8_t* const guid = guidPtr;
        const uint64_t lo = *reinterpret_cast<const uint64_t*>(guid);
        const uint64_t hi = *reinterpret_cast<const uint64_t*>(guid + 8);
        if (!lo && !hi) { g_standardBuy(provider, playerId, a3, guidPtr, quantity); return; }

        const uintptr_t registry = VCall<uintptr_t>(*g_tp.entitySystem, actors::kEsClassRegistry);
        const uintptr_t cls = registry
            ? VCall<uintptr_t>(registry, 0x18, reinterpret_cast<const uint64_t*>(guid)) : 0;
        if (!cls) {
            Log("[!] shop: standard-buy GUID %016llX%016llX not in class registry - left to engine",
                static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
            g_standardBuy(provider, playerId, a3, guidPtr, quantity); return;
        }
        const uintptr_t comp = GhostContainer();
        if (!comp) { g_standardBuy(provider, playerId, a3, guidPtr, quantity); return; }

        uint32_t want = quantity ? static_cast<uint32_t>(quantity) : 1;
        if (want > kMaxBuyQty) { Log("[shop] standard-buy qty %llu clamped", (unsigned long long)quantity); want = kMaxBuyQty; }
        uint32_t queued = 0;
        for (uint32_t i = 0; i < want; ++i)
            if (SpawnAndQueueStow(ghost, cls, "shop-buy-panel", "ghost1/local")) ++queued;

        if (queued) {
            // g_guidBuyPrice keys are the lower-case strings exactly as they appear in the UEX
            // shelf JSON. GuidString builds that same spelling from the engine's 16 bytes.
            char gs[37] = {};
            GuidString(guid, gs);
            auto p = g_guidBuyPrice.find(gs);
            const int64_t unit = (p != g_guidBuyPrice.end()) ? p->second : 0;
            if (unit > 0)
                WalletApply(-unit * static_cast<int64_t>(queued), 1, "shop:buy-panel");
            else
                Log("[!] shop: no UEX price for %s - items granted, no debit", gs);

            // provider here is the CEntityComponentShoppingProvider, so it is the one that can
            // answer OnShopFlowResponse. +392/+5936 on this class are NOT the shop component and
            // the player id -- resolve the shop component through the engine's own accessor.
            // provider here IS the shopping provider, so cache it directly. Clear the UI-provider
            // tag: the cache is valid until a panel transaction asks to resolve from a specific UI
            // provider, at which point ResolveShoppingProvider re-derives it from that terminal.
            g_shopProvider = provider;
            g_cachedUiForShopping = 0;
            uintptr_t shopComp = ShopCompOf(provider, false);
            uint64_t pid = playerId;
            if (!shopComp || !pid) {
                uintptr_t c2 = 0; uint64_t p2 = 0;
                if (UiShopContext(&c2, &p2)) { shopComp = c2; pid = p2; }
            }
            // The request state table would otherwise keep the entry alive and refuse the next
            // request. OnShopFlowResponse does this too, but only when it reaches its success
            // branch; do it here as well so a faulted flow call cannot leave us locked out.
            ResetRequestState(shopComp, pid, "standard-buy");
            // Close the transaction. This is the callback offline never gets: the shop service
            // answers OnShopFlowResponse and nothing else moves the client state machine off
            // "request pending", which is why the HUD stayed on the pending hint and the next
            // long-press F was refused. It runs m_clientState through the engine's own machine
            // (4 -> 2 -> 6), clears the 60.0f timer at +0x2A0 and drops the pending marker.
            ReportFlowComplete(provider, pid, "standard-buy");
            __try {
                Log("[shop] standard-buy: m_clientState now %d",
                    *reinterpret_cast<int*>(provider + kProvClientStateOff));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            // The panel (when it happens to be open) is a different object with its own transaction
            // state. Put it back on WaitingForItemSelection so its confirm button unlocks.
            if (g_uiProvider) {
                __try {
                    *reinterpret_cast<int*>(g_uiProvider + kProvStateOff) = kTxWaitingSelect;
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            Log("[+] shop: panel-bought %u x GUID %016llX%016llX -> ghost 0x%llx (queued %u; price %lld)",
                want, static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo),
                static_cast<unsigned long long>(ghost), queued, static_cast<long long>(unit));
            return;   // consumed: no SShopBuyRequest, no authority transaction
        }
        Log("[!] shop: standard-buy nothing queued - left to engine");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: standard-buy hook faulted (ignored)");
    }
    g_standardBuy(provider, playerId, a3, guidPtr, quantity);
}

// Replacement for both `call sub_145224280` (SendShopSellRequest) sites. Offline the authority would
// neither remove the items nor pay us, so the request would spin forever. We remove matching items
// from the ghost container and credit the wallet locally. If the ghost does not actually hold the
// offered item, we refuse and leave the request to the engine (no money out of thin air).
void __fastcall Hook_ShopSell(uintptr_t provider, uintptr_t item, int quantity, uint8_t wholeStack) {
    // Same entry trace as the buy side: ClConfirmTransactionModal only calls this after the +0x3F8
    // selection check, so this line proves whether the click got that far.
    if (!t_inSellHook) {
        __try {
            Log("[shop] confirm-sell entry: prov=0x%llx item=0x%llx qty=%d stack=%u (+220=%d "
                "+3F8=%lld +1048=%d price=%.3f)",
                static_cast<unsigned long long>(provider), static_cast<unsigned long long>(item),
                quantity, wholeStack, *reinterpret_cast<const int*>(provider + 0x220),
                static_cast<long long>(*reinterpret_cast<const int64_t*>(provider + 0x3F8)),
                *reinterpret_cast<const int*>(provider + 0x1048),
                static_cast<double>(*reinterpret_cast<const float*>(item + kItemPriceOff)));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[shop] confirm-sell entry: prov=0x%llx item=0x%llx qty=%d (fields unreadable)",
                static_cast<unsigned long long>(provider), static_cast<unsigned long long>(item),
                quantity);
        }
    }
    if (!g_enabled || !g_sell || !provider || !item || quantity <= 0 || t_inSellHook) {
        g_sell(provider, item, quantity, wholeStack);
        return;
    }
    const ReentryGuard reentry(t_inSellHook);
    // This hook replaces a method of CEntityComponentShopUIProvider, so +392 (shop component) and
    // +5936 (local player) are the real fields -- the one hook where that is true.
    g_uiProvider = provider;
    __try {
        const uint8_t* const guid = reinterpret_cast<const uint8_t*>(item + kItemGuidOff);
        const uint64_t lo = *reinterpret_cast<const uint64_t*>(guid);
        const uint64_t hi = *reinterpret_cast<const uint64_t*>(guid + 8);
        if (!lo && !hi) { g_sell(provider, item, quantity, wholeStack); return; }

        int want = quantity;
        if (want > kMaxSellQty) {
            Log("[shop] sell quantity %d clamped to %d", want, kMaxSellQty);
            want = kMaxSellQty;
        }

        // Remove only what the ghost actually holds. The engine's own erase keeps the 80B table,
        // counter and mass consistent; a partial fill is reported and paid for accurately.
        const int sold = GhostConsumeByGuid(guid, want);
        if (sold <= 0) {
            Log("[!] shop: sell refused - ghost holds no GUID %016llX%016llX (request left to engine)",
                static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
            g_sell(provider, item, quantity, wholeStack);
            return;
        }

        // The engine sets SellRequestProcessing (4) on the way into a real request and only the
        // authority's reply moves it to WaitingForItemSelection (2). We consumed the request, so
        // mirror the pair ourselves or the confirm button stays locked on "waiting for result".
        *reinterpret_cast<int*>(provider + kProvStateOff) = kTxSellProcessing;

        // client_price is the engine's per-unit figure for this exact selection -- but it is only
        // filled on rows the engine built from its own buy list. Sell rows are built out of the
        // ghost container, where +0x304 is 0, so every sale used to log
        // "sell price 0.000 out of range - items removed, no credit" and paid nothing.
        // Fall back to the UEX SellPrice for the same GUID, then to the buy price.
        char gs[37] = {};
        GuidString(guid, gs);
        float unit = *reinterpret_cast<const float*>(item + kItemPriceOff);
        const char* priceFrom = "client_price";
        if (!(unit > 0.0f) || unit > 1e9f) {
            auto ps = g_guidSellPrice.find(gs);
            if (ps != g_guidSellPrice.end()) {
                unit = static_cast<float>(ps->second);
                priceFrom = "UEX SellPrice";
            } else {
                auto pb = g_guidBuyPrice.find(gs);
                if (pb != g_guidBuyPrice.end()) {
                    unit = static_cast<float>(pb->second);
                    priceFrom = "UEX BuyPrice (no SellPrice row)";
                } else {
                    priceFrom = nullptr;
                }
            }
        }
        if (!priceFrom) {
            Log("[!] shop: sell price 0.000 out of range - items removed, no credit (GUID %s not in "
                "the UEX shelves either)", gs);
            ResetRequestState(ShopCompOf(provider, true),
                              *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff), "sell");
            *reinterpret_cast<int*>(provider + kProvStateOff) = kTxWaitingSelect;
            ReportFlowComplete(ResolveShoppingProvider(provider),
                               *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff), "sell");
            return;
        }
        // Money is in whole aUEC. Round halves up so a float price (e.g. 15460.5) is deterministic.
        const double totalD = static_cast<double>(unit) * static_cast<double>(sold) + 0.5;
        const int64_t total = static_cast<int64_t>(totalD);
        WalletApply(total, 1, "shop:sell");

        ResetRequestState(ShopCompOf(provider, true),
                          *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff), "sell");
        *reinterpret_cast<int*>(provider + kProvStateOff) = kTxWaitingSelect;
        // Same completion callback the buy side needed. The sell request also goes through
        // CEntityComponentShoppingProvider, so the answer has to be delivered there.
        ReportFlowComplete(ResolveShoppingProvider(provider),
                           *reinterpret_cast<const uint64_t*>(provider + kProvPlayerOff), "sell");
        Log("[+] shop: sold %d x GUID %016llX%016llX @ %.3f (%s) -> +%lld aUEC (of %d requested)",
            sold, static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo),
            unit, priceFrom, static_cast<long long>(total), quantity);
        return;   // consumed: no dead SShopSellRequest is sent
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] shop: sell hook faulted (ignored)");
    }
    g_sell(provider, item, quantity, wholeStack);
}

// Replacement for the single `call sub_1450D9EB0` inside OnBindingsTrigger. Reads the three gate
// inputs, repairs whatever the canvas never wrote, logs what it actually saw, and then runs the
// engine's own modal so the buy/sell call sites already patched inside it are reached. Everything is
// SEH-guarded and the engine call happens on every path -- this hook can never make things worse.
void __fastcall Hook_ConfirmModal(uintptr_t provider) {
    if (!g_enabled || !g_confirmModal || !provider) {
        if (g_confirmModal) g_confirmModal(provider);
        return;
    }
    int     dir      = 0;
    int     qty      = 0;
    int64_t disabled = 0;
    int64_t sel      = -1;
    uint64_t modalRows = 0;
    uint64_t listRows  = 0;
    uint8_t guid[16] = {};
    bool    read     = false;
    __try {
        dir      = *reinterpret_cast<const int*>(provider + kUiDirOff);
        qty      = *reinterpret_cast<const int*>(provider + kUiQtyOff);
        disabled = *reinterpret_cast<const int64_t*>(provider + kUiDisabledOff);
        sel      = *reinterpret_cast<const int64_t*>(provider + kUiSelIndexOff);
        const uintptr_t mb = *reinterpret_cast<const uintptr_t*>(provider + kUiModalBegin);
        const uintptr_t me = *reinterpret_cast<const uintptr_t*>(provider + kUiModalEnd);
        if (me > mb) modalRows = (me - mb) / kUiRowSize;
        const uintptr_t lb = *reinterpret_cast<const uintptr_t*>(provider + kUiListBegin);
        const uintptr_t le = *reinterpret_cast<const uintptr_t*>(provider + kUiListEnd);
        if (le > lb) listRows = (le - lb) / kUiListRowSize;
        read = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { read = false; }

    if (read) {
        bool repaired = false;
        // 1. Quantity. ClModalQuantityMultiplied never ran, so this is still 0 and the modal bails at
        //    its very first gate. One unit is the same default the quick-transaction button uses.
        if (qty <= 0) {
            qty = 1;
            *reinterpret_cast<int*>(provider + kUiQtyOff) = qty;
            repaired = true;
        }
        // 2. The shopUI/transactionModal/transactionDisabled property. The engine only proceeds when
        //    the sign bit is set; the constructor leaves 0 and the sole writer (ClModalQuantity-
        //    Multiplied) only ever writes non-negative reason codes, so offline it is never enabled.
        if (disabled >= 0) {
            *reinterpret_cast<int64_t*>(provider + kUiDisabledOff) = -1;
            repaired = true;
        }
        // 3. Selection. The row-click binding lives at entry+0x710 inside each 2480-byte row and
        //    ClLoadItemList never writes it, so the canvas may never record a click. Fall back to the
        //    first modal row only when nothing valid is selected -- never override a real selection.
        if (modalRows > 0 && (sel < 0 || static_cast<uint64_t>(sel) >= modalRows)) {
            sel = 0;
            *reinterpret_cast<int64_t*>(provider + kUiSelIndexOff) = sel;
            repaired = true;
        }
        if (sel >= 0 && static_cast<uint64_t>(sel) < modalRows) {
            __try {
                const uintptr_t entry =
                    *reinterpret_cast<const uintptr_t*>(provider + kUiModalBegin) +
                    kUiRowSize * static_cast<uintptr_t>(sel);
                memcpy(guid, reinterpret_cast<const void*>(entry + kItemGuidOff), sizeof(guid));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        char gs[37] = {};
        GuidString(guid, gs);
        Log("[shop] confirm-modal: dir=%s qty=%d disabled=0x%llX sel=%lld modalRows=%llu "
            "listRows=%llu guid=%s%s",
            dir == 1 ? "sell" : "buy", qty, static_cast<unsigned long long>(disabled),
            static_cast<long long>(sel), static_cast<unsigned long long>(modalRows),
            static_cast<unsigned long long>(listRows), gs,
            repaired ? "  (gate inputs repaired)" : "");
        if (modalRows == 0) {
            Log("[!] shop: confirm-modal: the +0x348 modal row list is empty - the engine will refuse "
                "this confirm no matter what the gates say");
        }
    } else {
        Log("[shop] confirm-modal: provider 0x%llx unreadable - calling the engine modal untouched",
            static_cast<unsigned long long>(provider));
    }
    g_confirmModal(provider);
}

// Four SInventoryId::IsValid calls inside the shop UI reject every offline inventory id. Offline the
// local SLocation carries owner=0/type=11 (`IsValid` wants owner==0&&type==0xA, or owner!=0&&type!=0xC),
// so each of these bails out before doing its work:
//   0x50E0C5B  ClSetModalIsActive        -> the "Buy" button never opens the transaction modal, so
//                                          +0xD78 / +0x1048 are never set and the confirm button is
//                                          unreachable. Game.log: "Invalid inventory selection at
//                                          CEntityComponentShopUIProvider::ClSetModalIsActive".
//   0x50DBCBB  ClModalQuantityMultiplied  -> quantity / transaction-disabled stay at their ctor values
//   0x51A0CCD  OnBindingsTrigger          -> modal price display for the selected row
//   0x51A10EC  OnBindingsTrigger          -> QuickTransaction button
//
// SCOPE: only these four call sites are re-pointed, NEVER the IsValid function itself. Making the
// function globally true would touch 64+ callers across unrelated engine systems and could regress
// the already-working long-press-F buy path. All four of these continue with the same SLocation
// object that was already readable (mod.log dumps loc+0xA0 successfully), so no new dereference of
// an invalid pointer is introduced -- the earlier +0x718 crash came from us WRITING that pointer,
// which this patch does not do.
char __fastcall IsValidOffline(uintptr_t /*id*/) { return 1; }
void InstallCallSite(uintptr_t rva, uintptr_t expected, void* replacement, const char* what);

void InstallInventoryIdGates() {
    constexpr uintptr_t kIsValidRva = 0x6C26F0;
    InstallCallSite(0x50E0C5B, kIsValidRva, reinterpret_cast<void*>(&IsValidOffline),
                    "isvalid:ClSetModalIsActive");
    InstallCallSite(0x50DBCBB, kIsValidRva, reinterpret_cast<void*>(&IsValidOffline),
                    "isvalid:ClModalQuantityMultiplied");
    InstallCallSite(0x51A0CCD, kIsValidRva, reinterpret_cast<void*>(&IsValidOffline),
                    "isvalid:modal price display");
    InstallCallSite(0x51A10EC, kIsValidRva, reinterpret_cast<void*>(&IsValidOffline),
                    "isvalid:QuickTransaction");

    // Quick SELL is a different branch of OnBindingsTrigger (0x51A1037). After the binding-id match
    // it refuses the click on two static reads that offline never become true:
    //   0x51A104D  cmp byte [provider+0x10D9],0 / jnz skip   -- a UI-only state bit (compared nowhere
    //              else except two other spots in this same function; not a safety gate)
    //   0x51A105A  cmp qword [entry+0x268],1 / jl skip        -- "total stack >= 1", computed by
    //              sub_145143EF0 from entry+0x3F0 + child items; ClLoadItemList never writes either
    //              field, so the sell rows we build always read 0 and the button can never fire.
    // NOP just those two short jumps. Past them the branch calls sub_145224280 with a hard-coded
    // quantity of 1, which is our already-patched Hook_ShopSell -- it re-reads the real quantity
    // from the ghost snapshot, so the stale +0x268 is never used for the transaction itself (only
    // for the `wholeStack` flag at 0x51A109E, where 0 is the correct answer for a quantity-1 sale).
    static const uint8_t kQsellDisable[6] = { 0x0F, 0x85, 0xA6, 0x02, 0x00, 0x00 };
    static const uint8_t kQsellQty[6]     = { 0x0F, 0x8C, 0x98, 0x02, 0x00, 0x00 };
    OpenGate(0x51A1054, kQsellDisable, sizeof(kQsellDisable), "quick-sell:modal-state-bit");
    OpenGate(0x51A1062, kQsellQty,     sizeof(kQsellQty),     "quick-sell:total-stack");

    // Quick BUY is the sibling branch. It already reaches `call sub_145223880` at 0x51A12D7 (our
    // Hook_ShopBuy) but two 2-byte short jumps skip past that call offline:
    //   0x51A12B7  cmp ebx,1 / jl  -- ebx is `provider+0x1308 / sub_145143EF0(row)`; ClLoadItemList
    //                                never fills +0x1308, so ebx comes out -1 and this jumps away
    //   0x51A12BB  test al,al / jz -- al is sub_1403BCA60(), an authority-side transaction check
    //                                that has no server to answer offline
    // NOP just the two jumps. Everything past them is the same fixed-quantity-1 call the panel
    // confirm path uses, and our hook ignores both ebx and al (it re-reads the price from UEX and
    // the item from the 2480-byte row). 2-byte patches, both byte-checked by OpenGate.
    static const uint8_t kQbuyQty[2]  = { 0x7C, 0x23 };
    static const uint8_t kQbuyCheck[2] = { 0x74, 0x1F };
    OpenGate(0x51A12B7, kQbuyQty,   sizeof(kQbuyQty),   "quick-buy:budget-check");
    OpenGate(0x51A12BB, kQbuyCheck, sizeof(kQbuyCheck), "quick-buy:authority-check");
}

// Install a 5-byte E8 call-site patch through a 14-byte absolute relay. `target` is the function the
// call is expected to reach; `fn` is our replacement. Both buy and sell sites use the same shape.
void InstallCallSite(uintptr_t rva, uintptr_t expected, void* replacement, const char* what) {
    uint8_t* const site = reinterpret_cast<uint8_t*>(g_base + rva);
    if (*site != 0xE8) {
        Log("[!] shop: %s call site at RVA 0x%llX is not an E8 call - not patched",
            what, static_cast<unsigned long long>(rva));
        return;
    }
    const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
    const uintptr_t actual = reinterpret_cast<uintptr_t>(site) + 5 +
                             static_cast<uintptr_t>(static_cast<int64_t>(rel));
    if (actual != g_base + expected) {
        Log("[!] shop: %s call site at RVA 0x%llX reaches 0x%llX, not RVA 0x%llX - not patched",
            what, static_cast<unsigned long long>(rva), static_cast<unsigned long long>(actual),
            static_cast<unsigned long long>(expected));
        return;
    }
    uint8_t* const relay = NearData(kRelaySize);
    if (!relay) {
        Log("[!] shop: %s has no relay cave within rel32 - not patched", what);
        return;
    }
    uint8_t jmp[kRelaySize] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t fn = reinterpret_cast<uint64_t>(replacement);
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
    Log("[+] shop: %s -> local handler (RVA 0x%llX -> relay 0x%p)", what,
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
    g_sell     = reinterpret_cast<SellFn>(base + kSellRva);
    g_stow     = reinterpret_cast<StowFn>(base + kStowItemRva);
    g_setState = reinterpret_cast<SetStateFn>(base + kSetStateRva);
    g_flash    = reinterpret_cast<FlashFn>(base + kFlashRva);
    // Engine accessors the takeover leans on. sub_143F3C190 is how sub_143F9DF70 itself resolves the
    // shop component from a ShoppingProvider, and sub_145268C90 clears the 136-byte SubLocations
    // vector that LoadSellingInfo used to clear for us.
    g_shopComp    = reinterpret_cast<ShopCompFn>(base + 0x3F3C190);
    g_clearVec136 = reinterpret_cast<ClearVec136Fn>(base + 0x5268C90);
    g_loadItemList = reinterpret_cast<LoadItemListFn>(base + kClLoadItemListRva);
    // The "the shop service answered" callback. Offline nothing calls it, so the transaction never
    // closes; both hooks inject it themselves after a successful local transaction.
    g_flowResponse = reinterpret_cast<FlowResponseFn>(base + kFlowResponseRva);
    // The confirm-modal spinner is owned by the UI provider, not ShoppingProvider. Its own
    // RmShopFlowResponse (0x5217310) is the only thing that posts the dismiss event; offline it is
    // never reached because our hooks consume SendShopBuyRequest/SendShopSellRequest.
    g_uiFlowResponse = reinterpret_cast<UiFlowResponseFn>(base + kUiFlowResponseRva);
    // Capture the authoritative CEntityComponentShoppingProvider at its RegisterEvents virtual so
    // ReportFlowComplete can close panel transactions (the panel-only path never sets g_shopProvider
    // through the long-press-F hook). No offset guessing; every provider instance passes through it.
    InstallProviderCapture();
    // The modal the confirm binding runs. Only ever called through Hook_ConfirmModal, which repairs
    // the gate inputs first and then calls straight through to this pointer.
    g_confirmModal = reinterpret_cast<ConfirmModalFn>(base + kConfirmModalRva);

    InstallCallSite(kBuyCallRvaA,  kBuyRva,  reinterpret_cast<void*>(&Hook_ShopBuy),  "buy:confirm-transaction-modal");
    InstallCallSite(kBuyCallRvaB,  kBuyRva,  reinterpret_cast<void*>(&Hook_ShopBuy),  "buy:second caller");
    InstallCallSite(kSellCallRvaA, kSellRva, reinterpret_cast<void*>(&Hook_ShopSell), "sell:confirm-transaction-modal");
    InstallCallSite(kSellCallRvaB, kSellRva, reinterpret_cast<void*>(&Hook_ShopSell), "sell:second caller");
    // The confirm button itself. Both buy/sell call sites above sit INSIDE ClConfirmTransactionModal,
    // so they are unreachable until its three gates pass -- and offline they never do. Taking the one
    // call to it over lets us fill in the quantity / disabled / selection inputs first.
    InstallCallSite(kConfirmCallRva, kConfirmModalRva,
                    reinterpret_cast<void*>(&Hook_ConfirmModal), "confirm:transaction-modal");
    // P1-a: the panel's long-F buy path. Without this the request reaches ValidateTransaction and
    // dies with "without Authority" even though the modal-confirm sites above are patched.
    // BOTH call sites: when the provider is idle ([+0x278]==1) OnStandardItemBuyRequest stores the
    // arguments, sets state 4 and returns without calling, and the real call comes later from
    // OnGainedAuthority -- that second site is what "long press F does nothing" was.
    g_standardBuy = reinterpret_cast<StandardBuyFn>(base + kStandardBuyRva);
    InstallCallSite(kStandardBuyCallRva, kStandardBuyRva,
                    reinterpret_cast<void*>(&Hook_StandardItemBuy), "buy:panel-standard-item");
    InstallCallSite(kStandardBuyCallRvaB, kStandardBuyRva,
                    reinterpret_cast<void*>(&Hook_StandardItemBuy), "buy:panel-standard-item (gained authority)");
    // The four shop-UI SInventoryId::IsValid calls reject every offline location id. Re-point only
    // those four call sites, never the engine function itself (64+ callers elsewhere must be left
    // alone). With these open the engine's own ClSetModalIsActive writes qty=1 and disabled=-1, so
    // the panel's Buy / QuickTransaction / Sell buttons finally reach our patched call sites.
    InstallInventoryIdGates();
    InstallShopAuthority();          // offline the client IS the authority; without it nothing lands
    InstallOfflineShelf();   // offline global-shop inventory: feed our JSON into the engine's own loader
    InstallShopInventoryRequest();   // suppress the gRPC inventory request before the gate lets it out
    InstallShopGates();              // then open the register-shop and UI gates
    InstallPanelTakeover();          // drive buy/sell mode locally, no authority round trip

    g_installed = true;
    Log("[+] shop: local buy + sell installed (hint=%s); buy spawns the item class into the ghost "
        "container, sell removes it and credits the wallet ledger",
        g_hint ? "on" : "off");
}

uintptr_t ShopLocalGhostContainer() { return GhostContainer(); }

// Spawn ONE item and queue its stow. The stow itself happens from the tick, once the entity exists.
static bool SpawnAndQueueStow(uint64_t containerId, uintptr_t cls, const char* className,
                              const char* label, int64_t mirrorToken, uint64_t* itemIdOut) {
    uint64_t id = 0;
    const double at[3] = { 0.0, 0.0, -kItemDrop };
    const char* const err = SpawnEntityNearPlayerClass(cls, at, id);
    if (err || !id) {
        Log("[!] cargo_test: %s spawn failed for %s (%s)", label, className, err ? err : "no id");
        return false;
    }
    if (itemIdOut) *itemIdOut = id;
    if (!QueueStow(id, containerId, label, className, mirrorToken)) {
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
    const uint64_t ghost = GhostPersistActiveContainerId();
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

bool ShopLocalQueueFull() { return g_pendingCount >= kMaxPendingStows; }

// ---- persistence replay: mirror row -> class GUID -> the same spawn + queued stow ----------------
// The class registry answers with a heap object whose vtable lives in the game image; anything else
// (the entity-id registry's slot 0x18 answers with a small integer) must never be called as a class.
static bool LooksLikeClassObject(uintptr_t obj) {
    if (!obj) return false;
    __try {
        const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(obj);
        return vtable >= g_base && vtable < g_base + 0x20000000ull;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ShopLocalQueueRestore(uint64_t containerId, const uint8_t classGuid[16], const char* itemName,
                           int64_t token) {
    if (!g_installed || !g_base || !classGuid || !containerId) return false;
    const uintptr_t registry = EntityClassRegistry();
    if (!registry) return false;
    uintptr_t cls = 0;
    __try {
        cls = VCall<uintptr_t>(registry, 0x18, reinterpret_cast<const uint64_t*>(classGuid));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cls = 0;
    }
    if (!LooksLikeClassObject(cls)) {
        Log("[!] persist: no entity class for GUID %02x%02x%02x%02x.. - row kept for the next rebuild",
            classGuid[0], classGuid[1], classGuid[2], classGuid[3]);
        return false;
    }
    bool ok = false;
    __try {
        ok = SpawnAndQueueStow(containerId, cls, itemName && *itemName ? itemName : "?", "restore",
                               token);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return ok;
}

bool ShopLocalSpawnIntoGhost(const char* className, uint64_t& itemIdOut) {
    itemIdOut = 0;
    if (!g_installed || !g_stow || !g_base || !className || !*className) return false;
    // The armory ghost only -- NOT GhostPersistActiveContainerId(), which switches to the ship's
    // own container while seated and would make the contract verify a different table.
    const uint64_t ghost = GhostContainerId();
    if (!ghost) { Log("[!] contracts: armory ghost not spawned; cargo '%s' not issued", className); return false; }
    const uintptr_t registry = EntityClassRegistry();
    if (!registry) return false;
    uintptr_t cls = 0;
    __try {
        cls = VCall<uintptr_t>(registry, 0x20, className);   // FindClassByName: byte-exact, case-sensitive
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!LooksLikeClassObject(cls)) {
        Log("[!] contracts: no entity class for cargo '%s' (class names are case-sensitive)", className);
        return false;
    }
    bool ok = false;
    uint64_t id = 0;
    __try {
        ok = SpawnAndQueueStow(ghost, cls, className, "contract/cargo", -1, &id);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (ok) itemIdOut = id;
    return ok;
}
