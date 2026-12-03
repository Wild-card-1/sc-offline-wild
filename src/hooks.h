#pragma once
#include "common.h"

extern bool g_hooksInstalled;

void InstallHooks();
void LogHooks();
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
// ATC: one place that decides which pad a request gets (token lists at ATC+0x3B8/0x410/0x448, pad id
// at token+0x00, state at +0x94). Shared by retrieve and arrival. Lives in hangar_manager.cpp /
// hangar_manager.h; call after InstallAtcCommunicationFix() so the arrival gate sits inside its
// detour.
void InstallHangarManager();
// ATC: leaves the pad as a TakeOffRequest. The hangar "leave pad" action is routed through the
// landing body, which hard-codes requestType 1, so the queue and the comms panel both say Landing.
// Rewrites 1 -> 2 in the shared request builder while the player owns the Occupied pad token.
// Lives in hangar_takeoff_fix.cpp; call after InstallHangarManager().
void InstallHangarTakeoffFix();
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
