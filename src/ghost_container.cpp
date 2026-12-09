// Offline ghost container: native-spawn a real container host and point the Orison Location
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
//   Spawned 100 m below the player by default; CEntity stays streamed-in as long as it is in zone.
// Step 2 (InstallGhostContainer): detour sub_1406C3130, the ONLY type=3 Location config ctor.
//   Signature (__fastcall): (out, ownerId, locationId). It writes +16=locationId, +0=ownerId,
//   +8=3 and returns out (15 bytes, obs text 41 8B C0 48 89 41 10 48 8B C1 48 89 11 C7 41 08 03).
//   We call the original first, then overwrite +0 with ghostId ONLY when locationId == Orison.
//   Offline has a single player, so no GEID filter is applied (per 2026-12-09 instruction).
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
//   Same length, RIP-relative-neutral, lands exactly on loc_1444CF8E2. XML audit proved the item
//   (FPS_Consumable) is in NO excluded/non-storable table; the reject was purely this code gate.
//
// Step 4 (refresh + ACK): the Location inventory cache is filled once, early, when the ghost does
//   not exist yet, so it can hold playerGEID. Forcing that through UpdateInventory only re-emits a
//   "location changed" notice and never enqueues a query (proved 2026-12-10 00:10: 34 replays ->
//   0 QueryInventory). What really re-queries is ShowLocationInventory's own not-cached path, so we
//   call it ourselves once the ghost is alive:
//     sub_14626DFC0 = CSCLocalPlayerPersonalThoughtComponent::ShowLocationInventory(
//                         this, uint locationId, bool force, TComponentPtr<CInventoryContainerComponent>)
//     RVA 0x626DFC0. force=1 passes the guard sub_14626DEE0 (dword_149D26F38 || force); a null
//     container handle skips the "you are looking at target X" block (sub_1403271A0 guard).
//   It only reaches the request branch while this+708 (inventory screen shown) is 0 and the node's
//   +348 cached flag is 0 - exactly the state left behind by a query that never resolved. ACK: the
//   ctor hook bumps g_ctorSwaps every time it writes ghostId, so after each call we wait 10 s; a
//   bump means the cache was really re-read with the ghost id -> stop. No bump -> retry, up to 5
//   attempts per ghost id, then give up and log. The capture of 'this' is the only reason we still
//   touch UpdateInventory (RVA 0x627C560, 13-byte push prologue; forwards unchanged, no side effect).
//
// Scope: only locationId 1105811199 (Orison). Every other location passes through untouched.
// Switches: SCO_GHOST_CONTAINER=0 disables all halves; SCO_GHOST_DEPTH=<metres> (default 30);
//           SCO_GHOST_LOC=<decimal locationId> (default 1105811199);
//           SCO_GHOST_NO_TYPECHECK=0 keeps the engine's store type-check (default: bypass);
//           SCO_GHOST_REFRESH=0 disables the proactive ShowLocationInventory refresh;
//           SCO_GHOST_GATE=1 re-enables the pre-spawn send swallow (known to wedge the queue).
// ---------------------------------------------------------------------------------------------
#include "ghost_container.h"
#include "hooks.h"       // HookFunction
#include "spawner.h"     // SpawnerReady, SpawnEntityNearPlayer, EntityAlive
#include "teleport.h"    // GetLocalPlayer
#include <stdlib.h>

