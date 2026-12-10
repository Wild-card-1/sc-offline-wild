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
//   Spawned 30 m below the player; CEntity stays streamed-in as long as it is in zone.
// Step 2 (InstallGhostContainer): detour sub_1406C3130, the ONLY type=3 Location config ctor.
//   Signature (__fastcall): (out, ownerId, locationId). It writes +16=locationId, +0=ownerId,
//   +8=3 and returns out. We call the original first, then overwrite +0 with ghostId ONLY when
//   locationId == Orison. Offline has a single player, so no GEID filter is applied (per 2026-12-09).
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
// Step 4 (proactive refresh + ACK) -- v10, 2026-12-10:
//   The Location inventory cache is filled ONCE, early, when the ghost does not exist yet, so it
//   holds playerGEID. The 2026-12-10 11:20 run proved the previous capture point was wrong:
//     * 11:20:07.828  entering Orison -> UpdateInventory -> RequestLocationInventory -> QueryInventory
//                     Request[0] Inventory[14618994950939869184:Location:1105811199]  (playerGEID)
//     * 11:20:34.721  ghost spawned 0x2e912badb9 (27 s AFTER the first query)
//     * 11:20:34..11:21:49  75 s with NO snapshot: RequestInventoryData is only called by the
//                     engine after 3 failed moves, so RefreshTick returned immediately the whole time.
//     * 11:21:49.055  player hit 3 failed moves -> engine called RequestInventoryData -> our FIRST
//                     capture; 11:21:49.059 engine's OWN re-query wrote ghostId (Request[8]);
//                     11:21:50.763 our replay only fired a SECOND one (Request[9]).
//   So v9 never refreshed proactively -- it merely rode the engine's failure-driven refresh.
//   FIX: capture at the entry the engine MUST call on zone entry -- RequestLocationInventory
//     sub_1443C39F0 (RVA 0x43C39F0), called by QueryInventoryInternal (sub_1444D2750) whenever a
//     Location (type==1) inventory is queried. It re-reads locationId and ownerId from the player
//     entity (a1+0x2A8) at CALL time, builds the SInventoryId, calls the ctor (our Step 2 hook),
//     then sub_144436000 -> sub_1444F89A0 to actually enqueue the query. Signature (__fastcall):
//       (a1=inventory API, r15=request/options struct, int a3, callback array a4)
//     We detour ONLY to deep-copy its 4 args (plus the request struct) into a snapshot; the
//     original is always forwarded unchanged. Once the ghost is alive, RefreshTick replays that
//     snapshot through the same original -- the engine walks its full real path, the ctor hook
//     swaps ownerId to ghostId, and QueryInventory refreshes the cache. No forged id, no swallowed
//     packet, no failed-move trigger, no UI touch.
//   v11: r15 holds nested pointers into engine heap (vector data at +0x08/+0x18/+0x88, intrusive
//     list heads at +0x68/+0x78, char* at +0x90); those nodes are dead ~35 s later when the ghost
//     spawns, so the 12:00 replay faulted inside sub_144436000. At capture we now retire every
//     nested pointer in our copy: empty vectors (size 0), self-linked empty lists, null string.
//     The engine skips all filter walks and builds a normal unfiltered Location query; ownerId and
//     locationId are still read from a1 at replay time and the ctor hook still writes ghostId.
//   ACK: the ctor hook bumps g_ctorSwaps every time it really writes ghostId; after each replay we
//   wait 10 s (SCO_GHOST_CONFIRM). A bump means the cache was re-read with ghostId -> stop. No bump
//   -> retry, up to 5 times per ghost id (SCO_GHOST_MAXTRY), then log and stop.
//
// Scope: only locationId 1105811199 (Orison). Every other location passes through untouched.
// Switches: SCO_GHOST_CONTAINER=0 disables all halves; SCO_GHOST_DEPTH=<metres> (default 30);
//           SCO_GHOST_LOC=<decimal locationId> (default 1105811199);
//           SCO_GHOST_NO_TYPECHECK=0 keeps the engine's store type-check (default: bypass);
//           SCO_GHOST_REFRESH=0 disables the proactive RequestLocationInventory replay;
//           SCO_GHOST_CONFIRM=<ms> ACK window (default 10000); SCO_GHOST_MAXTRY=<n> (default 5);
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

