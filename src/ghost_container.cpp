// Offline ghost container: native-spawn a real container host and point the Location
// inventory at it, so stow and GetGridItem close on the same real 80B item table.
//
// Rationale (see analysis/plan/交接_1209_晚间_幽灵容器方案.md, 1209-2205, 1209-2253):
//   * Native Location inventories carry ownerId = playerGEID, which qword_149E68B88's vtbl+296
//     cannot resolve to an entity -> stow falls into persistence, GetGridItem reads an empty
//     snapshot: the "0 items / can't take out" bug.
//   * A 48-bit entityId (ghostId) DOES resolve. GetGridItem (sub_1443B7640) and the stow worker
//     (sub_1443C6940) both take config->ownerId -> vtbl+296 -> entity -> GetComponent(0x322) and
//     read/write that component's own +0xF0/+0xF8 80B table. Redirecting ownerId to a real entity
//     with a real container component makes both paths agree, with no stow/vtable hacks.
//
// Step 1 (GhostContainerTick): SpawnEntityNearPlayer("SCArmoryManager", {0,0,-depth}).
//   SCArmoryManager = 500 SCU, no geometry, no excluded item types, real container component.
//   Spawned 30 m below the player; CEntity stays streamed-in as long as it is in zone.
// Step 2 (InstallGhostContainer): detour sub_1406C3130, the ONLY type=3 Location config ctor.
//   Signature (__fastcall): (out, ownerId, locationId). It writes +16=locationId, +0=ownerId,
//   +8=3 and returns out. We call the original first, then overwrite +0 with ghostId ONLY when
//   the location matches the "active" location the engine is showing (see Step 4). Offline has a
//   single player, so no GEID filter is applied (per 2026-12-09).
//
// Step 3 (bypass store type-check): sub_1444CF0B0 (ProcessStoreItem) validates the item type
//   against the target container via a virtual call at vtable+344 (0x158). When it returns 0 the
//   code reports "invalid Item Type ... The client should not have been allowed to make this
//   request!" and rejects the store. Hex-Rays:
//       0x1444cf146  call r10            ; vtable+344 -> al
//       0x1444cf149  test al, al
//       0x1444cf14b  jnz loc_1444CF8E2   ; accepted -> real stow path
//       0x1444cf151  ...                 ; rejected -> error + MoveItemComplete(0)
//   Offline there is no authoritative server, so this anti-cheat gate has no legitimate job.
//   We keep the validation call itself (no side effects skipped) and only force the branch:
//       0F 85 91 07 00 00  (jnz +0x791)  ->  E9 92 07 00 00 90  (jmp +0x792, nop pad)
//   Same length, RIP-relative-neutral, lands exactly on loc_1444CF8E2.
//
// Step 4 (live-location retarget -- v12, 2026-12-10, replaces the v9/v10/v11 replay designs):
//   The Location inventory cache is filled ONCE, early, when the ghost does not exist yet, so it
//   holds playerGEID. A refresh is only possible through the engine's OWN live-parameter chain:
//       ShowLocationInventory(this, loc, ...)              sub_14626DFC0
//         -> "not cached" (node+348 == 0)
//         -> RequestInventoryData(this, 2, src, 0, container, dst, 0)   sub_146256A50
//         -> ... -> RequestLocationInventory               sub_1443C39F0
//         -> ctor hook (Step 2) writes ghostId -> QueryInventory enqueues with ghostId
//   The 2026-12-10 12:00 run PROVED this works when the player opens the inventory UI once after
//   the ghost is alive. That is the ONLY chain that carries live engine parameters and lets the
//   engine build its own callback (sub_1461BBD90), so re-triggering it from our own tick with a
//   deep-copied snapshot is what FAILED before:
//     * v9/v10 deep-copied RequestLocationInventory's r15 (caller-stack struct) and replayed it
//       35 s later -> "replay faulted", QueryInventory never enqueued (r15 nested pointers dead).
//     * v11 made the copy self-contained but copied the callback array into our own buffer; the
//       engine dereferences that cb as a LIVE callback object in the async completion path, so it
//       read handle 0x2215E6E7 and crashed 4 ms after the query.
//   FIX (v12): do NOT replay anything. Detour ShowLocationInventory at its ENTRY and record the
//   engine's live locationId in g_activeLoc; the ctor hook (Step 2) then targets that live loc.
//   We forward all original arguments untouched, never build a request, never touch cb/r15, and
//   never change control flow -> there is no copied object for the engine to dereference, so the
//   v10 fault and the v11 crash cannot happen. Because g_activeLoc follows whatever location the
//   engine actually opens, this is generic for any Location, not just Orison.
//   The trade-off (accepted): the player still opens the inventory UI once after landing. With
//   the ghost alive and Step 2 targeting the live loc, that single open ALWAYS refreshes the cache.
//   SCO_GHOST_CONTAINER / SCO_GHOST_REFRESH control the hooks; ETwitter env below.
//
// Step 6 (ctor scope -- v14, 2026-12-10): the Location ctor has 45 call sites over the whole map.
//   Rewriting ownerId on ALL of them also poisoned ATC's own SInventoryId build for a ship stow
//   (StowEntityAggregate builds loc=Orison, owner=playerGEID through the same ctor). The engine then
//   rejected the stow with "inventoryConfig.id must be same as InventoryId", the ship never entered
//   storage, and the next retrieve sat in LandingAreaInstanceInQueue until [TIMEOUT FAIL]
//   (12-10 13:07 + 13:09 run). The rewrite is now limited to the two Location-inventory QUERY entry
//   points, both reached solely from QueryInventoryInternal (sub_1444D2750 -- verified: each has
//   exactly one code xref). Every other caller keeps the engine's ownerId, so a stow can no longer
//   be corrupted; a missed query path only degrades to "no ghost redirect", never a bad write.
//
// Switches: SCO_GHOST_CONTAINER=0 disables all halves; SCO_GHOST_DEPTH=<metres> (default 30);
//           SCO_GHOST_LOC=<decimal locationId> (default 1105811199, fallback before any UI open);
//           SCO_GHOST_NO_TYPECHECK=0 keeps the engine's store type-check (default: bypass);
//           SCO_GHOST_REFRESH=0 disables the ShowLocationInventory live-loc retarget;
//           SCO_GHOST_GATE=1 re-enables the pre-spawn send swallow (known to wedge the queue);
//           SCO_GHOST_CTOR_SCOPE=0 rewrites ownerId on every ctor caller again (legacy, pre-v14).
// ---------------------------------------------------------------------------------------------
#include "ghost_container.h"
#include "hooks.h"       // HookFunction
#include "elevator_chain.h" // v20: unstick the phantom request, deliver the local response
#include "elevator_take.h"  // v24: retrieve = spawn the cargo entity, then let the engine attach it
#include "ghost_persist.h" // GhostPersistActiveContainerId: seated means the ship is the host
#include "spawner.h"     // SpawnerReady, SpawnEntityNearPlayer, EntityAlive
#include "teleport.h"    // GetLocalPlayer
#include <stdlib.h>
#include <string.h>      // memcmp
#include <intrin.h>      // _ReturnAddress