namespace {

using LocCtorFn = uintptr_t(__fastcall*)(uintptr_t out, uint64_t owner, uint32_t loc);
using StdStringCtorFn = void*(__fastcall*)(void* out, const char* text);

// sub_1406C3130 / RVA 0x6C3130 -- first 7 bytes are two whole instructions
// (mov eax,r8d ; mov [rcx+10],rax), no RIP-relative/branch, safe to relocate.
constexpr uintptr_t kCtorRva     = 0x6C3130;
constexpr uint8_t   kCtorPrologue[7] = { 0x41, 0x8B, 0xC0, 0x48, 0x89, 0x41, 0x10 };

// sub_1444CF0B0 (ProcessStoreItem) store type-check branch, RVA 0x44CF14B.
// jnz rel32 +0x791 -> jmp rel32 +0x792 + nop; both land on loc_1444CF8E2.
constexpr uintptr_t kTypeCheckRva   = 0x44CF14B;
constexpr uint8_t   kJnzBefore[6]   = { 0x0F, 0x85, 0x91, 0x07, 0x00, 0x00 };
constexpr uint8_t   kJmpAfter[6]    = { 0xE9, 0x92, 0x07, 0x00, 0x00, 0x90 };

// sub_1444F89A0 (RequestPersonalInventoryData / RequestLocationInventory send), RVA 0x44F89A0.
// Prologue 5 bytes = one whole instruction (mov [rsp+8],rbx), safe to relocate. Arg2 (rdx) is the
// SInventoryId* built by sub_1406C3130: +0=ownerId qword, +8=type dword (3=Location),
// +0x10=locationId. While the ghost is NOT spawned we swallow any Orison Location request so the
// engine never caches playerGEID as that Location's inventory id - no fake id, no ctor-time spawn.
constexpr uintptr_t kReqInvRva     = 0x44F89A0;
constexpr uint8_t   kReqInvPrologue[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };

// sub_14627C560 = CSCLocalPlayerPersonalThoughtComponent::UpdateInventory(void), RVA 0x627C560.
// We no longer replay it (see Step 4); it is hooked only to learn the component address. Entry
// prologue is eight whole pushes (13 bytes) - a clean instruction boundary for relocation.
constexpr uintptr_t kUpdateInvRva = 0x627C560;
constexpr uint8_t   kUpdateInvPrologue[13] = { 0x40, 0x55, 0x53, 0x56, 0x57,
                                              0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };

// sub_14626DFC0 = CSCLocalPlayerPersonalThoughtComponent::ShowLocationInventory(loc, force, ptr),
// RVA 0x626DFC0. This is the engine's own "is this location cached? no -> Request Inventory
// location" path, i.e. the refresh we want. Called when 'this' is known and the ghost is alive.
constexpr uintptr_t kShowLocRva           = 0x626DFC0;
constexpr uint32_t  kPanelShownOffset     = 708;    // byte: inventory screen currently shown
constexpr uint32_t  kLastSeenLocOffset    = 0x2BC;  // dword: location this component last saw

constexpr uint32_t kRefreshConfirmMs = 10000;   // wait this long for the ctor ACK, then retry
constexpr int      kRefreshMaxTries  = 5;       // hard stop: give up for the current ghost id

constexpr uint32_t kDefaultLoc   = 1105811199u;   // Orison, from Game.log Inventory[...:Location:1105811199]
constexpr double   kDefaultDepth = 30.0;          // metres below the player (zone-local z); 100 m streamed out

bool       g_enabled  = true;
bool       g_noTypeChk = true;                    // bypass ProcessStoreItem type-check (offline)
bool       g_gate      = false;                   // swallow the pre-spawn send (OFF: it wedges the queue)
bool       g_refresh   = true;                    // proactive ShowLocationInventory refresh
uint32_t   g_loc      = kDefaultLoc;
double     g_depth    = kDefaultDepth;
bool       g_installed = false;
LocCtorFn  g_origCtor = nullptr;

using ReqInvFn = double(__fastcall*)(uintptr_t, uintptr_t, int, int, uintptr_t,
                                    uintptr_t, int, uintptr_t, uintptr_t, char);
ReqInvFn   g_origReqInv = nullptr;

using UpdateInvFn = void(__fastcall*)(uintptr_t self);
UpdateInvFn g_origUpdateInv = nullptr;            // captured 'this' carrier; forwards unchanged

using ShowLocFn = void(__fastcall*)(uintptr_t self, uint32_t loc, char force, uintptr_t containerPtr);
ShowLocFn  g_showLoc = nullptr;                   // sub_14626DFC0, no detour needed

// ghostId is written on the game thread (tick) and read on whichever thread builds an inventory
// config; publish it atomically and keep it 0 until the entity is really spawned.
volatile LONG64 g_ghostId = 0;
volatile DWORD  g_lastSpawnTick = 0;   // when the ghost was (re)spawned: grace before re-spawning

// ACK channel for the refresh: bumped by the ctor hook every time it really writes ghostId.
// A bump after a ShowLocationInventory call is proof the engine re-read the Location inventory.
volatile LONG64 g_ptComp    = 0;       // PersonalThought component* (captured by the UpdateInventory hook)
volatile LONG   g_ctorSwaps = 0;

enum RefreshPhase { kPhaseIdle = 0, kPhaseAwait = 1 };
RefreshPhase g_phase      = kPhaseIdle;
LONG   g_ackAtCall = 0;    // g_ctorSwaps when the current attempt was fired
DWORD  g_callTick  = 0;    // when the current attempt was fired
int    g_tries     = 0;    // attempts spent on the current ghost id
uint64_t g_roundGhost = 0; // ghost id this round belongs to
LONG   g_roundSwaps   = 0; // g_ctorSwaps at the start of the round
bool   g_roundDone    = false;  // ACK received (or gave up): stop for this ghost id
bool   g_gaveUpLogged = false;

uint64_t GhostId() { return static_cast<uint64_t>(InterlockedCompareExchange64(&g_ghostId, 0, 0)); }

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
        if (v) g_loc = static_cast<uint32_t>(v);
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
}

