#pragma once

// Offline crime gate (plan C, own file so it can be switched off on its own).
// SCO_CRIME_OFFLINE=0 disables the whole file; default is on.
//   * CLawComponent::PlayerHasArrestCrime -> false
//   * SCEvt_Law_AddCrimes dropped (no crime is ever added)
// The fines terminal is NOT touched here (deferred).
void InstallCrimeOffline();
