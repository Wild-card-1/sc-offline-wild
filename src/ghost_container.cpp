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
// Scope: only locationId 1105811199 (Orison). Every other location passes through untouched.
// Switches: SCO_GHOST_CONTAINER=0 disables both halves; SCO_GHOST_DEPTH=<metres> (default 100);
//           SCO_GHOST_LOC=<decimal locationId> (default 1105811199).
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

constexpr uint32_t kDefaultLoc   = 1105811199u;   // Orison, from Game.log Inventory[...:Location:1105811199]
constexpr double   kDefaultDepth = 100.0;         // metres below the player (zone-local z)

bool       g_enabled  = true;
uint32_t   g_loc      = kDefaultLoc;
double     g_depth    = kDefaultDepth;
bool       g_installed = false;
LocCtorFn  g_origCtor = nullptr;

// ghostId is written on the game thread (tick) and read on whichever thread builds an inventory
// config; publish it atomically and keep it 0 until the entity is really spawned.
volatile LONG64 g_ghostId = 0;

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
    if (GetEnvironmentVariableA("SCO_GHOST_LOC", buf, sizeof(buf)) > 0) {
        const unsigned long v = strtoul(buf, nullptr, 10);
        if (v) g_loc = static_cast<uint32_t>(v);
    }
}

uintptr_t __fastcall Hook_LocationCtor(uintptr_t out, uint64_t owner, uint32_t loc) {
    const uintptr_t r = g_origCtor(out, owner, loc);   // +16=loc, +0=owner, +8=3
    const uint64_t ghost = GhostId();
    if (out && ghost && loc == g_loc) {
        *reinterpret_cast<uint64_t*>(out) = ghost;      // ownerId -> ghost entityId
        static volatile LONG replaced = 0;
        if (InterlockedIncrement(&replaced) <= 8)
            Log("[ghost] ctor loc=%u owner=0x%llx -> ghost=0x%llx out=0x%p",
                loc, static_cast<unsigned long long>(owner), static_cast<unsigned long long>(ghost),
                reinterpret_cast<void*>(out));
    }
    return r;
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
    g_installed = true;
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
    if (ghost && EntityAlive(ghost)) return;   // still streamed-in: nothing to do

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
    Log("[ghost] spawned SCArmoryManager ghost id=0x%llx at z=-%.0fm (loc=%u)",
        static_cast<unsigned long long>(id), g_depth, g_loc);
}