uintptr_t __fastcall Hook_LocationCtor(uintptr_t out, uint64_t owner, uint32_t loc) {
    const uintptr_t r = g_origCtor(out, owner, loc);   // +16=loc, +0=owner, +8=3
    const uint64_t ghost = GhostId();
    if (out && ghost && loc == g_loc) {
        *reinterpret_cast<uint64_t*>(out) = ghost;      // ownerId -> ghost entityId
        InterlockedIncrement(&g_ctorSwaps);             // ACK: the cache is being re-read with ghostId
        static volatile LONG replaced = 0;
        if (InterlockedIncrement(&replaced) <= 8)
            Log("[ghost] ctor loc=%u owner=0x%llx -> ghost=0x%llx out=0x%p",
                loc, static_cast<unsigned long long>(owner), static_cast<unsigned long long>(ghost),
                reinterpret_cast<void*>(out));
    }
    return r;
}

// Only here to learn the component address; the call itself is forwarded untouched.
void __fastcall Hook_UpdateInventory(uintptr_t self) {
    if (self) InterlockedExchange64(&g_ptComp, static_cast<LONG64>(self));   // re-capture across zone loads
    g_origUpdateInv(self);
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
        if (type == 3 && loc == g_loc) {
            static volatile LONG blocked = 0;
            if (InterlockedIncrement(&blocked) <= 8)
                Log("[ghost] HOLD inventory send until ghost spawn: loc=%u type=%u", loc, type);
            return 0.0;   // swallow: no packet sent, no id cached
        }
    }
    return g_origReqInv(a1, inv, a3, a4, a5, a6, a7, a8, a9, a10);
}

// One refresh round per ghost id. Fires ShowLocationInventory (the engine's own not-cached ->
// Request Inventory location path) and waits for the ctor ACK; stops on ACK, or after
// kRefreshMaxTries attempts. Never touches the UI, never loops forever.
void RefreshTick(uint64_t ghost, DWORD now) {
    if (!g_refresh || !g_showLoc) return;

    if (ghost != g_roundGhost) {                 // fresh (or re-spawned) ghost: new round
        g_roundGhost   = ghost;
        g_roundSwaps   = g_ctorSwaps;
        g_tries        = 0;
        g_phase        = kPhaseIdle;
        g_roundDone    = false;
        g_gaveUpLogged = false;
        Log("[ghost] refresh round started for ghost=0x%llx (ack=%ld)",
            static_cast<unsigned long long>(ghost), static_cast<long>(g_roundSwaps));
    }
    if (g_roundDone) return;

    const uintptr_t comp = static_cast<uintptr_t>(InterlockedCompareExchange64(&g_ptComp, 0, 0));
    if (!comp) return;                           // component not captured yet: wait for UpdateInventory

    const LONG swaps = g_ctorSwaps;

    if (g_phase == kPhaseAwait) {
        const DWORD waited = now - g_callTick;
        if (swaps != g_ackAtCall) {              // responder: the ctor re-read it with ghostId
            g_roundDone = true;
            g_phase = kPhaseIdle;
            Log("[ghost] refresh ACK after %lums (try %d): loc=%u re-read with ghost=0x%llx - stop",
                waited, g_tries, g_loc, static_cast<unsigned long long>(ghost));
            return;
        }
        if (waited < kRefreshConfirmMs) return;  // inside the 10 s confirmation window
        if (g_tries >= kRefreshMaxTries) {
            g_roundDone = true;
            g_gaveUpLogged = true;
            Log("[!] ghost: refresh gave up after %d tries (%lums), no ctor ACK - cache left as-is",
                g_tries, waited);
            return;
        }
        Log("[ghost] refresh try %d: no ctor ACK after %lums - retrying", g_tries, waited);
        g_phase = kPhaseIdle;                    // fall through and fire again now
    } else {
        if (swaps != g_roundSwaps) {             // the engine (or the player) refreshed it already
            g_roundDone = true;
            Log("[ghost] refresh ACK already present (ctor swapped without us) - stop");
            return;
        }
        if (g_tries >= kRefreshMaxTries) {
            if (!g_gaveUpLogged) {
                g_gaveUpLogged = true;
                Log("[!] ghost: refresh gave up after %d tries, no ctor ACK - cache left as-is", g_tries);
            }
            g_roundDone = true;
            return;
        }
    }

    __try {
        if (*reinterpret_cast<const uint8_t*>(comp + kPanelShownOffset) != 0) return;   // UI is open
        const uint32_t lastSeen = *reinterpret_cast<const uint32_t*>(comp + kLastSeenLocOffset);
        if (lastSeen && lastSeen != g_loc) return;                                     // not at target loc
        g_ackAtCall = g_ctorSwaps;               // snapshot BEFORE the call: it can ACK inline
        g_callTick  = now;
        ++g_tries;
        g_phase = kPhaseAwait;
        g_showLoc(comp, g_loc, 1, 0);
        Log("[ghost] refresh try %d: ShowLocationInventory(loc=%u, force) fired, confirming %ums",
            g_tries, g_loc, kRefreshConfirmMs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_phase = kPhaseIdle;
        Log("[!] ghost: ShowLocationInventory faulted; refresh left as-is");
    }
}

} // namespace

