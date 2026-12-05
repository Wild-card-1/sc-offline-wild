#pragma once
// rc36 VERIFICATION PROBE (temporary, remove once the log answers).
//
// The swap store used to be skipped when the Retrieve give-up guard fired before RunPadSpawns
// reached StoreOccupantForSwap, and the only thing the logs showed for that window was "nothing
// happened for 25 s". That is not an answer, and this probe does not guess one:
//
//   * Ping() is called at four points of the game thread's tick chain, so the log says which stage
//     the thread last reached (tick entry / legacy ticks / before ProcessFleet / after it);
//   * a watchdog thread notices when no ping arrives and samples that thread's RIP every 200 ms, so
//     the log names the module+offset the thread is actually sitting in, as a sequence.
//
// No line budget and no per-stall cap (rc36b): a stall during loading used to spend the whole
// budget and leave the gameplay window unrecorded. Only the starvation line is rate limited, since
// it describes a state that can persist rather than an event.
namespace stall_probe {

// stage 1 = OnMainThreadTick entry, 2 = RunLegacyTicks entry, 3 = before ProcessFleet,
// 4 = ProcessFleet returned. Game thread only; must stay cheap (it runs on every window message).
void Ping(int stage);

}  // namespace stall_probe
