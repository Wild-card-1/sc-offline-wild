#pragma once

// SCO_* gate switches straight out of sc-offline.ini.
//
// The launchers are supposed to hand these to the game as environment variables, but they do not
// agree on it: the C++ launcher passes every `SCO_` key through, the Rust launcher writes only its
// own fixed SC_OFFLINE_* block and would leave SCO_CONTAINER_PERSIST, SCO_ITEM_DROP and the rest
// unset. Reading the ini here makes the switches work with either launcher, and with a launcher
// that sets them too (an existing value always wins).
//
// Called once at the very top of StartOffline, before any module reads a gate.
void ApplyIniEnv();