namespace {

using LocCtorFn = uintptr_t(__fastcall*)(uintptr_t out, uint64_t owner, uint32_t loc);
using ShowLocFn = void(__fastcall*)(uintptr_t self, uint32_t loc, char a3, uintptr_t container);

// sub_1406C3130 / RVA 0x6C3130 -- first 7 bytes are two whole instructions
// (mov eax,r8d ; mov [rcx+10],rax), no RIP-relative/branch, safe to relocate.
constexpr uintptr_t kCtorRva     = 0x6C3130;
constexpr uint8_t   kCtorPrologue[7] = { 0x41, 0x8B, 0xC0, 0x48, 0x89, 0x41, 0x10 };

// sub_1444CF0B0 (ProcessStoreItem) store type-check branch, RVA 0x44CF14B.
// jnz rel32 +0x791 -> jmp rel32 +0x792 + nop; both land on loc_1444CF8E2.
constexpr uintptr_t kTypeCheckRva   = 0x44CF14B;
constexpr uint8_t   kJnzBefore[6]   = { 0x0F, 0x85, 0x91, 0x07, 0x00, 0x00 };
constexpr uint8_t   kJmpAfter[6]    = { 0xE9, 0x92, 0x07, 0x00, 0x00, 0x90 };

// sub_1444F89A0 (RequestLocationInventory send), RVA 0x44F89A0.
// Prologue 5 bytes = one whole instruction (mov [rsp+8],rbx), safe to relocate. Arg2 (rdx) is the
// SInventoryId* built by sub_1406C3130: +0=ownerId qword, +8=type dword (3=Location),
// +0x10=locationId. While the ghost is NOT spawned we swallow any Orison Location request so the
// engine never caches playerGEID as that Location's inventory id - no fake id, no ctor-time spawn.
constexpr uintptr_t kReqInvRva     = 0x44F89A0;
constexpr uint8_t   kReqInvPrologue[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };

// sub_14626DFC0 = CSCLocalPlayerPersonalThoughtComponent::ShowLocationInventory
// (RVA 0x626DFC0). Variadic in the engine, but the only real calls pass exactly 4 args:
//   (this, uint32 locationId, char openFull, TComponentPtr container)
// Prologue is three whole movs (14 bytes = 5+5+4) writing rbx/r9/edx into the home slots; no
// RIP-relative, no branch, and it stops right before `push rbp`, so stealing 14 bytes keeps the
// stack frame and the engine's va_start/va_arg on container intact. We detour ONLY to record the
// live locationId, then forward all four args unchanged to the original.
constexpr uintptr_t kShowLocRva = 0x626DFC0;
constexpr uint8_t   kShowLocPrologue[14] = { 0x48, 0x89, 0x5C, 0x24, 0x18,
                                             0x4C, 0x89, 0x4C, 0x24, 0x20,
                                             0x89, 0x54, 0x24, 0x10 };

// Step 5 (cache-flag maintenance -- v13, 2026-12-10): the engine's QueryInventory completion writes
// ghostId into the Location cache node (node+0x20) but does NOT set its cached flag (node+348) back
// to 1. With +348 stuck at 0 every UI open re-queries and hands the UI an empty snapshot, which
// overwrites freshly stowed items (CE-verified 12:10 run: stow Succeeded, then Item[0] each open;
// manually writing +348=1 made the items appear). So we maintain the flag ourselves:
//   * On ShowLocationInventory, if the cache node for this live loc still holds playerGEID and
//     +348==1, clear +348 -> the engine's OWN "not cached" branch re-queries with live params and
//     its own callback (Step 4 chain), ctor hook writes ghostId.
//   * In the tick, once that node's owner has become ghostId, write +348 back to 1 -> the UI uses
//     the cache and shows the items. Both writes are one byte, guarded by SEH; no request object,
//     callback, r15 or control flow is touched, so v10 fault / v11 crash cannot recur.
// Red-black tree walk mirrors the engine/CE-verified layout: comp+736 = header, header+0 = first
// node, node+25 selects node+16 / node+8, terminate at header. Node: +148 kind(2=Location),
// +0x20 owner id, +0x30 locationId, +348 cached byte.
constexpr uintptr_t kCacheTreeOff   = 736;
constexpr uintptr_t kCacheKindOff   = 148;
constexpr uintptr_t kCacheOwnerOff  = 0x20;
constexpr uintptr_t kCacheLocOff    = 0x30;
constexpr uintptr_t kCacheFlagOff   = 348;
constexpr uintptr_t kCacheRedOff    = 25;
constexpr uintptr_t kCacheLeftOff   = 8;
constexpr uintptr_t kCacheRightOff  = 16;

// Step 6 (v14): caller whitelist for the ctor rewrite. Both sites are E8 rel32 calls whose target
// resolves to 0x1406C3130 (re-checked at install time, see CallTargetsCtor); the RVAs below are the
// return addresses (call_addr + 5) the detour sees in _ReturnAddress().
//   sub_1443C39F0 RequestLocationInventory : call at 0x1443C3F20 -> return RVA 0x43C3F25
//   sub_1443C30D0 AccessToInventory        : call at 0x1443C358E -> return RVA 0x43C3593
// Both functions have exactly one code xref each, and it is QueryInventoryInternal -- i.e. they are
// pure item-query entries. ATC's ship stow builds its SInventoryId in its own code, so it is not on
// this list and keeps ownerId = playerGEID (that is what makes the stow succeed).
constexpr uintptr_t kQueryRetRvaA  = 0x43C3F25;
constexpr uintptr_t kQueryRetRvaB  = 0x43C3593;
// VERIFY BRANCH: the FREIGHT ELEVATOR's own ctor call, inside Client_GetInventoryContent
// (sub_1450EC200) at 0x1450EC4C9 -> return RVA 0x50EC4CE. This function is freight-only; the local
// inventory terminal never calls it. That makes it the one reliable discriminator between the two
// UIs that otherwise share the same SInventoryId (Location:1105811199).
constexpr uintptr_t kFreightCtorRetRva = 0x50EC4CE;

// Step 7 (v15, 2026-12-10): the freight-elevator kiosk panel. Two independent patches; both are
// narrow (one call site / one function entry) and neither touches the Location ctor.
//
// 7a. Content kick (SCO_ELEV_SKIP). The kiosk panel only fills once the provider's state leaves 2,
//     and the ONLY mover of that state is sub_145150390 -- the handler of
//     SCEvtNotify_Client_OnFreightElevatorKioskRequestResponseUpdated. That event is raised by
//     Client_OnAuthorityResponseChanged (sub_1450BCF40) when the serialized variable
//     FreightElevatorKiosk.authorityrequestResponse changes, and only the authority side
//     (sub_14514FCB0) writes it, in answer to a clientRequest that Client_SendRequest produces.
//     Opening a kiosk does not send a request, so offline the event never exists and the panel
//     spins forever with provider+0x12C0 == 2.
//     Fix: remember the provider when a kiosk opens and let the tick call sub_145150390(provider)
//     once. That is the engine's own "no pending request" branch: state = 3 -> sub_1450EBC40, a
//     purely local chain (local wallet -> task system -> AsyncFillMissionItems -> state 5 ->
//     Client_GetInventoryContent). We write no state ourselves; the function re-checks everything
//     (CheckClientOnly, state >= 2, requestId == 0, +0x1470 == 0) and decides.
//
// 7b. Panel data source -> ghost (SCO_ELEV_GHOST). Client_GetInventoryContent builds the id it
//     queries at 0x1450ECE52:  call sub_1403D5470  ; (provider+8 = kiosk entity handle, &reqId)
//     sub_1403D5470 is entity->vtbl[1](&reqId): a 24B SInventoryId {owner@+0, type@+8, loc@+0x10}
//     whose owner is the kiosk entity itself, which carries no usable item table offline.
//     Fix: replace that one E8 rel32 call with a call to our wrapper, which calls the same function
//     and then rewrites reqId's owner to ghostId. Patching the call site keeps the return address
//     (0x1450ECE57) and the stack frame identical, so nothing is relocated -- unlike a prologue
//     detour this cannot disturb the rbp/rsp-relative code in the middle of a 0x1F2C-byte function.
//     Safety: no-op while ghostId == 0 (ghost not spawned yet), and it only rewrites when owner is
//     exactly the kiosk entity id that was passed in. The site is reached only from the panel, i.e.
//     only when the player opens the kiosk UI -- by then the tick has long since spawned the ghost.
//     Note (2026-12-10 17:40 analysis): the Location ctor at 0x1450EC4C9 (return RVA 0x50EC4CE) only
//     produces the CACHE COMPARISON key, it is not the id that gets queried -- so adding it to the
//     Step 6 whitelist would not have changed what the panel reads.
constexpr uintptr_t kElevIdCallRva     = 0x50ECE52;   // call sub_1403D5470 in Client_GetInventoryContent
constexpr uintptr_t kEntInvIdRva       = 0x3D5470;    // sub_1403D5470: entity->vtbl[1] -> SInventoryId
constexpr uintptr_t kOpenKioskRva      = 0x5153810;   // sub_145153810 SCEvtNotify_OnKioskInteractionOpen
constexpr uintptr_t kContentKickRva    = 0x5150390;   // sub_145150390 RequestResponseUpdated handler
constexpr uint8_t   kOpenKioskPrologue[5] = { 0x48, 0x89, 0x5C, 0x24, 0x10 };   // mov [rsp+10h],rbx
constexpr size_t    kProvStateOff      = 4800;        // +0x12C0 kiosk state (2 = opened, idle)
constexpr size_t    kProvRequestIdOff  = 5264;        // +0x1490 pending request id (0 = none)

// ===== bad-state recovery (1210-1715/1735/1740, VERIFY BRANCH fix) ==============================
// The kiosk used to refuse every interaction: the cVar below defaults to 2 (aggressive), the kiosk
// enters Authority_BadStateRecovery and kicks the player out. That is why Step 7a/7b never ran.
// Both CE patches from the 17:15 run are now permanent:
//   * dword_149CFBD70 (cVar g_freight_elevator.badStateRecoveryBehavior)  2 -> 0
//   * *(BYTE*)(provider + 5616)  (the provider's "recovering" flag)       1 -> 0
// Doing only the cVar is NOT enough: a kiosk already locked in recovery stays locked.
// Switch SCO_ELEV_BADSTATE=0 restores the old behaviour.
constexpr uintptr_t kBadStateCVarRva   = 0x9CFBD70;   // dword_149CFBD70
constexpr size_t    kProvRecoveringOff = 5616;        // +0x15F0 provider recovering flag

// ===== Step 9 (v19): restore the stow request's player EntityId before FillStowRequest reads it ====
// The panel's two FillStowRequest calls in Client_GetInventoryContent (0x1450EDE32 / 0x1450EDF3D)
// read [arg4+0x18] = provider+0x12E0 as the player EntityId; when it is 0 the engine logs
// "Unable to retrieve player EntityPtr" and the cargo cannot be picked up / the lift will not move.
// In the v18 kiosk-open path OnLostToken (sub_1451A8730) clears +0x12E0 (and +0x12B8) while the
// token is being released; provider+0x1268 still holds the player id and OnLostToken never writes
// it. Game.log timing: OnGrantedToken's "not currently recovering" fires ~5 s BEFORE the panel's
// FillStowRequest failures, so the clear is already done when the panel reads the slot.
// We detour Client_GetInventoryContent at its ENTRY (5 whole bytes, no RIP-relative, no branch) and
// restore that one qword before forwarding -- both call sites, and only those calls, see the id.
// No authority/token state, no callback, no request queue is touched. Switch: SCO_ELEV_STOWID=0.
constexpr uintptr_t kGetInvContentRva    = 0x50EC200;  // sub_1450EC200 Client_GetInventoryContent
constexpr uint8_t   kGetInvContentPrologue[5] = { 0x48, 0x89, 0x4C, 0x24, 0x08 }; // mov [rsp+8],rcx
constexpr size_t    kProvStowEntityOff   = 4832;       // +0x12E0 FillStowRequest's player EntityId
constexpr size_t    kProvOwnerBackupOff  = 4712;       // +0x1268 stable copy of the player EntityId

constexpr size_t    kInvIdOwnerOff     = 0;           // SInventoryId +0 = ownerId qword
constexpr size_t    kInvIdTypeOff      = 8;           // +8 = type dword (3 = Location, no owning entity)
constexpr size_t    kInvIdLocOff       = 0x10;        // +0x10 = locationId

// ===== Step 8 (v16): local snapshot take for the kiosk panel ==================================
// The panel's transfer request (src id + dst id + the selected entity ids) reaches Branch B of
// sub_1451D7140, which hands it to the inventory manager's vtable slot 13 -- the PERSISTENCE
// transfer. Offline that produces a CFuture that never completes, so a take does nothing at all.
// We do not replace it: we let it run (identical to today's behaviour, no new risk), then move the
// whole selection in ONE batch with the engine's own local snapshot primitives.
//
// Why one batch and not one call per item: sub_1443AA900 is the engine's native multi-item form
// (its only caller hands it the whole transfer at once), it is all-or-nothing, and it has no
// batch-only finalisation step (the loop is followed by a free and `return 1`), so a batch matches
// the engine's own MoveItemsBetweenSnapshotInventory semantics. Per-item would be safe too
// (sub_1403B2450 is reentrant: qword_149E54F5C is the shared CryString empty singleton, not a
// scratch buffer) but it would turn one transfer into N all-or-nothing transfers, leaving a
// half-moved container when item k is bad. Kept behind SCO_ELEV_TAKE_ONE=1 as a diagnostic only.
// See analysis/plan/assist/1210-1845-搬运内核sub_1443AA900专档.md.
constexpr uintptr_t kTakeCallRva       = 0x51D7E73;   // call qword ptr [rbp+2D8h] in sub_1451D7140
// The destination container is NOT obtained from sub_143753870. That function is (out)-ONLY: its
// second argument is dead, and it always returns the LOCAL PLAYER's InventoryContainerComponent
// (qword_149E68B88->vtbl[288] is the player entity; then vtbl[912]("InventoryContainerComponent")).
// Using it for both ids made src == dst == the player container -- v16 read the wrong table and
// moved nothing.
//
// Where the engine actually points a freight-elevator retrieve:
//   sub_14520D720 = CEntityComponentFreightElevatorUIProvider::RmAuthorityRequestRetrieveItems
// builds the 96B request that sub_1451D7140 consumes:
//   req+0x00 (24B) = the SInventoryId handed in                  -> SOURCE
//   req+0x18 (24B) = sub_1403D5470(platformEntity + 8)            -> DESTINATION
//   req+0x30       = vector<EntityId>  (selected items)
//   req+0x48       = vector<CryString> (parallel names)
// and the platform entity comes from provider+0x13C0 (m_pPlatform, EntityId; the failure strings
// are "Cannot retrieve items to Freight elevator due to m_pPlatform being nullptr" and "Platform
// returned invalid IInventoryContainerCompoenentPtr"). So dst.ownerId is the PLATFORM ENTITY id,
// resolved the ordinary way -- the same two calls sub_143753870 makes internally, minus the
// hard-coded player:
//   handle = qword_149E68B88->vtbl[296](&handle, entityId)     (0x9E68B88, slot 296)
//   comp   = (handle & mask)->vtbl[912](&out, &typeIdx("InventoryContainerComponent"))
// which is exactly EntityComponent(entityFromId(id), "InventoryContainerComponent").
// A type-3 (Location) id has no owning entity, so vtbl[296] yields nothing: that case must be
// reported and skipped, never silently downgraded to the player container.
constexpr uintptr_t kEntityRegRva      = 0x9E68B88;   // qword_149E68B88: the entity registry
constexpr size_t    kResolveEntitySlot = 296;         // registry vtbl+296: EntityId -> entity handle
constexpr uintptr_t kSnapLookupRva     = 0x3CC390;    // sub_1403CC390: (out, map, itemId) -> 80B entry
constexpr uintptr_t kSnapStowRva       = 0x43AA900;   // sub_1443AA900: (dstComp, vector<80B>) -> bool
constexpr uintptr_t kSnapEraseRva      = 0x3FD040;    // sub_1403FD040: (map, counters, entityId)
constexpr uintptr_t kSnapMapGetRva     = 0x40E4E0;    // sub_14040E4E0: lazy get of a container holder
constexpr uint8_t   kTakeCallExpect[6] = { 0xFF, 0x95, 0xD8, 0x02, 0x00, 0x00 };

constexpr size_t    kCompMapOff        = 232;         // CInventoryContainerComponent +0xE8 snapshot map
constexpr size_t    kCompCntOff        = 160;         // +0xA0 counters (mass at +8)
constexpr size_t    kEntrySize         = 80;          // one snapshot table entry
constexpr size_t    kEntryIdOff        = 0;           // entry +0 = item EntityId
constexpr size_t    kEntryClassOff     = 0x10;        // entry +0x10 = 16B EntityClassGUID
constexpr size_t    kEntryQtyOff       = 0x28;        // entry +0x28 = quantity (dword)
constexpr size_t    kEntryMassOff      = 0x38;        // entry +0x38 = unit mass
constexpr size_t    kCompMassOff       = 176;         // +0xB0 current total mass (== counters+8)
constexpr size_t    kReqItemVecOff     = 0x30;        // request +0x30 = vector<EntityId> (8B stride)
constexpr size_t    kMaxTakeItems      = 512;         // sanity bound on one transfer request

constexpr uint32_t kDefaultLoc   = 1105811199u;   // Orison, last resort only: SCO_GHOST_LOC pins one
constexpr double   kDefaultDepth = 30.0;          // metres below the player (zone-local z); 100 m streamed out

bool       g_enabled  = true;
bool       g_noTypeChk = true;                    // bypass ProcessStoreItem type-check (offline)
bool       g_gate      = false;                   // swallow the pre-spawn send (OFF: it wedges the queue)
bool       g_refresh   = true;                    // live-location retarget via ShowLocationInventory
bool       g_ctorScope = true;                    // v14: rewrite ownerId for item queries only
bool       g_elevSkip  = true;                    // v15: kick the kiosk panel's content request
bool       g_elevGhost = true;                    // v15: point the panel's query id at the ghost
bool       g_elevTake  = true;                    // v16: local snapshot take for the panel selection
bool       g_elevTakeOne = false;                 // v16: diagnostic fallback, one item per call
bool       g_elevBadState = true;                 // v18: clear the kiosk's bad-state recovery lock
bool       g_fixStowId   = true;                   // v19: restore +0x12E0 from +0x1268 on panel read
uint32_t   g_loc      = kDefaultLoc;
bool       g_locPinned = false;                   // SCO_GHOST_LOC was given: never override it
double     g_depth    = kDefaultDepth;
bool       g_installed = false;
uintptr_t  g_base      = 0;                       // game image base, set by InstallGhostContainer
LocCtorFn  g_origCtor = nullptr;
ShowLocFn  g_origShowLoc = nullptr;

using ReqInvFn = double(__fastcall*)(uintptr_t, uintptr_t, int, int, uintptr_t,
                                    uintptr_t, int, uintptr_t, uintptr_t, char);
ReqInvFn   g_origReqInv = nullptr;

// Step 7. sub_1403D5470 is NOT detoured (thousands of callers); we call it by address from the
// single patched call site. sub_145153810 gets a normal entry detour (5 whole bytes, no
// RIP-relative operand) only to learn which provider just opened.
using EntInvIdFn  = uintptr_t(__fastcall*)(uintptr_t handlePtr, uintptr_t out);
using OpenKioskFn = void(__fastcall*)(uintptr_t provider, uintptr_t a2);
using KickFn      = char(__fastcall*)(uintptr_t provider);
using GetInvContentFn = void(__fastcall*)(uintptr_t provider);
EntInvIdFn       g_entInvId       = nullptr;
OpenKioskFn      g_origOpenKiosk  = nullptr;
KickFn           g_contentKick    = nullptr;
GetInvContentFn  g_origGetInvContent = nullptr;

// Step 8. All four are called by address (none of them is detoured); the only thing we replace is
// the single 6-byte indirect call at the kiosk transfer site. There is deliberately no
// "resolveSInventoryId" entry here: the engine has no such general resolver in reach, and the one
// that looks like it (sub_143753870) is (out)-only and always answers with the player's container.
// See the kEntityRegRva block above for the two calls we use instead.
using SnapLookupFn = uintptr_t(__fastcall*)(uintptr_t* out, uintptr_t map, uint64_t itemId);
using SnapStowFn   = bool(__fastcall*)(uintptr_t dstComp, void* vec3);
using SnapEraseFn  = void(__fastcall*)(uintptr_t map, uintptr_t counters, uint64_t entityId);
using SnapMapGetFn = uintptr_t(__fastcall*)(uintptr_t holder);
SnapLookupFn g_snapLookup = nullptr;
SnapStowFn   g_snapStow   = nullptr;
SnapEraseFn  g_snapErase  = nullptr;
SnapMapGetFn g_snapMapGet = nullptr;

// An eastl/std vector's three pointers, as the engine lays it out (begin/end/cap).
struct Vec3 {
    void* begin;
    void* end;
    void* cap;
};

// Provider whose panel needs its content request kicked; 0 = nothing pending. Written by the open
// detour, consumed by the tick. Both run on the game thread; the exchange keeps it atomic anyway.
volatile LONG64 g_kickProvider = 0;

// The locationId the engine is currently showing, captured live in Hook_ShowLocationInventory.
// The ctor hook retargets its ownerId to ghostId only for THIS location, which makes the retarget
// generic (any Location the player opens) instead of hard-wired to Orison. 0 = no UI open yet:
// GhostContainerLocation() then answers with the player's own CSCPlayerState+0xC0 (or SCO_GHOST_LOC
// when pinned) so the pre-UI world is keyed by where the player really stands.
volatile LONG g_activeLoc = 0;

// ghostId is written on the game thread (tick) and read on whichever thread builds an inventory
// config; publish it atomically and keep it 0 until the entity is really spawned.
volatile LONG64 g_ghostId = 0;
volatile DWORD  g_lastSpawnTick = 0;   // when the ghost was (re)spawned: grace before re-spawning

// Bumped by the ctor hook every time it really writes ghostId. Used only as a read-only signal in
// the UI hook log ("was the cache already refreshed when this UI opened?") - no replay/ACK loop.
volatile LONG g_ctorSwaps = 0;
volatile LONG g_swapsAtSpawn = 0;      // g_ctorSwaps when the ghost was spawned (log baseline)

// v13 cache-flag maintenance: a node whose +348 we cleared at g_clearTick, waiting for the engine
// to write ghostId into its +0x20; the tick then writes +348 back to 1. All game-thread only.
uintptr_t      g_pendingNode = 0;
uint32_t       g_pendingLoc  = 0;
DWORD          g_clearTick   = 0;
volatile LONG  g_flagRestores = 0;      // diagnostics: how many times we wrote +348 back to 1
volatile LONG  g_uiInvalidate = 0;      // a replay landed: force one cache miss on the next UI open
volatile LONG  g_stowIdFixups = 0;      // v19 diagnostics: how many times we restored +0x12E0

uint64_t GhostId() { return static_cast<uint64_t>(InterlockedCompareExchange64(&g_ghostId, 0, 0)); }

// Find the kind==2 (Location) cache node for `loc` in comp+736's red-black tree. The walk mirrors
// the engine (and the CE-verified traversal): header=comp+736, first=*header, then follow the
// node+25 selector to node+16 / node+8 until we come back to the header. Bounded to 64 nodes.
// Returns 0 if not found / anything looks invalid. Read-only; caller wraps in SEH.
uintptr_t FindCacheNode(uintptr_t comp, uint32_t loc) {
    if (!comp) return 0;
    const uintptr_t header = *reinterpret_cast<const uintptr_t*>(comp + kCacheTreeOff);
    if (!header || header == comp) return 0;
    uintptr_t n = *reinterpret_cast<const uintptr_t*>(header);
    for (unsigned i = 0; n && n != header && i < 64; ++i) {
        if (*reinterpret_cast<const int*>(n + kCacheKindOff) == 2 &&
            *reinterpret_cast<const uint32_t*>(n + kCacheLocOff) == loc)
            return n;
        const uint8_t sel = *reinterpret_cast<const uint8_t*>(n + kCacheRedOff);
        const uintptr_t next = *reinterpret_cast<const uintptr_t*>(n + (sel ? kCacheRightOff : kCacheLeftOff));
        if (!next) return 0;
        n = next;
    }
    return 0;
}

void ReadOptions() {
    char buf[64] = {};
    if (GetEnvironmentVariableA("SCO_GHOST_CONTAINER", buf, sizeof(buf)) > 0)
        g_enabled = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_DEPTH", buf, sizeof(buf)) > 0) {
        const double d = atof(buf);
        if (d > 0 && d <= 1000) g_depth = d;
    }
    buf[0] = 0;
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_LOC", buf, sizeof(buf)) > 0) {
        const unsigned long v = strtoul(buf, nullptr, 10);
        if (v) { g_loc = static_cast<uint32_t>(v); g_locPinned = true; }
    }
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_NO_TYPECHECK", buf, sizeof(buf)) > 0)
        g_noTypeChk = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_GATE", buf, sizeof(buf)) > 0)
        g_gate = (_stricmp(buf, "1") != 0 && _stricmp(buf, "on") != 0) ? false : true;
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_REFRESH", buf, sizeof(buf)) > 0)
        g_refresh = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_CTOR_SCOPE", buf, sizeof(buf)) > 0)
        g_ctorScope = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_SKIP", buf, sizeof(buf)) > 0)
        g_elevSkip = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_GHOST", buf, sizeof(buf)) > 0)
        g_elevGhost = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_TAKE", buf, sizeof(buf)) > 0)
        g_elevTake = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_TAKE_ONE", buf, sizeof(buf)) > 0)
        g_elevTakeOne = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_BADSTATE", buf, sizeof(buf)) > 0)
        g_elevBadState = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_ELEV_STOWID", buf, sizeof(buf)) > 0)
        g_fixStowId = (_stricmp(buf, "0") != 0 && _stricmp(buf, "off") != 0);
}