// sub_1444F89A0 (RequestLocationInventory send), RVA 0x44F89A0.
// Prologue 5 bytes = one whole instruction (mov [rsp+8],rbx), safe to relocate. Arg2 (rdx) is the
// SInventoryId* built by sub_1406C3130: +0=ownerId qword, +8=type dword (3=Location),
// +0x10=locationId. While the ghost is NOT spawned we swallow any Orison Location request so the
// engine never caches playerGEID as that Location's inventory id - no fake id, no ctor-time spawn.
constexpr uintptr_t kReqInvRva     = 0x44F89A0;
constexpr uint8_t   kReqInvPrologue[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };

// sub_1443C39F0 = RequestLocationInventory (logs "Player requested inventory for Location"),
// RVA 0x43C39F0. Called by QueryInventoryInternal (sub_1444D2750) for Location (type==1) queries
// on BOTH zone entry and failed-move recovery -- the entry the engine MUST take. It re-reads
// locationId + ownerId from the player at call time, calls sub_1406C3130 (our ctor hook) then
// sub_144436000 -> sub_1444F89A0 to enqueue. We detour ONLY to deep-copy its args into a snapshot;
// the original is always forwarded. Replaying after ghost spawn re-queries with ghostId.
// Entry bytes 48 89 5C 24 10 / 44 89 44 24 18 = two whole movs, no RIP-relative, safe to relocate.
constexpr uintptr_t kReqLocInvRva = 0x43C39F0;
constexpr uint8_t   kReqLocInvPrologue[10] = { 0x48, 0x89, 0x5C, 0x24, 0x10,
                                               0x44, 0x89, 0x44, 0x24, 0x18 };

constexpr uint32_t kDefaultConfirmMs = 10000;   // wait this long for the ctor ACK, then retry
constexpr int      kDefaultMaxTries  = 5;       // hard stop: give up for the current ghost id

constexpr uint32_t kDefaultLoc   = 1105811199u;   // Orison, from Game.log Inventory[...:Location:1105811199]
constexpr double   kDefaultDepth = 30.0;          // metres below the player (zone-local z); 100 m streamed out

bool       g_enabled  = true;
bool       g_noTypeChk = true;                    // bypass ProcessStoreItem type-check (offline)
bool       g_gate      = false;                   // swallow the pre-spawn send (OFF: it wedges the queue)
bool       g_refresh   = true;                    // proactive RequestLocationInventory replay
uint32_t   g_loc      = kDefaultLoc;
double     g_depth    = kDefaultDepth;
uint32_t   g_confirmMs = kDefaultConfirmMs;       // ACK window before retrying
int        g_maxTries  = kDefaultMaxTries;        // hard stop per ghost id
bool       g_installed = false;
LocCtorFn  g_origCtor = nullptr;

using ReqInvFn = double(__fastcall*)(uintptr_t, uintptr_t, int, int, uintptr_t,
                                    uintptr_t, int, uintptr_t, uintptr_t, char);
ReqInvFn   g_origReqInv = nullptr;

// sub_1443C39F0(a1, r15, int a3, callback a4) -- original forwarded untouched.
using ReqLocInvFn = void(__fastcall*)(uintptr_t a1, uintptr_t r15, int a3, uintptr_t cb);
ReqLocInvFn g_origReqLocInv = nullptr;

// Self-contained copy of the last RequestLocationInventory arguments. r15 is deep-copied and then
// normalised: every pointer that used to reference the caller's stack / engine heap is redirected
// into this same object (empty vectors, self-linked empty lists, null name). The callback array is
// copied too. The engine thread owns both the hook and the tick, so this single global snapshot is
// safe to read/write without a lock. NOTE: never copy it to a local -- the normalised pointers are
// self-referential and would then point at a dead stack frame.
struct ReqLocSnapshot {
    uintptr_t a1;      // inventory API (long-lived singleton; +0x2A8 -> player entity)
    int       a3;      // request type (1 == Location)
    uint8_t   r15[512];// deep copy of the request/options struct
    uintptr_t cb[2];   // deep copy of the callback array (sub_1444D2750 reads cb[0]/cb[1])
    DWORD     tick;    // when captured
};
ReqLocSnapshot g_locSnap = {};
volatile LONG g_locSnapValid = 0;

