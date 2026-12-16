#pragma once
#include "common.h"

extern bool g_hooksInstalled;

void InstallHooks();
void LogHooks();
// Read-only probe of AddCreateInventories (0x140DEA560 / RVA 0xDEA560): logs every call's config
// range and the first eight configs, then forwards the untouched range. The type=3 Location
// injection that lived here was retired on 2026-12-07 - the engine builds the player's location
// container itself (see the comment above the detour). Call after InstallHooks().
void InstallCreateInventoriesProbe();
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
// Stow: two independent byte patches, both about "drag an item into a container" offline.
//   Site 1 (0x43C54A2) turns AsyncStowEntity's "is this a dedicated server?" conditional jump into
//     an unconditional one, so the body runs. The global flag byte is left untouched.
//   Site 2 (0x43C6AA9) drops the "inventory kind != 2" branch in the stow worker (sub_1443C6940),
//     so any stow whose InventoryContainerComponent resolves takes the local snapshot path - the
//     same path the backpack already uses - instead of the persistence path that needs a server.
// Lives in stow_gate_fix.cpp; call after InstallAtcCommunicationFix().
void InstallStowFixes();
// Stow probe (read-only): detours six bytes of sub_1443C6940 at 0x43C6A27 (mov rbx,[rax]; test
// rbx,rbx) to log the resolved stow-target entity, its vtable, the InventoryContainerComponent
// slot and the component pointer, then re-executes those instructions and continues at 0x43C6A2D
// with the flags the following `jz` needs. Behaviour is unchanged; it answers whether the Location
// inventory's entity actually carries the component. Lives in stow_component_probe.cpp; call after
// InstallStowFixes(). SCO_STOW_PROBE=0 skips it.
void InstallStowComponentProbe();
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
// Reverse lookup by the immutable ships.txt name; -1 if never issued. Any thread. This is the
// persistent identity a stored-ship row keeps (no synthetic runtime vehicle id is stored).
int FleetShipIndexOfName(const char* name);
// Stable 16-byte class guid of that fleet slot; false when the id was never assigned.
bool FleetShipGuid(int shipId, uint64_t guid[2]);