// Is the E8 rel32 at `at` a call to `fn`? Used at install time to prove the two whitelisted query
// call sites still exist and still reach the Location ctor before trusting their RVAs.
bool CallTargetsCtor(uintptr_t at, uintptr_t fn) {
    if (*reinterpret_cast<const uint8_t*>(at) != 0xE8) return false;
    const int32_t rel = *reinterpret_cast<const int32_t*>(at + 1);
    return static_cast<uintptr_t>(static_cast<int64_t>(at) + 5 + rel) == fn;
}

uintptr_t __fastcall Hook_LocationCtor(uintptr_t out, uint64_t owner, uint32_t loc) {
    const uintptr_t r = g_origCtor(out, owner, loc);   // +16=loc, +0=owner, +8=3
    const uint64_t ghost = GhostId();
    if (out && ghost) {
        // Follow the live location the engine opened (Step 4); before any UI open, follow the
        // player's own location. This is a pure scalar comparison + one 8-byte write into the
        // engine's own freshly-built config -- no copied struct, no callback, no deferred work.
        const uint32_t want = GhostContainerLocation();
        if (loc == want) {
            // Step 6: only the Location-inventory query entry points may be redirected. Everything
            // else (notably ATC's ship stow, which builds its own SInventoryId through this ctor)
            // must keep ownerId = playerGEID, otherwise the engine rejects the stow and the ship is
            // never stored. Skip = plain passthrough of the original config.
            uintptr_t rva = 0;
            if (g_ctorScope && g_base) {
                rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
                if (rva != kQueryRetRvaA && rva != kQueryRetRvaB && rva != kFreightCtorRetRva) {
                    static volatile LONG skipped = 0;
                    if (InterlockedIncrement(&skipped) <= 8)
                        Log("[ghost] ctor skip: caller rva=0x%llX is not an inventory query, owner kept (loc=%u)",
                            static_cast<unsigned long long>(rva), loc);
                    return r;
                }
            }
            // Every whitelisted inventory-query call site -- the local terminal's generic
            // RequestLocationInventory (kQueryRetRvaA/B) and the freight elevator's
            // Client_GetInventoryContent (kFreightCtorRetRva) -- resolves to the same ghost1.
            *reinterpret_cast<uint64_t*>(out) = ghost;   // ownerId -> ghost entityId
            InterlockedIncrement(&g_ctorSwaps);
            static volatile LONG replaced = 0;
            if (InterlockedIncrement(&replaced) <= 16)
                Log("[ghost] ctor loc=%u owner=0x%llx rva=0x%llX -> ghost1=0x%llx out=0x%p",
                    loc, static_cast<unsigned long long>(owner), static_cast<unsigned long long>(rva),
                    static_cast<unsigned long long>(ghost), reinterpret_cast<void*>(out));
        }
    }
    return r;
}

