#pragma once
#include "common.h"

// Trespass exemption (v6.1). While any contract we accepted is running, entering a trespass area
// must not count as trespassing: the offline mission has no security-clearance token to hand out
// (the HaulCargo templates carry EmptyMission.xml, and even Courier gets shot at), so the admission
// test CTrespassAreaComponent makes -- sub_141A957C0 -- answers "not trespassing" for the whole run.
// The exemption is not a lease and has no separate timer. Three rules, in this order:
//   1. a contract is running -> exempt, for as long as it runs (no deadline at all);
//   2. it finished/abandoned -> exempt for another kGraceMs, starting at that moment;
//   3. another one starts inside those kGraceMs -> the remainder is dropped, rule 1 applies again.
// With no contract running and no grace left, the admission test runs exactly as the game wrote it.
// Switch: SCO_TRESPASS_EXEMPT=0 (never exempt), SCO_TRESPASS_GRACE=<seconds> (default 600).
void TrespassExemptInstall();
// Game-thread tick: hand it how many contracts are running right now.
void TrespassExemptTick(int runningContracts);
// True while exempt (read from the admission hook, possibly not on the mod thread).
bool TrespassExemptActive();
// Diagnostics for the menu/log: grace seconds left (0 while a contract is running or after it).
DWORD TrespassExemptSecondsLeft();
int   TrespassBlockedSinceExemptStart();