// ghostId is written on the game thread (tick) and read on whichever thread builds an inventory
// config; publish it atomically and keep it 0 until the entity is really spawned.
volatile LONG64 g_ghostId = 0;
volatile DWORD  g_lastSpawnTick = 0;   // when the ghost was (re)spawned: grace before re-spawning

// ACK channel for the refresh: bumped by the ctor hook every time it really writes ghostId.
// A bump after a RequestLocationInventory replay is proof the engine re-read the Location inventory.
volatile LONG g_ctorSwaps = 0;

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
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_CONFIRM", buf, sizeof(buf)) > 0) {
        const unsigned long v = strtoul(buf, nullptr, 10);
        if (v >= 100 && v <= 120000) g_confirmMs = static_cast<uint32_t>(v);
    }
    buf[0] = 0;
    if (GetEnvironmentVariableA("SCO_GHOST_MAXTRY", buf, sizeof(buf)) > 0) {
        const long v = strtol(buf, nullptr, 10);
        if (v >= 1 && v <= 50) g_maxTries = static_cast<int>(v);
    }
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

// Capture the exact args of a RequestLocationInventory. The engine calls this on zone entry
// (before the ghost exists) AND after failed moves; both reach the same ctor hook. We only need
// ONE early capture -- ghost spawn then replays it through the original, no failure trigger.
void __fastcall Hook_RequestLocationInventory(uintptr_t a1, uintptr_t r15, int a3, uintptr_t cb) {
    if (a1 && r15) {
        __try {
            // Work in-place in the global: the normalised pointers below point INTO g_locSnap.r15,
            // so copying this struct to a local (as v10 did) would leave dangling self-references.
            ReqLocSnapshot& s = g_locSnap;
            s.a1 = a1; s.a3 = a3; s.tick = GetTickCount();
            memcpy(s.r15, reinterpret_cast<const void*>(r15), sizeof(s.r15));

            // sub_144436000 dereferences these embedded engine pointers:
            //   +0x08/+0x18 -> vector data (size at ptr-8), copied by sub_14038B050;
            //   +0x88       -> vector data (size at ptr-2 dwords), copied by sub_140378630;
            //   +0x68/+0x78 -> intrusive list heads, walked until head->next == head;
            //   +0x90       -> char* name (null skips the copy).
            // They point into the caller's frame / engine heap and are long dead by replay time.
            // Retire them all into our own buffer. Scalars (+0x00/+0x10/+0x20/+0x98...) are kept.
            uint8_t* p = s.r15;
            constexpr size_t kEmptyVec  = 0x1E0;   // size(8) + data area, inside our 512 B copy
            constexpr size_t kEmptyList = 0x1C0;   // two self-linked head nodes
            *reinterpret_cast<uint64_t*>(p + kEmptyVec) = 0;
            const uintptr_t emptyVec = reinterpret_cast<uintptr_t>(p + kEmptyVec + 8);
            *reinterpret_cast<uintptr_t*>(p + 0x08) = emptyVec;
            *reinterpret_cast<uintptr_t*>(p + 0x18) = emptyVec;
            *reinterpret_cast<uintptr_t*>(p + 0x88) = emptyVec;
            const uintptr_t l1 = reinterpret_cast<uintptr_t>(p + kEmptyList);
            const uintptr_t l2 = reinterpret_cast<uintptr_t>(p + kEmptyList + 8);
            *reinterpret_cast<uintptr_t*>(l1) = l1;   // head->next == head => empty list
            *reinterpret_cast<uintptr_t*>(l2) = l2;
            *reinterpret_cast<uintptr_t*>(p + 0x68) = l1;
            *reinterpret_cast<uintptr_t*>(p + 0x78) = l2;
            *reinterpret_cast<uintptr_t*>(p + 0x90) = 0;

            if (cb) {
                s.cb[0] = *reinterpret_cast<const uintptr_t*>(cb);
                s.cb[1] = *reinterpret_cast<const uintptr_t*>(cb + sizeof(uintptr_t));
            }
            InterlockedExchange(&g_locSnapValid, 1);
            static volatile LONG captured = 0;
            if (InterlockedIncrement(&captured) <= 8)
                Log("[ghost] captured RequestLocationInventory(a1=0x%p,type=%d,cb=0x%p) [self-contained]",
                    reinterpret_cast<void*>(a1), a3, reinterpret_cast<void*>(cb));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // bad pointer: keep the last good snapshot
        }
    }
    g_origReqLocInv(a1, r15, a3, cb);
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

// One refresh round per ghost id. Replays the exact RequestLocationInventory args the engine used
// on zone entry (captured by Hook_RequestLocationInventory), which re-reads locationId/ownerId from
// the player, re-enters our ctor hook and enqueues a fresh QueryInventory with ghostId. Stops on
// ctor ACK or after g_maxTries attempts. No packet swallowed, no id forged, no UI touched.
void RefreshTick(uint64_t ghost, DWORD now) {
    if (!g_refresh || !g_origReqLocInv) return;
    if (!InterlockedCompareExchange(&g_locSnapValid, 0, 0)) return;  // no engine args captured yet

    if (ghost != g_roundGhost) {                 // fresh (or re-spawned) ghost: new round
        g_roundGhost   = ghost;
        g_roundSwaps   = g_ctorSwaps;
        g_tries        = 0;
        g_phase        = kPhaseIdle;
        g_roundDone    = false;
        g_gaveUpLogged = false;
        Log("[ghost] refresh round started for ghost=0x%llx (ack=%ld, confirm=%ums x%d)",
            static_cast<unsigned long long>(ghost), static_cast<long>(g_roundSwaps),
            g_confirmMs, g_maxTries);
    }
    if (g_roundDone) return;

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
        if (waited < g_confirmMs) return;        // inside the confirmation window
        if (g_tries >= g_maxTries) {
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
        if (g_tries >= g_maxTries) {
            if (!g_gaveUpLogged) {
                g_gaveUpLogged = true;
                Log("[!] ghost: refresh gave up after %d tries, no ctor ACK - cache left as-is", g_tries);
            }
            g_roundDone = true;
            return;
        }
    }

    // Replay straight from the global snapshot -- do NOT copy to a local: the normalised pointers
    // inside r15 are self-references into g_locSnap.r15 and would dangle in a stack copy.
    ReqLocSnapshot& s = g_locSnap;
    const uintptr_t cb = reinterpret_cast<uintptr_t>(s.cb);
    g_ackAtCall = g_ctorSwaps;                   // snapshot BEFORE the call: it can ACK inline
    g_callTick  = now;
    ++g_tries;
    g_phase = kPhaseAwait;
    __try {
        g_origReqLocInv(s.a1, reinterpret_cast<uintptr_t>(s.r15), s.a3, cb);
        Log("[ghost] refresh try %d: replayed RequestLocationInventory(captured@%lu,type=%d,cb=0x%p) "
            "fired, confirming %ums", g_tries, s.tick, s.a3, reinterpret_cast<void*>(cb), g_confirmMs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_phase = kPhaseIdle;
        Log("[!] ghost: RequestLocationInventory replay faulted; refresh left as-is");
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

    // Refresh plumbing: detour RequestLocationInventory (0x43C39F0) ONLY to deep-copy its 4 args
    // whenever a Location query goes through. Unlike RequestInventoryData this is called on zone
    // entry, so we get a snapshot immediately; once the ghost is alive RefreshTick replays it and
    // the ctor hook swaps ownerId to ghostId. No forged id, no swallowed packet, no UI touch.
    if (g_refresh) {
        uint8_t* rd = base + kReqLocInvRva;
        if (memcmp(rd, kReqLocInvPrologue, sizeof(kReqLocInvPrologue)) == 0) {
            if (HookFunction(rd, sizeof(kReqLocInvPrologue), reinterpret_cast<void*>(&Hook_RequestLocationInventory),
                             reinterpret_cast<void**>(&g_origReqLocInv)))
                Log("[+] ghost: RequestLocationInventory detour installed at 0x%p (RVA 0x43C39F0, capture args)",
                    static_cast<void*>(rd));
            else
                Log("[!] ghost: RequestLocationInventory detour install failed - refresh unavailable");
        } else {
            Log("[!] ghost: RequestLocationInventory prologue mismatch at 0x%p - refresh unavailable",
                static_cast<void*>(rd));
        }
        Log("[+] ghost: refresh armed via RequestLocationInventory replay, confirm %ums x%d",
            g_confirmMs, g_maxTries);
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