// Record the engine's live locationId whenever it opens a Location inventory, then forward all
// four original arguments untouched. We do NOT call RequestInventoryData ourselves: the engine's
// own "not cached" branch does that with live stack params and builds its own callback, which is
// exactly why this path refreshes reliably while the v10/v11 replays faulted/crashed.
void __fastcall Hook_ShowLocationInventory(uintptr_t self, uint32_t loc, char a3, uintptr_t container) {
    if (self && loc) {
        InterlockedExchange(&g_activeLoc, static_cast<LONG>(loc));
        const uint64_t ghost = GhostId();
        if (ghost) {
            // The +0x736 tree cache is the LOCAL inventory terminal's path (ghost1). The freight
            // elevator uses its OWN provider-private cache (provider+0x190), so it never touches
            // this node.
            // v13: maintain the engine's cached flag so the UI shows the ghost container's items.
            // CE-verified: QueryInventory writes ghostId into node+0x20 but leaves node+348==0, so
            // every UI open re-queries and shows an empty snapshot. One-byte writes only; no request
            // object, callback, r15 or control flow touched -> cannot fault/crash like v10/v11.
            __try {
                const uintptr_t node = FindCacheNode(self, loc);
                if (node) {
                    uint8_t* const flag  = reinterpret_cast<uint8_t*>(node + kCacheFlagOff);
                    const uint64_t owner = *reinterpret_cast<const uint64_t*>(node + kCacheOwnerOff);
                    const bool reload = InterlockedCompareExchange(&g_uiInvalidate, 0, 0) != 0;
                    if (reload) {
                        // A persistence replay put the rows into the 80B table through the component's
                        // own StowItem, which raises no inventory notification. The node already holds
                        // ghostId with the cached flag set, so without this the open would serve the
                        // pre-replay (empty) snapshot. Clear the flag once and let the engine's own
                        // not-cached branch re-query; the tick writes +348 back to 1 afterwards.
                        if (*flag == 1) *flag = 0;
                        g_pendingNode = node;
                        g_pendingLoc  = loc;
                        g_clearTick   = GetTickCount();
                        InterlockedExchange(&g_uiInvalidate, 0);
                        Log("[ghost] cache flag CLEARED (replay): loc=%u owner=0x%llx node=0x%p",
                            loc, static_cast<unsigned long long>(owner), reinterpret_cast<void*>(node));
                    } else if (owner != ghost && *flag == 1) {
                        // Cache holds a stale owner: clear flag -> engine's OWN not-cached branch
                        // re-queries with live params + its own callback; ctor writes the target id.
                        *flag = 0;
                        g_pendingNode = node;
                        g_pendingLoc  = loc;
                        g_clearTick   = GetTickCount();
                        static volatile LONG cleared = 0;
                        if (InterlockedIncrement(&cleared) <= 8)
                            Log("[ghost] cache flag CLEARED: loc=%u owner=0x%llx != ghost=0x%llx node=0x%p",
                                loc, static_cast<unsigned long long>(owner),
                                static_cast<unsigned long long>(ghost), reinterpret_cast<void*>(node));
                    } else if (owner == ghost && *flag == 0) {
                        // Ghost id already in cache but flag stuck at 0 -> restore immediately so
                        // this very UI open takes the cached branch and shows the stowed items.
                        *flag = 1;
                        g_pendingNode = 0;
                        if (InterlockedIncrement(&g_flagRestores) <= 8)
                            Log("[ghost] cache flag RESTORED (inline): loc=%u owner=ghost node=0x%p",
                                loc, reinterpret_cast<void*>(node));
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Log("[!] ghost: cache flag probe faulted (ignored)");
            }
            static volatile LONG shown = 0;
            if (InterlockedIncrement(&shown) <= 8) {
                const LONG swaps = InterlockedCompareExchange(&g_ctorSwaps, 0, 0);
                const LONG base  = InterlockedCompareExchange(&g_swapsAtSpawn, 0, 0);
                Log("[ghost] UI open: loc=%u -> active; ctor swaps=%ld (spawn baseline %ld, %s)",
                    loc, swaps, base, swaps == base ? "not yet refreshed" : "already refreshed");
            }
        }
    }
    g_origShowLoc(self, loc, a3, container);
}

// Gate the inventory-data send. Before the ghost exists, an Orison Location request would carry
// playerGEID and the engine would cache it as that Location's inventory id; swallowing the send
// keeps the cache empty until the ghost is spawned, after which the ctor hook supplies the real id.
double __fastcall Hook_RequestInventory(uintptr_t a1, uintptr_t inv, int a3, int a4,
                                        uintptr_t a5, uintptr_t a6, int a7, uintptr_t a8,
                                        uintptr_t a9, char a10) {
    if (inv && GhostId() == 0) {
        const uint32_t type = *reinterpret_cast<const uint32_t*>(inv + 8);   // 3 = Location
        const uint32_t loc  = *reinterpret_cast<const uint32_t*>(inv + 0x10); // locationId
        if (type == 3 && loc == GhostContainerLocation()) {
            static volatile LONG blocked = 0;
            if (InterlockedIncrement(&blocked) <= 8)
                Log("[ghost] HOLD inventory send until ghost spawn: loc=%u type=%u", loc, type);
            return 0.0;   // swallow: no packet sent, no id cached
        }
    }
    return g_origReqInv(a1, inv, a3, a4, a5, a6, a7, a8, a9, a10);
}

// Step 7b: replacement for the single `call sub_1403D5470` at 0x1450ECE52, inside
// Client_GetInventoryContent. Same signature, same return address, so the caller's frame and every
// subsequent instruction are untouched. Only the 24B SInventoryId just built is edited, and only
// when it is the kiosk entity's own id and a ghost exists.
uintptr_t __fastcall Hook_ElevatorInventoryId(uintptr_t handlePtr, uintptr_t out) {
    const uintptr_t r = g_entInvId(handlePtr, out);
    const uint64_t ghost = GhostId();
    if (!out || !ghost) return r;
    __try {
        const uint64_t handle = *reinterpret_cast<const uint64_t*>(handlePtr);
        uint64_t* const owner = reinterpret_cast<uint64_t*>(out + kInvIdOwnerOff);
        const uint64_t kiosk = handle & 0xFFFFFFFFFFFFull;
        if (kiosk && *owner == kiosk) {
            *owner = ghost;
            static volatile LONG swapped = 0;
            if (InterlockedIncrement(&swapped) <= 8)
                Log("[ghost] elevator panel id: owner 0x%llx -> ghost1=0x%llx (type=%u loc=%u)",
                    static_cast<unsigned long long>(kiosk),
                    static_cast<unsigned long long>(ghost),
                    *reinterpret_cast<const unsigned*>(out + 8),
                    *reinterpret_cast<const unsigned*>(out + 0x10));
        } else {
            // Diagnostic only: proves the SInventoryId layout (+0 owner) on the first calls. If the
            // owner is not the kiosk id the layout assumption is wrong and nothing is rewritten.
            static volatile LONG dumped = 0;
            if (InterlockedIncrement(&dumped) <= 4)
                Log("[ghost] elevator panel id: owner 0x%llx != kiosk 0x%llx (type=%u loc=%u) - left as is",
                    static_cast<unsigned long long>(*owner), static_cast<unsigned long long>(kiosk),
                    *reinterpret_cast<const unsigned*>(out + 8),
                    *reinterpret_cast<const unsigned*>(out + 0x10));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] ghost: elevator panel id rewrite faulted (ignored)");
    }
    return r;
}

// Step 7a: note which provider just opened. The kick itself is deferred to the tick so it never
// runs inside the kiosk-open event dispatch.
void __fastcall Hook_OpenKiosk(uintptr_t provider, uintptr_t a2) {
    g_origOpenKiosk(provider, a2);
    if (!provider) return;
    // VERIFY BRANCH: break the bad-state recovery lock BEFORE anything else. Without this the
    // player is kicked out of the kiosk and neither the content kick nor the ghost id rewrite runs.
    if (g_elevBadState && g_base) {
        __try {
            volatile DWORD* cv = reinterpret_cast<volatile DWORD*>(g_base + kBadStateCVarRva);
            if (*cv != 0) {
                Log("[ghost] elevator badState: cVar 149CFBD70 %u -> 0", *cv);
                *cv = 0;
            }
            volatile BYTE* rec = reinterpret_cast<volatile BYTE*>(provider + kProvRecoveringOff);
            if (*rec != 0) {
                Log("[ghost] elevator badState: provider %p recovering %u -> 0",
                    reinterpret_cast<void*>(provider), *rec);
                *rec = 0;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] ghost: elevator badState clear faulted (ignored)");
        }
    }
    // v20: the request the kiosk left behind never got an answer, so its server-state update and
    // response echo are still set. The handler replays them on open and parks the panel in state 10
    // (empty panel, grey buttons). Clear them first -- then the content kick below takes the
    // no-request branch and fills the panel again. Independent of SCO_ELEV_SKIP.
    ElevatorChainOnKioskOpen(provider);
    if (!g_elevSkip || !g_contentKick) return;
    __try {
        const unsigned opened = *reinterpret_cast<const unsigned*>(provider + kProvStateOff);
        if (opened == 2 || opened == 10) {
            InterlockedExchange64(&g_kickProvider, static_cast<LONG64>(provider));
            static volatile LONG queued = 0;
            if (InterlockedIncrement(&queued) <= 8)
                Log("[ghost] elevator kiosk opened (provider 0x%llx state=%u): content kick queued",
                    static_cast<unsigned long long>(provider), opened);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] ghost: kiosk-open probe faulted (ignored)");
    }
}

// Step 9 (v19): restore the player EntityId that OnLostToken clears from provider+0x12E0, before
// the two FillStowRequest calls inside the original can read it. This runs at the ENTRY of
// Client_GetInventoryContent: the sole argument (rcx) IS the provider, so no register/stack
// reconstruction is needed and the original is forwarded unchanged. Single 8-byte write under
// SEH; the backup source +0x1268 is never cleared by OnLostToken. If both slots are 0 there is
// nothing to restore and we simply forward (degrades to today's behaviour, no new failure mode).
void __fastcall Hook_GetInventoryContent(uintptr_t provider) {
    if (provider) {
        __try {
            volatile uint64_t* const slot =
                reinterpret_cast<volatile uint64_t*>(provider + kProvStowEntityOff);
            if (*slot == 0) {
                const uint64_t backup =
                    *reinterpret_cast<const uint64_t*>(provider + kProvOwnerBackupOff);
                if (backup) {
                    *slot = backup;
                    if (InterlockedIncrement(&g_stowIdFixups) <= 8)
                        Log("[ghost] elevator stow id restored: provider 0x%llx +0x12E0 -> 0x%llx",
                            static_cast<unsigned long long>(provider),
                            static_cast<unsigned long long>(backup));
                } else {
                    Log("[ghost] elevator stow id: +0x1268 also 0, nothing to restore on 0x%llx",
                        static_cast<unsigned long long>(provider));
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] ghost: elevator stow id restore faulted (ignored)");
        }
    }
    g_origGetInvContent(provider);
}

// The live CInventoryContainerComponent that owns an SInventoryId, or 0. Two engine calls, the
// same pair sub_143753870 performs internally -- registry slot 296 (EntityId -> entity handle)
// then vtbl+912 ("InventoryContainerComponent") -- but keyed on the id we were given instead of
// the hard-coded local player. Returns 0 for a Location id (type 3), whose ownerId is a player
// GEID with no owning entity: that is a legitimate "not an entity container" answer, not a fault.
uintptr_t ContainerByEntityId(uint64_t entityId) {
    if (!entityId || !g_base) return 0;
    const uintptr_t reg = *reinterpret_cast<const uintptr_t*>(g_base + kEntityRegRva);
    if (!reg) return 0;
    uintptr_t handle = 0;
    __try {
        VCall<void>(reg, kResolveEntitySlot, &handle, entityId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    const uintptr_t entity = handle & kPtrMask;
    if (!entity) return 0;
    __try {
        return EntityComponent(entity, "InventoryContainerComponent");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Step 8 (v16): replacement for the single `call qword ptr [rbp+2D8h]` at 0x1451D7E73, i.e. Branch
// B of sub_1451D7140 (CEntityComponentFreightElevatorUIProvider::ProcessSingleTransferRequest) --
// the one that hands src id / dst id / the selected entity ids to the inventory manager's vtable
// slot 13. Same 9 arguments, same stack, same return address 0x1451D7E79, and that return value is
// dead (the next instruction overwrites rax), so nothing downstream can tell the difference.
//
// ORDER MATTERS. The engine's own transfer runs FIRST. If it ever completes, the source entries are
// gone from the snapshot table and the local pass below finds nothing -- a double move is therefore
// structurally impossible. Offline it never completes, which is exactly today's behaviour: we add
// no new failure mode, we only add a local pass afterwards.
uintptr_t __fastcall Hook_ElevatorTake(uintptr_t mgr, uintptr_t ctx,
                                       const uint8_t* srcId, const uint8_t* dstId,
                                       const Vec3* items, const Vec3* names,
                                       void* a7, void* a8, uintptr_t a9) {
    // v21: the kiosk's stow hands Branch B a dst Location owned by the REQUESTER (the player id
    // v19 restores into provider+0x12E0). Offline that owner owns no entity, so the transfer is
    // routed into the persistence stub: the item leaves the platform grid ("Transferred: 1
    // entities") and never appears in the ghost. Rewrite that single id to the ghost BEFORE the
    // engine call, so the engine's own transfer resolves the ghost's real 80B table and the local
    // pass below sees the same destination. Only a type-3 Location with no owning entity container
    // at the location the ghost lives on is touched; every entity-owned id is left exactly as is.
    // v22: the take direction is the mirror image -- UnstowEntities builds its SOURCE the same way
    // (sub_145246020: sub_1406C3130(out, provider+0x13F0, provider+0x13F8)), so the same rewrite is
    // applied to srcId. Store and take stay one code path, exactly as the chain is one chain.
    if (g_elevTake) {
        __try {
            const uint64_t ghost = GhostId();
            const uint32_t want  = GhostContainerLocation();
            const uint8_t* ids[2] = { srcId, dstId };
            const char* who[2] = { "src", "dst" };
            for (int i = 0; i < 2 && ghost; ++i) {
                const uint8_t* id = ids[i];
                if (!id) continue;
                uint64_t* const owner = const_cast<uint64_t*>(
                    reinterpret_cast<const uint64_t*>(id + kInvIdOwnerOff));
                const uint32_t type  = *reinterpret_cast<const uint32_t*>(id + kInvIdTypeOff);
                const uint64_t loc   = *reinterpret_cast<const uint64_t*>(id + kInvIdLocOff);
                if (*owner == ghost || type != 3 || (want && loc != want)) continue;
                if (ContainerByEntityId(*owner)) continue;
                const uint64_t was = *owner;
                *owner = ghost;
                Log("[ghost] transfer: %s Location owner 0x%llx (type %u loc 0x%llx) owns no "
                    "container -> ghost 0x%llx",
                    who[i], static_cast<unsigned long long>(was), type,
                    static_cast<unsigned long long>(loc), static_cast<unsigned long long>(ghost));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] ghost: transfer id rewrite faulted (ignored)");
        }
    }

    // 1) forward to the manager's own slot 13. Recomputed from `mgr` instead of captured, because
    //    the original call goes through a stack slot this frame cannot reach.
    uintptr_t r = 0;
    if (mgr) {
        __try {
            using Slot13Fn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, const uint8_t*,
                                                    const uint8_t*, const Vec3*, const Vec3*,
                                                    void*, void*, uintptr_t);
            const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(mgr);
            Slot13Fn fn = vtbl ? *reinterpret_cast<Slot13Fn*>(vtbl + 104) : nullptr;
            if (fn) r = fn(mgr, ctx, srcId, dstId, items, names, a7, a8, a9);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] ghost: take forward faulted (ignored)");
        }
    }

    if (!g_elevTake || !srcId || !dstId || !items || !items->begin) return r;

    // 2) local snapshot move for the same selection. ONE batch by default: sub_1443AA900 is the
    //    engine's native multi-item form and is all-or-nothing, which is exactly what
    //    MoveItemsBetweenSnapshotInventory does. If the batch is refused we run a READ-ONLY probe
    //    that names the offending entries instead of moving a half-selection.
    //    SCO_ELEV_TAKE_ONE=1 switches to one call per item for diagnosis only.
    __try {
        const uint64_t srcOwner = *reinterpret_cast<const uint64_t*>(srcId + kInvIdOwnerOff);
        const uint64_t dstOwner = *reinterpret_cast<const uint64_t*>(dstId + kInvIdOwnerOff);
        const uint32_t srcType  = *reinterpret_cast<const uint32_t*>(srcId + kInvIdTypeOff);
        const uint32_t dstType  = *reinterpret_cast<const uint32_t*>(dstId + kInvIdTypeOff);
        const uint64_t dstLoc   = *reinterpret_cast<const uint64_t*>(dstId + kInvIdLocOff);
        const uintptr_t b = reinterpret_cast<uintptr_t>(items->begin);
        const uintptr_t e = reinterpret_cast<uintptr_t>(items->end);
        if (!srcOwner || !dstOwner || e <= b) return r;
        const size_t n = (e - b) / 8;
        if (n == 0 || n > kMaxTakeItems) return r;

        static volatile LONG seen = 0;
        const bool verbose = InterlockedIncrement(&seen) <= 6;
        if (verbose)
            Log("[ghost] take: req src {owner 0x%llx type %u} dst {owner 0x%llx type %u loc 0x%llx} "
                "items %u",
                static_cast<unsigned long long>(srcOwner), srcType,
                static_cast<unsigned long long>(dstOwner), dstType,
                static_cast<unsigned long long>(dstLoc), static_cast<unsigned>(n));

        // Destination = the elevator PLATFORM entity (req+0x18 owner). Source = whatever the panel
        // handed in; fall back to the ghost when that id owns no entity container (e.g. it is the
        // Location id the panel was opened on).
        const uintptr_t dstComp = ContainerByEntityId(dstOwner);
        uintptr_t srcComp = ContainerByEntityId(srcOwner);
        if (!srcComp) {
            const uint64_t ghost = GhostId();
            if (ghost && ghost != dstOwner) srcComp = ContainerByEntityId(ghost);
            if (verbose)
                Log("[ghost] take: src 0x%llx is not an entity container (type %u) - using ghost 0x%llx "
                    "-> 0x%llx",
                    static_cast<unsigned long long>(srcOwner), srcType,
                    static_cast<unsigned long long>(ghost),
                    static_cast<unsigned long long>(srcComp));
        }
        if (verbose)
            Log("[ghost] take: srcComp=0x%llx dstComp=0x%llx", static_cast<unsigned long long>(srcComp),
                static_cast<unsigned long long>(dstComp));
        if (!srcComp || !dstComp) {
            Log("[!] ghost: take: cannot resolve %s container (src 0x%llx -> 0x%llx, dst 0x%llx -> 0x%llx, "
                "types %u/%u) -- nothing moved",
                !dstComp ? "destination" : "source", static_cast<unsigned long long>(srcOwner),
                static_cast<unsigned long long>(srcComp), static_cast<unsigned long long>(dstOwner),
                static_cast<unsigned long long>(dstComp), srcType, dstType);
            return r;
        }
        if (srcComp == dstComp) {
            Log("[!] ghost: take: src and dst resolve to the same container 0x%llx -- refusing",
                static_cast<unsigned long long>(srcComp));
            return r;
        }

        const uintptr_t srcMap = g_snapMapGet(srcComp + kCompMapOff);
        const uintptr_t srcCnt = g_snapMapGet(srcComp + kCompCntOff);
        if (!srcMap) {
            Log("[!] ghost: take: source container 0x%llx has no snapshot table",
                static_cast<unsigned long long>(srcComp));
            return r;
        }
        const uintptr_t mapEnd = *reinterpret_cast<const uintptr_t*>(srcMap + 8);

        // Gather the selection into one contiguous 80B block. Entries that are no longer in the
        // source table are simply left out (the engine's own transfer may already have taken them).
        static uint8_t batch[kMaxTakeItems * kEntrySize];
        size_t picked = 0;
        int miss = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint64_t itemId = reinterpret_cast<const uint64_t*>(b)[i];
            uintptr_t entry = 0;
            g_snapLookup(&entry, srcMap, itemId);
            if (!entry || entry == mapEnd) {
                ++miss;
                if (verbose)
                    Log("[ghost] take: item 0x%llx not in source snapshot (miss)",
                        static_cast<unsigned long long>(itemId));
                continue;
            }
            memcpy(batch + picked * kEntrySize, reinterpret_cast<const void*>(entry), kEntrySize);
            ++picked;
        }
        if (picked == 0) {
            Log("[ghost] take: nothing to move (0 of %u found in source 0x%llx)",
                static_cast<unsigned>(n), static_cast<unsigned long long>(srcComp));
            return r;
        }

        // v24: RETRIEVE. The destination is the platform's cargo grid, and a grid entry without a
        // spawned entity is invisible, ungrabbable, and gets dumped as an orphan by
        // CSCLoadingPlatformManager::ValidateAndRepairCargoGrid on the next raise (Game.log:
        // "still has 0 entities stowed" right after "AsyncQueryEntities result was empty"). So for
        // this direction the local snapshot move is replaced by the engine's own attach: spawn the
        // cargo entity, AttachToOpenInventory(grid, entity, name) -- which inserts the entry itself
        // -- and only then erase the ghost row. A failure keeps the row, so nothing is lost.
        {
            const uint64_t ghostId = GhostId();
            if (ghostId && ElevatorTakeReady() && srcComp == ContainerByEntityId(ghostId)) {
                int queued = 0, kept = 0;
                for (size_t i = 0; i < picked; ++i) {
                    const uint8_t* const p = batch + i * kEntrySize;
                    // v28: the entity is not usable for ~108 ms after the spawn, so the tick
                    // performs the attach and erases the ghost row only once it succeeds.
                    if (ElevatorTakeSpawnAttach(dstComp, p, srcMap, srcCnt)) ++queued;
                    else ++kept;
                }
                Log("[ghost] take: spawn+queue %d / %u onto grid 0x%llx (kept %d, miss %d)",
                    queued, static_cast<unsigned>(picked),
                    static_cast<unsigned long long>(dstComp), kept, miss);
                return r;
            }
        }

        uint64_t addMass = 0;
        for (size_t i = 0; i < picked; ++i) {
            const uint8_t* const p = batch + i * kEntrySize;
            addMass += *reinterpret_cast<const uint64_t*>(p + kEntryMassOff) *
                       *reinterpret_cast<const uint32_t*>(p + kEntryQtyOff);
        }
        const uint64_t usedBefore = *reinterpret_cast<const uint64_t*>(dstComp + kCompMassOff);

        if (g_elevTakeOne) {
            // Diagnostic only: one all-or-nothing call per item.
            int moved = 0;
            for (size_t i = 0; i < picked; ++i) {
                uint8_t* const p = batch + i * kEntrySize;
                void* vec[3] = { p, p + kEntrySize, p + kEntrySize };
                const uint64_t id = *reinterpret_cast<const uint64_t*>(p + kEntryIdOff);
                if (g_snapStow(dstComp, vec)) {
                    g_snapErase(srcMap, srcCnt, id);
                    ++moved;
                    Log("[ghost] take(one): item 0x%llx moved", static_cast<unsigned long long>(id));
                } else {
                    Log("[ghost] take(one): item 0x%llx rejected", static_cast<unsigned long long>(id));
                }
            }
            Log("[ghost] take(one): moved %d / %u (miss %d)", moved, static_cast<unsigned>(n), miss);
            return r;
        }

        void* vec[3] = { batch, batch + picked * kEntrySize, batch + picked * kEntrySize };
        if (g_snapStow(dstComp, vec)) {
            // Erase by each ENTRY's own id (entry+0), which is what sub_1403FD040 matches -- not the
            // request's itemId, in case the two ever differ. The batch block is our own copy, so the
            // shifts inside sub_1403FD040 cannot invalidate what we iterate.
            for (size_t i = 0; i < picked; ++i)
                g_snapErase(srcMap, srcCnt,
                            *reinterpret_cast<const uint64_t*>(batch + i * kEntrySize + kEntryIdOff));
            Log("[ghost] take: moved %u / %u in one batch (miss %d) dst 0x%llx mass %llu -> %llu (+%llu)",
                static_cast<unsigned>(picked), static_cast<unsigned>(n), miss,
                static_cast<unsigned long long>(dstComp),
                static_cast<unsigned long long>(usedBefore),
                static_cast<unsigned long long>(usedBefore + addMass),
                static_cast<unsigned long long>(addMass));
        } else {
            // Read-only diagnosis: sub_1443AA900 refuses the whole batch when any entry's entity is
            // gone or the total exceeds the destination capacity. Name the dead ones; nothing moved.
            int dead = 0;
            for (size_t i = 0; i < picked; ++i) {
                const uint64_t id =
                    *reinterpret_cast<const uint64_t*>(batch + i * kEntrySize + kEntryIdOff);
                if (!EntityAlive(id)) {
                    ++dead;
                    Log("[ghost] take: batch probe: entry 0x%llx is NOT alive",
                        static_cast<unsigned long long>(id));
                }
            }
            Log("[!] ghost: take: batch rejected (picked %u, miss %d, dead %d) dst 0x%llx "
                "mass %llu +%llu -- nothing moved",
                static_cast<unsigned>(picked), miss, dead,
                static_cast<unsigned long long>(dstComp),
                static_cast<unsigned long long>(usedBefore),
                static_cast<unsigned long long>(addMass));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] ghost: take local pass faulted (ignored)");
    }
    return r;
}

} // namespace

uint64_t GhostContainerId() { return GhostId(); }

// Sell side: remove up to `want` matching items from the ghost's 80B snapshot table by class GUID.
// Uses the same engine primitives as the elevator take path (sub_1403FD040 erase + the component's
// snapshot holder), so the container counter and mass stay consistent with the engine's own view.
// Returns the number of entries actually erased. Never erases more than `want`. Game thread only.
int GhostConsumeByGuid(const uint8_t guid[16], int want) {
    if (!g_installed || !g_base || !g_snapMapGet || !g_snapErase || !guid || want <= 0) return 0;
    const uint64_t ghost = GhostId();
    if (!ghost) return 0;
    const uintptr_t comp = ContainerByEntityId(ghost);
    if (!comp) return 0;

    uintptr_t ctl = 0, cntCtl = 0, begin = 0, end = 0;
    __try {
        ctl    = g_snapMapGet(comp + kCompMapOff);
        cntCtl = g_snapMapGet(comp + kCompCntOff);
        if (!ctl) return 0;
        begin = *reinterpret_cast<const uintptr_t*>(ctl);
        end   = *reinterpret_cast<const uintptr_t*>(ctl + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (end < begin) return 0;

    // First pass: collect the ids of matching entries. Erasing while iterating would shift the
    // block, so the ids are snapshotted before any erase happens.
    uint64_t ids[512];
    int found = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(begin);
    __try {
        for (uintptr_t at = begin; at + kEntrySize <= end && found < static_cast<int>(std::size(ids));
             at += kEntrySize, p += kEntrySize) {
            if (memcmp(p + kEntryClassOff, guid, 16) != 0) continue;
            ids[found++] = *reinterpret_cast<const uint64_t*>(p + kEntryIdOff);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (!found) return 0;

    const int n = want < found ? want : found;
    int erased = 0;
    int i = 0;
    __try {
        for (; i < n; ++i) {
            g_snapErase(ctl, cntCtl, ids[i]);
            ++erased;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] ghost: sell: faulted erasing entry %d of %d (SEH 0x%08X)", i, n,
            static_cast<unsigned>(GetExceptionCode()));
    }
    if (erased)
        Log("[ghost] sell: erased %d of %d matching GUID entries (had %d)", erased, found, want);
    return erased;
}

// Contract-cargo side: is this exact item EntityId in the armory ghost's live 80B table? Read-only
// twin of ContainerEraseItem's scan: same offsets, same fresh component resolution, no erase. Used
// by contract delivery to require that the very entity the contract spawned really landed in the
// ghost, not merely that the player is near the drop-off. Game thread only.
bool GhostHasItem(uint64_t hostEntityId, uint64_t itemId) {
    if (!g_installed || !g_base || !g_snapMapGet || !hostEntityId || !itemId) return false;
    const uintptr_t comp = ContainerByEntityId(hostEntityId);
    if (!comp) return false;
    uintptr_t ctl = 0, begin = 0, end = 0;
    __try {
        ctl   = g_snapMapGet(comp + kCompMapOff);
        if (!ctl) return false;
        begin = *reinterpret_cast<const uintptr_t*>(ctl);
        end   = *reinterpret_cast<const uintptr_t*>(ctl + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (end < begin) return false;
    __try {
        for (uintptr_t at = begin; at + kEntrySize <= end; at += kEntrySize)
            if (*reinterpret_cast<const uint64_t*>(at + kEntryIdOff) == itemId) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

// Drop side: erase one entry, named by its snapshot item id, from ANY entity's 80B table -- the
// armory ghost, a ship, a backpack. Same two primitives GhostConsumeByGuid uses (the component's
// snapshot holder + sub_1403FD040), so the container counter and mass stay consistent with the
// engine's own view. The host must be resolved by id here: the drop hook knows which owner holds
// the item but not which component object is behind it. Game thread only.
bool ContainerEraseItem(uint64_t hostEntityId, uint64_t itemId) {
    if (!g_installed || !g_base || !g_snapMapGet || !g_snapErase || !hostEntityId || !itemId)
        return false;
    const uintptr_t comp = ContainerByEntityId(hostEntityId);
    if (!comp) {
        Log("[!] drop: host 0x%llx has no InventoryContainerComponent - nothing erased",
            static_cast<unsigned long long>(hostEntityId));
        return false;
    }

    uintptr_t ctl = 0, cntCtl = 0, begin = 0, end = 0;
    __try {
        ctl    = g_snapMapGet(comp + kCompMapOff);
        cntCtl = g_snapMapGet(comp + kCompCntOff);
        if (!ctl) return false;
        begin = *reinterpret_cast<const uintptr_t*>(ctl);
        end   = *reinterpret_cast<const uintptr_t*>(ctl + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (end < begin) return false;

    bool found = false;
    __try {
        for (uintptr_t at = begin; at + kEntrySize <= end; at += kEntrySize) {
            if (*reinterpret_cast<const uint64_t*>(at + kEntryIdOff) != itemId) continue;
            found = true;
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!found) {
        Log("[!] drop: 0x%llx is not in host 0x%llx's table - nothing erased",
            static_cast<unsigned long long>(itemId), static_cast<unsigned long long>(hostEntityId));
        return false;
    }

    __try {
        g_snapErase(ctl, cntCtl, itemId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] drop: faulted erasing 0x%llx from host 0x%llx (SEH 0x%08X)",
            static_cast<unsigned long long>(itemId), static_cast<unsigned long long>(hostEntityId),
            static_cast<unsigned>(GetExceptionCode()));
        return false;
    }
    return true;
}

uint32_t GhostContainerLocation() {
    const uint32_t active = static_cast<uint32_t>(InterlockedCompareExchange(&g_activeLoc, 0, 0));
    if (active) return active;
    // No Location inventory has been opened yet, so there is no shown location to follow. Ask the
    // player's own CSCPlayerState+0xC0 rather than answering with the built-in Orison constant:
    // the first open anywhere else must already target that location, not 1105811199.
    // SCO_GHOST_LOC still wins when it was set, since that is an explicit instruction.
    if (!g_locPinned) {
        uint32_t live = 0;
        if (GhostPersistLiveLocation(live) && live) return live;
    }
    return g_loc;
}

// Ask the local terminal's Location cache for one cache miss. A persistence replay that lands
// through the component's own StowItem writes the 80B table without raising the engine's inventory
// notification, so a node that already holds ghostId would serve the pre-replay snapshot forever.
// The next UI open then clears node+348 and the engine re-queries with its own path; the tick writes
// the flag back afterwards. Set from the persistence tick, consumed by the UI hook (game thread).
void GhostContainerInvalidateUiCache() {
    if (InterlockedExchange(&g_uiInvalidate, 1) != 1)
        Log("[ghost] UI cache invalidated: the next inventory open re-reads the ghost container");
}

// Read-only copy of the ghost's snapshot table for the persistence mirror. sub_14040E4E0 hands back
// the holder behind component+0xE8, whose three pointers are {begin, end, cap} -- the same layout
// the take path reads as "mapEnd" -- so the table is one contiguous block of 80-byte entries.
bool GhostSnapshotRead(std::vector<uint8_t>& out) {
    out.clear();
    if (!g_installed || !g_base || !g_snapMapGet) return false;
    const uint64_t ghost = GhostId();
    if (!ghost) return false;
    const uintptr_t comp = ContainerByEntityId(ghost);
    if (!comp) return false;

    uintptr_t begin = 0, end = 0;
    __try {
        const uintptr_t ctl = g_snapMapGet(comp + kCompMapOff);
        if (!ctl) return false;
        begin = *reinterpret_cast<const uintptr_t*>(ctl);
        end   = *reinterpret_cast<const uintptr_t*>(ctl + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (end < begin) return false;

    const size_t bytes = end - begin;
    if (bytes == 0) return true;   // a real, empty table (an unallocated vector has begin == end == 0)
    if (bytes % kEntrySize) {
        Log("[!] ghost: snapshot table is %zu bytes, not a multiple of %zu - mirror skipped",
            bytes, kEntrySize);
        return false;
    }
    constexpr size_t kMaxEntries = 4096;
    if (bytes / kEntrySize > kMaxEntries) {
        Log("[!] ghost: snapshot table holds %zu entries - mirror skipped", bytes / kEntrySize);
        return false;
    }

    out.resize(bytes);
    __try {
        memcpy(out.data(), reinterpret_cast<const void*>(begin), bytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out.clear();
        return false;
    }
    return true;
}

void InstallGhostContainer() {
    ReadOptions();
    if (!g_enabled) { Log("[ghost] disabled (SCO_GHOST_CONTAINER=0)"); return; }
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] ghost: no game image base"); return; }
    g_base = reinterpret_cast<uintptr_t>(base);
    uint8_t* target = base + kCtorRva;
    if (memcmp(target, kCtorPrologue, sizeof(kCtorPrologue)) != 0) {
        Log("[!] ghost: ctor prologue mismatch at 0x%p - not installed", static_cast<void*>(target));
        return;
    }
    // Step 6: prove the two whitelisted query call sites still exist and still reach this ctor before
    // trusting their RVAs. If either check fails, fall back to the legacy rewrite-everywhere behaviour
    // rather than guessing (the item UI keeps working; only the stow scoping is lost).
    if (g_ctorScope) {
        const uintptr_t ctor = reinterpret_cast<uintptr_t>(target);
        const uintptr_t callA = g_base + (kQueryRetRvaA - 5);
        const uintptr_t callB = g_base + (kQueryRetRvaB - 5);
        if (CallTargetsCtor(callA, ctor) && CallTargetsCtor(callB, ctor)) {
            Log("[+] ghost: ctor scope = inventory query only (call sites RVA 0x%llX, 0x%llX)",
                static_cast<unsigned long long>(kQueryRetRvaA - 5),
                static_cast<unsigned long long>(kQueryRetRvaB - 5));
        } else {
            g_ctorScope = false;
            Log("[!] ghost: query call-site check failed (0x%p/0x%p) - falling back to rewrite-everywhere",
                reinterpret_cast<void*>(callA), reinterpret_cast<void*>(callB));
        }
    } else {
        Log("[ghost] ctor scope OFF (SCO_GHOST_CTOR_SCOPE=0): every caller's ownerId is rewritten");
    }
    if (!HookFunction(target, sizeof(kCtorPrologue), reinterpret_cast<void*>(&Hook_LocationCtor),
                      reinterpret_cast<void**>(&g_origCtor))) {
        Log("[!] ghost: detour install failed at 0x%p", static_cast<void*>(target));
        return;
    }
    // Gate the inventory send so no playerGEID id gets cached before the ghost exists.
    // DEFAULT OFF: swallowing the send leaves the Inventory Mgmt request permanently pending
    // ("Pending [1]" in Game.log), which wedges the queue so no later QueryInventory can be queued
    // at all. The live-location retarget (Step 4) fixes the id on the engine's own next query.
    uint8_t* req = base + kReqInvRva;
    if (g_gate) {
        if (memcmp(req, kReqInvPrologue, sizeof(kReqInvPrologue)) == 0) {
            if (HookFunction(req, sizeof(kReqInvPrologue), reinterpret_cast<void*>(&Hook_RequestInventory),
                             reinterpret_cast<void**>(&g_origReqInv)))
                Log("[+] ghost: inventory-send gate installed at 0x%p (RVA 0x44F89A0)", static_cast<void*>(req));
            else
                Log("[!] ghost: inventory-send gate install failed");
        } else {
            Log("[!] ghost: inventory-send prologue mismatch at 0x%p - not installed", static_cast<void*>(req));
        }
    } else {
        Log("[ghost] inventory-send gate OFF: the first query completes normally, Step 4 fixes the id");
    }

    // Bypass ProcessStoreItem's anti-cheat type-check so any item can be stowed offline.
    if (g_noTypeChk) {
        uint8_t* tc = base + kTypeCheckRva;
        if (memcmp(tc, kJnzBefore, sizeof(kJnzBefore)) == 0) {
            DWORD old = 0;
            if (VirtualProtect(tc, sizeof(kJmpAfter), PAGE_EXECUTE_READWRITE, &old)) {
                memcpy(tc, kJmpAfter, sizeof(kJmpAfter));
                FlushInstructionCache(GetCurrentProcess(), tc, sizeof(kJmpAfter));
                VirtualProtect(tc, sizeof(kJmpAfter), old, &old);
                Log("[+] ghost: store type-check bypassed at 0x%p (RVA 0x44CF14B)", static_cast<void*>(tc));
            } else {
                Log("[!] ghost: type-check VirtualProtect failed (%lu)", GetLastError());
            }
        } else {
            Log("[!] ghost: type-check bytes mismatch at 0x%p - not patched", static_cast<void*>(tc));
        }
    }

    // Step 9 (v19): detour Client_GetInventoryContent's entry so the two FillStowRequest calls
    // inside it see the player EntityId that OnLostToken cleared from provider+0x12E0. The entry
    // prologue is 5 whole bytes (mov [rsp+8],rcx): no RIP-relative operand, no branch. The sole
    // arg (rcx) is the provider; the hook restores one qword from +0x1268 and forwards unchanged.
    if (g_fixStowId) {
        uint8_t* gic = base + kGetInvContentRva;
        if (memcmp(gic, kGetInvContentPrologue, sizeof(kGetInvContentPrologue)) == 0) {
            if (HookFunction(gic, sizeof(kGetInvContentPrologue),
                             reinterpret_cast<void*>(&Hook_GetInventoryContent),
                             reinterpret_cast<void**>(&g_origGetInvContent)))
                Log("[+] ghost: stow-id restore detour installed at 0x%p (RVA 0x50EC200)",
                    static_cast<void*>(gic));
            else
                Log("[!] ghost: stow-id restore detour install failed");
        } else {
            Log("[!] ghost: Client_GetInventoryContent prologue mismatch at 0x%p - stow id not restored",
                static_cast<void*>(gic));
        }
    } else {
        Log("[ghost] stow-id restore OFF (SCO_ELEV_STOWID=0)");
    }

    g_installed = true;

    // Step 7b: point the kiosk panel's inventory query at the ghost. Call-site patch, no detour
    // machinery: the 5 bytes are one E8 rel32, re-targeted through a 14-byte absolute-jump relay in
    // a cave near .text (the DLL itself can be out of rel32 reach). The return address stays
    // 0x1450ECE57 and the stack frame is untouched, so the surrounding 0x1F2C bytes are unaffected.
    if (g_elevGhost) {
        g_entInvId = reinterpret_cast<EntInvIdFn>(base + kEntInvIdRva);
        g_contentKick = reinterpret_cast<KickFn>(base + kContentKickRva);
        uint8_t* site = base + kElevIdCallRva;
        const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
        const uintptr_t callTarget = reinterpret_cast<uintptr_t>(site) + 5 +
                                     static_cast<uintptr_t>(static_cast<int64_t>(rel));
        uint8_t* relay = (*site == 0xE8 && callTarget == reinterpret_cast<uintptr_t>(base + kEntInvIdRva))
                             ? NearData(14) : nullptr;
        if (relay) {
            uint8_t jmp[14] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
            const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_ElevatorInventoryId);
            memcpy(jmp + 6, &fn, sizeof(fn));
            DWORD err = 0;
            const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                                        (reinterpret_cast<uintptr_t>(site) + 5));
            uint8_t patch[5] = { 0xE8 };
            memcpy(patch + 1, &newRel, sizeof(newRel));
            if (WriteCode(relay, jmp, sizeof(jmp), err) && WriteCode(site, patch, sizeof(patch), err))
                Log("[+] ghost: elevator panel id hook installed at 0x%p (RVA 0x50ECE52 -> relay 0x%p)",
                    static_cast<void*>(site), static_cast<void*>(relay));
            else
                Log("[!] ghost: elevator panel id hook write failed (err %lu)", err);
        } else {
            Log("[!] ghost: elevator panel id call site mismatch at 0x%p (E8 target 0x%llx) - not patched",
                static_cast<void*>(site), static_cast<unsigned long long>(callTarget));
        }
    } else {
        Log("[ghost] elevator panel id hook OFF (SCO_ELEV_GHOST=0)");
    }

    // Step 7a: detour the kiosk-open handler to learn the provider whose panel needs a kick.
    // Entry prologue is 5 whole bytes (mov [rsp+10h],rbx): no RIP-relative operand, no branch.
    if (g_elevSkip) {
        g_contentKick = reinterpret_cast<KickFn>(base + kContentKickRva);
        uint8_t* open = base + kOpenKioskRva;
        if (memcmp(open, kOpenKioskPrologue, sizeof(kOpenKioskPrologue)) == 0) {
            if (HookFunction(open, sizeof(kOpenKioskPrologue), reinterpret_cast<void*>(&Hook_OpenKiosk),
                             reinterpret_cast<void**>(&g_origOpenKiosk)))
                Log("[+] ghost: kiosk-open detour installed at 0x%p (RVA 0x5153810, content kick)",
                    static_cast<void*>(open));
            else
                Log("[!] ghost: kiosk-open detour install failed");
        } else {
            Log("[!] ghost: kiosk-open prologue mismatch at 0x%p - content kick unavailable",
                static_cast<void*>(open));
        }
    } else {
        Log("[ghost] content kick OFF (SCO_ELEV_SKIP=0): the panel will wait for an authority reply");
    }

    // Step 8 (v16): local snapshot take for the panel's transfer request. Call-site patch on the
    // single 6-byte indirect call Branch B makes into the manager's persistence transfer:
    // FF 95 D8 02 00 00  ->  E8 rel32 + 90, through a 14-byte absolute-jump relay. The return
    // address stays 0x1451D7E79 and the 9 arguments are forwarded verbatim, so the surrounding
    // function is untouched.
    // The four snapshot primitives are resolved unconditionally: the persistence mirror reads the
    // same table through g_snapMapGet even when the take direction is switched off.
    g_snapLookup = reinterpret_cast<SnapLookupFn>(base + kSnapLookupRva);
    g_snapStow   = reinterpret_cast<SnapStowFn>(base + kSnapStowRva);
    g_snapErase  = reinterpret_cast<SnapEraseFn>(base + kSnapEraseRva);
    g_snapMapGet = reinterpret_cast<SnapMapGetFn>(base + kSnapMapGetRva);
    if (g_elevTake) {
        uint8_t* site = base + kTakeCallRva;
        if (memcmp(site, kTakeCallExpect, sizeof(kTakeCallExpect)) == 0) {
            uint8_t* relay = NearData(14);
            if (relay) {
                uint8_t jmp[14] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
                const uint64_t fn = reinterpret_cast<uint64_t>(&Hook_ElevatorTake);
                memcpy(jmp + 6, &fn, sizeof(fn));
                DWORD err = 0;
                const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) -
                                                         (reinterpret_cast<uintptr_t>(site) + 5));
                uint8_t patch[6] = { 0xE8, 0x00, 0x00, 0x00, 0x00, 0x90 };
                memcpy(patch + 1, &rel, sizeof(rel));
                if (WriteCode(relay, jmp, sizeof(jmp), err) &&
                    WriteCode(site, patch, sizeof(patch), err))
                    Log("[+] ghost: take hook installed at 0x%p (RVA 0x51D7E73 -> relay 0x%p)",
                        static_cast<void*>(site), static_cast<void*>(relay));
                else
                    Log("[!] ghost: take hook write failed (err %lu)", err);
            } else {
                Log("[!] ghost: take hook: no relay cave within rel32 of 0x%p", static_cast<void*>(site));
            }
        } else {
            Log("[!] ghost: take call site mismatch at 0x%p - not patched", static_cast<void*>(site));
        }
    } else {
        Log("[ghost] take hook OFF (SCO_ELEV_TAKE=0): a panel selection cannot be moved offline");
    }

    // Step 4: detour ShowLocationInventory at its entry to capture the engine's live locationId.
    // Original args are forwarded unchanged and the engine keeps its own live-parameter,
    // self-built-callback refresh chain. No snapshot, no replay, no copied callback -> the v10
    // fault and the v11 crash are both structurally impossible.
    if (g_refresh) {
        uint8_t* sl = base + kShowLocRva;
        if (memcmp(sl, kShowLocPrologue, sizeof(kShowLocPrologue)) == 0) {
            if (HookFunction(sl, sizeof(kShowLocPrologue), reinterpret_cast<void*>(&Hook_ShowLocationInventory),
                             reinterpret_cast<void**>(&g_origShowLoc)))
                Log("[+] ghost: ShowLocationInventory detour installed at 0x%p (RVA 0x626DFC0, live loc)",
                    static_cast<void*>(sl));
            else
                Log("[!] ghost: ShowLocationInventory detour install failed - live-loc retarget unavailable");
        } else {
            Log("[!] ghost: ShowLocationInventory prologue mismatch at 0x%p - retarget unavailable",
                static_cast<void*>(sl));
        }
    } else {
        Log("[ghost] live-loc retarget OFF (SCO_GHOST_REFRESH=0)");
    }

    Log("[+] ghost: Location ctor detour installed at 0x%p (RVA 0x6C3130), loc=%u depth=%.0fm",
        static_cast<void*>(target), g_loc, g_depth);
}

void GhostContainerTick() {
    if (!g_enabled || !g_installed || !SpawnerReady()) return;

    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 500) return;   // self-throttle: spawn/unload checks twice a second is plenty
    last = now;

    // Step 7a: one deferred kick per kiosk open. Calling the engine's own response handler with a
    // zero requestId is its "start fetching content" branch; it re-checks state and requestId
    // itself, so a stale provider simply does nothing. If a request is already in flight we leave
    // it alone -- the authority reply path is still the normal one when it exists.
    if (g_kickProvider) {
        const uintptr_t p = static_cast<uintptr_t>(InterlockedCompareExchange64(&g_kickProvider, 0, 0));
        InterlockedExchange64(&g_kickProvider, 0);
        __try {
            const unsigned state = *reinterpret_cast<const unsigned*>(p + kProvStateOff);
            const unsigned code  = *reinterpret_cast<const unsigned*>(p + kProvRequestIdOff);
            // v20: 10 is the dead end the phantom request used to leave the panel in; the unstick
            // in Hook_OpenKiosk has already cleared its fields, so the handler's no-request branch
            // (state 3 -> sub_1450EBC40) now applies and refills the panel.
            // v21: also cover 9 (the panel parked in "transferring" after an accepted request that
            // never finished) and 11 (OpenStorage). The kick still requires no response code, so it
            // can never run in the middle of a live request.
            const bool kickable = (state == 2 || state == 9 || state == 10 || state == 11);
            if (kickable && code == 0 && g_contentKick) {
                Log("[ghost] elevator content kick: provider 0x%llx state=%u code=0 -> sub_145150390",
                    static_cast<unsigned long long>(p), state);
                g_contentKick(p);
            } else {
                Log("[ghost] elevator content kick skipped: provider 0x%llx state=%u code=%u",
                    static_cast<unsigned long long>(p), state, code);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("[!] ghost: elevator content kick faulted (ignored)");
        }
    }

    // v20: deliver any response the engine produced (accepted / completed) to the kiosk handler --
    // that is the event the missing authority would have raised. Cheap no-op when nothing is armed.
    ElevatorChainTick();

    const uint64_t ghost = GhostId();

    // v13: write +348 back to 1 once the re-query has put ghostId into the pending node's +0x20.
    if (g_pendingNode && ghost) {
        const uintptr_t pendingNode = g_pendingNode;
        __try {
            uint8_t* const flag  = reinterpret_cast<uint8_t*>(pendingNode + kCacheFlagOff);
            const uint64_t owner = *reinterpret_cast<const uint64_t*>(pendingNode + kCacheOwnerOff);
            if (owner == ghost) {
                if (*flag == 0) *flag = 1;
                g_pendingNode = 0;
                if (InterlockedIncrement(&g_flagRestores) <= 8)
                    Log("[ghost] cache flag RESTORED (tick): loc=%u owner=ghost node=0x%p",
                        g_pendingLoc, reinterpret_cast<void*>(pendingNode));
            } else if (now - g_clearTick > 10000) {
                g_pendingNode = 0;   // query never converted the id: drop, let the next UI open retry
                Log("[ghost] cache flag restore timed out: loc=%u owner=0x%llx",
                    g_pendingLoc, static_cast<unsigned long long>(owner));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_pendingNode = 0;       // node freed: abandon, safe to re-probe on next UI open
        }
    }

    // Dual mode: while the player sits in a ship the ship's own container is the host. Never spawn
    // or re-spawn the armory ghost then -- that was the "keeps spawning while flying" loop.
    if (GhostPersistActiveContainerId() != ghost) return;

    if (ghost && EntityAlive(ghost)) return;   // still streamed-in: nothing to do

    // A just-spawned entity reports "not alive" until it finishes registering, so a fresh spawn
    // must not be replaced immediately (that produced two ids 0.7 s apart).
    if (ghost && now - g_lastSpawnTick < 3000) return;

    // Spawn (or re-spawn after an unload) on the game thread, only when a local player in a zone
    // exists. SpawnEntityNearPlayer reads the player's zone-local position and adds our offset.
    __try {
        uintptr_t actor = 0, entity = 0;
        if (!GetLocalPlayer(actor, entity)) return;
        const uintptr_t zone = VCall<uintptr_t>(entity, 0x6B8);
        if (!zone) return;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }

    const double offset[3] = { 0.0, 0.0, -g_depth };
    uint64_t id = 0;
    const char* err = SpawnEntityNearPlayer("SCArmoryManager", offset, id);
    if (err) {
        static volatile LONG faults = 0;
        if (InterlockedIncrement(&faults) <= 8)
            Log("[ghost] spawn failed: %s", err);
        return;
    }
    if (!id) return;
    InterlockedExchange64(&g_ghostId, static_cast<LONG64>(id));
    InterlockedExchange(&g_swapsAtSpawn, InterlockedCompareExchange(&g_ctorSwaps, 0, 0));
    g_lastSpawnTick = now;
    Log("[ghost] spawned SCArmoryManager ghost id=0x%llx at z=-%.0fm (loc=%u)",
        static_cast<unsigned long long>(id), g_depth, g_loc);
}
