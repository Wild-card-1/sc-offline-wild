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
// Scope: only locationId 1105811199 (Orison). Every other location passes through untouched.
// Switches: SCO_GHOST_CONTAINER=0 disables all three halves; SCO_GHOST_DEPTH=<metres> (default 30);
//           SCO_GHOST_LOC=<decimal locationId> (default 1105811199);
//           SCO_GHOST_NO_TYPECHECK=0 keeps the engine's store type-check (default: bypass).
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

// sub_14627C560 (CSCLocalPlayerPersonalThoughtComponent::UpdateInventory(void)), RVA 0x627C560.
// This is the function behind Game.log's "Update Inventory Location" line: it compares the location
// it resolves now (sub_142E7E9C0) against the one it last recorded at this+0x2BC, and only on a
// difference runs the full path that builds a QueryInventory request -> RequestLocationInventory ->
// sub_1406C3130 (our ctor hook). Entry prologue is eight whole pushes (13 bytes), safe to relocate.
// We hook it only to capture 'this'; the replay below resets +0x2BC so the engine re-runs that path.
constexpr uintptr_t kUpdateInvRva  = 0x627C560;
constexpr uint8_t   kUpdateInvPrologue[13] = { 0x40, 0x55, 0x53, 0x56, 0x57,
                                              0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };
constexpr uintptr_t kLastLocOffset = 0x2BC;   // dword: the location id this component last saw

constexpr uint32_t kDefaultLoc   = 1105811199u;   // Orison, from Game.log Inventory[...:Location:1105811199]
constexpr double   kDefaultDepth = 30.0;          // metres below the player (zone-local z); 100 m streamed out

bool       g_enabled  = true;
bool       g_noTypeChk = true;                    // bypass ProcessStoreItem type-check (offline)
bool       g_gate      = false;                   // swallow the pre-spawn send (OFF: it wedges the queue)
uint32_t   g_loc      = kDefaultLoc;
double     g_depth    = kDefaultDepth;
bool       g_installed = false;
LocCtorFn  g_origCtor = nullptr;

// UpdateInventory: captured 'this' and the original, so the ghost can ask the engine to re-query.
using UpdateInvFn = void(__fastcall*)(uintptr_t self);
UpdateInvFn g_origUpdateInv = nullptr;
volatile LONG64 g_ptComp = 0;      // CSCLocalPlayerPersonalThoughtComponent* (game thread)
using ReqInvFn = double(__fastcall*)(uintptr_t, uintptr_t, int, int, uintptr_t,
                                    uintptr_t, int, uintptr_t, uintptr_t, char);
ReqInvFn   g_origReqInv = nullptr;

// ghostId is written on the game thread (tick) and read on whichever thread builds an inventory
// config; publish it atomically and keep it 0 until the entity is really spawned.
volatile LONG64 g_ghostId = 0;
volatile DWORD  g_lastSpawnTick = 0;   // when the ghost was (re)spawned: grace before re-spawning
volatile DWORD  g_lastCtorTick = 0;    // when the ctor hook last swapped in ghostId (cache refreshed)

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
}

uintptr_t __fastcall Hook_LocationCtor(uintptr_t out, uint64_t owner, uint32_t loc) {
    const uintptr_t r = g_origCtor(out, owner, loc);   // +16=loc, +0=owner, +8=3
    const uint64_t ghost = GhostId();
    if (out && ghost && loc == g_loc) {
        *reinterpret_cast<uint64_t*>(out) = ghost;      // ownerId -> ghost entityId
        g_lastCtorTick = GetTickCount();
        static volatile LONG replaced = 0;
        if (InterlockedIncrement(&replaced) <= 8)
            Log("[ghost] ctor loc=%u owner=0x%llx -> ghost=0x%llx out=0x%p",
                loc, static_cast<unsigned long long>(owner), static_cast<unsigned long long>(ghost),
                reinterpret_cast<void*>(out));
    }
    return r;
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

// Capture the PersonalThought component so the tick can replay UpdateInventory later.
void __fastcall Hook_UpdateInventory(uintptr_t self) {
    if (self) InterlockedExchange64(&g_ptComp, static_cast<LONG64>(self));
    g_origUpdateInv(self);
}

// Once the ghost is really alive, forget the location this component last saw and call the engine's
// own UpdateInventory. It then treats the location as changed and runs the whole QueryInventory ->
// RequestLocationInventory path again; this time sub_1406C3130 runs while ghostId is set, so the
// engine caches the ghost id that GetGridItem and the stow worker both resolve. No fake id, no
// ctor-time spawn, no swallowed packet - just the engine's normal refresh, asked for once.
void ReplayLocationQuery(uint64_t ghost) {
    static DWORD lastReplay = 0;
    const DWORD now = GetTickCount();
    if (now - lastReplay < 2000) return;              // retry at most every 2 s
    const DWORD ctor = g_lastCtorTick;
    if (ctor && now - ctor < 5000) return;            // cache already refreshed moments ago
    const uintptr_t comp = static_cast<uintptr_t>(InterlockedCompareExchange64(&g_ptComp, 0, 0));
    if (!comp) return;
    lastReplay = now;
    __try {
        *reinterpret_cast<uint32_t*>(comp + kLastLocOffset) = 0;
        g_origUpdateInv(comp);
        Log("[ghost] replayed UpdateInventory with the location reset, asking the engine to re-query "
            "loc=%u (ghost=0x%llx)", g_loc, static_cast<unsigned long long>(ghost));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("[!] ghost: UpdateInventory replay faulted; Location cache left as-is");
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
    // at all. The replay below replaces the cached id instead, which needs no gate.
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
        Log("[ghost] inventory-send gate OFF: the first query completes normally, the replay replaces its id");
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

    // Capture the PersonalThought component so the tick can ask for a location re-query.
    uint8_t* upd = base + kUpdateInvRva;
    if (memcmp(upd, kUpdateInvPrologue, sizeof(kUpdateInvPrologue)) == 0) {
        if (HookFunction(upd, sizeof(kUpdateInvPrologue), reinterpret_cast<void*>(&Hook_UpdateInventory),
                         reinterpret_cast<void**>(&g_origUpdateInv)))
            Log("[+] ghost: UpdateInventory detour installed at 0x%p (RVA 0x627C560, captures 'this')",
                static_cast<void*>(upd));
        else
            Log("[!] ghost: UpdateInventory detour install failed");
    } else {
        Log("[!] ghost: UpdateInventory prologue mismatch at 0x%p - replay unavailable",
            static_cast<void*>(upd));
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
        // Ghost is up; make sure the engine's Location inventory cache points at it.
        ReplayLocationQuery(ghost);
        return;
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
