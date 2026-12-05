#pragma once
// rc36 VERIFICATION PROBE (temporary, remove once the log answers).
//
// The swap store is skipped when the 45 s Retrieve guard fires before RunPadSpawns reaches
// StoreOccupantForSwap, and the only thing the logs show for that window is "nothing happened for
// 25 s". That is not an answer, and this probe does not guess one:
//
//   * Ping() is called at four points of the game thread's tick chain, so the log says which stage
//     the thread last reached (tick entry / legacy ticks / before ProcessFleet / after it);
//   * a watchdog thread notices when no ping arrives and samples that thread's RIP, so the log
//     names the module+offset the thread is actually sitting in.
//
// Nothing here changes behaviour: two relaxed atomics and a GetTickCount per call, and the log
// only grows when something stalls or when the fleet stage is starved.
namespace stall_probe {

// stage 1 = OnMainThreadTick entry, 2 = RunLegacyTicks entry, 3 = before ProcessFleet,
// 4 = ProcessFleet returned. Game thread only; must stay cheap (it runs on every window message).
void Ping(int stage);

}  // namespace stall_probe
