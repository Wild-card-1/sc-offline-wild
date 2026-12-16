#pragma once
#include "common.h"

using HubFn = uintptr_t(__fastcall*)(uintptr_t service);

uintptr_t StandInHub();
bool SwapHubSlot(HubFn hub, HubFn* real);

// After host resolution, from DllMain. The hangar request with the stand-in hub always; with
// asop = on, the hangar groups of sco/game/asop.h that are ready (hangar.instance, atc.tokens,
// asop.diagnostics).
void ResolveHangarsApi();
void LogHangars();      // one [+] / [!] line per hangar feature, for LogStartup
void SetHangarCaps();   // the same readiness as capabilities, for SetFeatureCaps
// Every window message on the game thread, not throttled: a loading thread may be waiting for it
// to run a hangar continuation (services.cpp, rc7).
void ProcessHangars(DWORD now);

// Read-only: the IIM component pointer for the hangar this session last created, using the same
// IimGetEntity(iim) + vtbl[0x390] lookup that queues the hangar instance. 0 = never saw one, the
// entity is gone, or the type word isn't registered. No state is written.
uintptr_t HangarIimComponent();

// rc11 keep, per hangar instance. The keep only suppresses the engine's tear-down check while an
// instance is still being brought up, or while leave-store holds a pad that still has a ship on it;
// the caller drops it once the pad is really empty (a manual Store finished, the engine cleared the
// pad token after a take-off, or leave-store stored the ship), and the engine then reclaims the
// instance on its own. Nothing here counts, calls into the engine or touches a token.
// The hangar instance GEID the bubble hook last wrote (0 = none yet).
uint64_t HangarLastInstance();
// Drop every keep for exactly this instance (both the "created" keep and leave-store's "occupied"
// hold), so the engine may tear it down. Returns true only when a keep was actually cleared.
bool HangarReleaseKeep(uint64_t instance);
// rc33: register the landing-area interior ref for the leave-zone teardown trigger. Call after the
// ship has spawned and its pad token has been rebound to the new vehicle; ref = 0 keeps the feature
// dormant, same as before. rc39: a refresh never re-arms anything and never clears a known ref.
// rc40: a landing also calls this on the pad's own instance once the ship is back on it. A new
// watch seeds `inside=true`, as in rc39 -- the outside edge that arms the 120 s hold comes from the
// player being in the lobby when a retrieved ship spawns; a landing registers after the ship is on
// the pad with the player inside, so no false edge is fired there.
void HangarRegisterLeaveWatch(uint64_t instance, uint64_t interiorRef);
// rc40: a real hangar request drops the running leave sweep so an in-flight request can never be
// torn down by it. Keeps and watches are untouched. Still used by the RETRIEVE path: its 120 s
// round starts from the spawn-time outside edge, which is the intended lobby-retrieve behaviour.
// Safe to call from the game thread; the sweep reads it on the same thread. Idempotent.
void HangarSuspendLeaveStore();
// rc41: LANDING requests clear first, then immediately arm a fresh 120 s round from the request
// tick. The round is pending until a leave-watch exists; entering a pad cancels it as usual, while
// never entering still lets the sweep store/close the pad at the mark. Game thread only.
void HangarRearmLeaveStoreOnRequest();
