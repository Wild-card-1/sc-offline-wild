// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

// Verification branch (verify-cargo-location) only.
//
// The cargo_test panel plugin can spawn entities itself through the public spawn.entities service,
// but there is no public stow service: a stow into the ghost container only exists inside the host
// (shop_local.cpp). This tiny game service is the bridge. The plugin discovers it with
// api->query_service("game.cargo_test", 1) and calls grant() from a game-thread task.
//
// ABI: a plain C vtable. `size` must be at least sizeof(sc_cargo_test_v1); keep fields additive.
#define SC_CARGO_TEST_NAME    "game.cargo_test"
#define SC_CARGO_TEST_VERSION 0x00010001u  // 1.1: +stats

struct sc_cargo_test_v1 {
    uint32_t size;
    uint32_t _pad;
    // Game thread only. Spawn one entity of `entityClass` and stow it into the ghost container.
    // Returns 1 on success, 0 otherwise; writes a short Chinese status line into `out`/`outSize`.
    int (*grant)(const char* entityClass, char* out, uint32_t outSize);
    // Any thread. 1 while the ghost container is ready to accept items.
    int (*ready)(void);
    // 1.1: how many times the ghost capacity hook fired / faulted (diagnostics).
    void (*stats)(uint32_t* applied, uint32_t* faults);
};

#ifdef __cplusplus
namespace sc_offline::cargo_test_service {
// Called from StartHostKit() before offline_host::Start() loads plugins. Safe to call twice.
void Install();
// Called on host shutdown; withdraws the service.
void Shutdown();
}  // namespace sc_offline::cargo_test_service
#endif
