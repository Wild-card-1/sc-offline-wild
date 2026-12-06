#pragma once
#include "common.h"

extern bool g_hooksInstalled;

void InstallHooks();
void LogHooks();
// P3-2b (rt1, test-only): read-only probes of the offline AddCreateInventories chain
// (0xEB8960 twin + its caller 0xF124E0 + offline batch entry 0xF3BDA0).
void InstallOfflineInventoryProbe();
// D2: detours the entity-graph queue dispatcher so an offline locationId request enqueues instead of
// asserting "Scope should always be Global". Lives in d2_scope_fix.cpp; call after InstallHooks().
void InstallD2ScopeFix();
// ATC pad tokens (owner, pad marker, pad record, and the stale-callback wipe) live inside
// services.cpp's ChangeTokenStateHook: only one detour of 0x50D2FB0 is possible, and a second one
// fails its prologue check and turns the whole rc20-rc22 group off.
// ATC: removes the "ATC pointer == 0 -> skip request" branches and detours the two request bodies,
// so landing / take-off requests leave the client when the offline session has no ATC object.
// Lives in atc_communication_fix.cpp; call after InstallD2ScopeFix().
void InstallAtcCommunicationFix();
bool HookFunction(uint8_t* target, size_t stolen, void* detour, void** original);
uint8_t* NearData(size_t n);
bool MakeCryString(void* out, const char* s);
void FreeCryString(void* s);
const char* RequestShipFromAtc(uint64_t atcEntity, uint64_t player, const char* shipClass);

// Offline fleet ships (ships.txt). Each class receives a never-reused session ID, not a row
// position. Decode either CSCURN qword/byte order; return -1 unless currently issued. Any thread.
int FleetShipIndexOfUrnId(const uint64_t id[2]);
// Historical names remain immutable and valid for the process lifetime, even when unlisted.
const char* FleetShipClass(int shipId);   // nullptr for an ID never assigned
