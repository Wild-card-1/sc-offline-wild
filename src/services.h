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

// rc29: one-shot delayed IIM teardown recheck. The engine's own Relinquish path re-queries
// its record, re-runs TearDownConditionsMet (through our rc11 kept-hangar hook) and tears the
// instance down itself when the engine says the zone is empty. We never touch counts, tokens or
// entities. Schedule replaces the single slot; cancel clears it; tick fires it when due, but only
// while Fleet_RecheckAllowed() says no retrieve/store/swap is in flight. A retrieve click never
// cancels the slot: at fire time a reused pad is skipped instead, so the keep keeps protecting it.
// `instance` 0 falls back to the last instance the bubble hook saw. All game thread.
void HangarScheduleRecheck(DWORD delayMs, const char* why, uint64_t instance);
void HangarCancelRecheck(const char* why);
void HangarTickRecheck(DWORD now);
// The hangar instance GEID the bubble hook last wrote (0 = none yet).
uint64_t HangarLastInstance();
// Drop the rc11 keep for exactly this instance, so the engine may tear it down.
void HangarReleaseKeep(uint64_t instance);
