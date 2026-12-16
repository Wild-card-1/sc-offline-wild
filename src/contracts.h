#pragma once
#include "common.h"

void ResolveContractsApi(const Section& text, const Section& rdata);
void ProcessContracts();

// For the contracts built-in. Game thread.
bool ContractsReady();   // the mission system and the contract broker's reply were found
void RecordContractDeath(uint64_t id); // all-actor death event; unknown id 0 is ignored
void SaveContractsWalletAtExit();      // game.exit: flush queued wallet deltas to the SQL ledger
// Apply a wallet change (shop buy/sell, rewards) through the engine and record it in contracts.db's
// wallet_ledger. `currency` 1 = aUEC. Safe from any thread; the sqlite write is drained on game tick.
bool WalletApply(int64_t delta, int currency = 1, const char* reason = "wallet");
struct ContractsStatus {
    int known = 0;            // contract definitions read (0 until they're listed, 15 s after you spawn)
    int listed = 0;           // of those, offered in the mobiGlas
    int running = 0;          // accepted contracts running now
    int starting = 0;         // accepted, mission still being built
    long long wallet = -1;    // your aUEC, or -1 when the wallet can't be read
};
ContractsStatus ReadContractsStatus();

// How many contracts we accepted are still alive (a row in the player's mission log). This is the
// "a contract is running" figure the trespass lease is refreshed from: Courier and every scripted
// contract count too, because the exemption is about the visit, not about who drives the mission.
int ContractsLiveCount();
