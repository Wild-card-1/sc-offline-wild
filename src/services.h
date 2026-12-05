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
// instance is still being brought up; the caller drops it once the pad is really empty (a manual
// Store finished, or the engine cleared the pad token after a take-off), and the engine then
// reclaims the instance on its own. Nothing here counts, calls into the engine or touches a token.
// The hangar instance GEID the bubble hook last wrote (0 = none yet).
uint64_t HangarLastInstance();
// Drop the rc11 keep for exactly this instance, so the engine may tear it down. Returns true only
// when a keep was actually cleared (the caller uses that to re-arm the leave trigger after a Store).
bool HangarReleaseKeep(uint64_t instance);
// rc33: register the landing-area interior ref for the leave-zone teardown trigger. Call after the
// ship has spawned and its pad token has been rebound to the new vehicle; ref = 0 keeps the feature
// dormant, same as before.
void HangarRegisterLeaveWatch(uint64_t instance, uint64_t interiorRef);
// rc34: give the already-armed leave trigger a second chance after the Store path cleared a keep
// that was never cleared by an inside event. No-op when there is no watch for this instance.
void HangarRearmLeaveWatch(uint64_t instance);
