#pragma once

// Offline respawn fixes (plans B + A + self-stored respawn record).
//
// Master gate SCO_RESPAWN_OFFLINE (default on, "0"/"off" disables the whole file):
//   SCO_RESPAWN_HOSPITAL (default on)  plan B: rewrite criminal respawn actions to Hospital (7)
//   SCO_RESPAWN_CVARS    (default on)  plan A: pl_staging.usePersistentRespawning=1 etc.
//   SCO_RESPAWN_PROBE    (default on)  plan A: read-only probes at the respawn-ready boundary
//   SCO_RESPAWN_PERSIST  (default on)  single-row SQLite record + sc-offline.ini spawn_location
void InstallRespawnOffline();
void RespawnOfflineTick();   // game thread, called from the host tick