void InstallGhostContainer() {
    ReadOptions();
    if (!g_enabled) { Log("[ghost] disabled (SCO_GHOST_CONTAINER=0)"); return; }
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) { Log("[!] ghost: no game image base"); return; }
    uint8_t* target = base + kCtorRva;
    if (memcmp(target, kCtorPrologue, sizeof(kCtorPrologue)) != 0) {
        Log("[!] ghost: ctor prologue mismatch at 0x%p - not installed", static_cast<void*>(target));
        return;
    }
    if (!HookFunction(target, sizeof(kCtorPrologue), reinterpret_cast<void*>(&Hook_LocationCtor),
                      reinterpret_cast<void**>(&g_origCtor))) {
        Log("[!] ghost: detour install failed at 0x%p", static_cast<void*>(target));
        return;
    }
    // Gate the inventory send so no playerGEID id gets cached before the ghost exists.
    // DEFAULT OFF: swallowing the send leaves the Inventory Mgmt request permanently pending
    // ("Pending [1]" in Game.log), which wedges the queue so no later QueryInventory can be queued
    // at all. The ghost container refreshes the cached id itself (RefreshTick) - no gate needed.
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
        Log("[ghost] inventory-send gate OFF: the first query completes normally, RefreshTick fixes the id");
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

    g_installed = true;

    // Refresh plumbing: ShowLocationInventory needs no detour, just its address, so it is only called
    // when a ghost is alive. UpdateInventory is hooked solely to learn the component address.
    g_showLoc = reinterpret_cast<ShowLocFn>(base + kShowLocRva);
    uint8_t* upd = base + kUpdateInvRva;
    if (g_refresh) {
        if (memcmp(upd, kUpdateInvPrologue, sizeof(kUpdateInvPrologue)) == 0) {
            if (HookFunction(upd, sizeof(kUpdateInvPrologue), reinterpret_cast<void*>(&Hook_UpdateInventory),
                             reinterpret_cast<void**>(&g_origUpdateInv)))
                Log("[+] ghost: UpdateInventory detour installed at 0x%p (RVA 0x627C560, captures 'this')",
                    static_cast<void*>(upd));
            else
                Log("[!] ghost: UpdateInventory detour install failed - refresh unavailable");
        } else {
            Log("[!] ghost: UpdateInventory prologue mismatch at 0x%p - refresh unavailable",
                static_cast<void*>(upd));
        }
        Log("[+] ghost: refresh armed via ShowLocationInventory 0x%p (RVA 0x626DFC0), confirm %ums x%d",
            static_cast<void*>(base + kShowLocRva), kRefreshConfirmMs, kRefreshMaxTries);
    } else {
        Log("[ghost] refresh OFF (SCO_GHOST_REFRESH=0): cache only follows the engine's own queries");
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

    const uint64_t ghost = GhostId();
    if (ghost && EntityAlive(ghost)) {
        RefreshTick(ghost, now);   // ghost is up: make sure the Location cache points at it
        return;                    // still streamed-in: nothing else to do
    }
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
    g_lastSpawnTick = now;
    Log("[ghost] spawned SCArmoryManager ghost id=0x%llx at z=-%.0fm (loc=%u)",
        static_cast<unsigned long long>(id), g_depth, g_loc);
}
