// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

// ABI shared with src/cargo_test_service.h (verification branch verify-cargo-location).
#define SC_CARGO_TEST_NAME    "game.cargo_test"
#define SC_CARGO_TEST_VERSION 0x00010001u

struct sc_cargo_test_v1 {
    uint32_t size;
    uint32_t _pad;
    int (*grant)(const char* entityClass, char* out, uint32_t outSize);
    int (*ready)(void);
    void (*stats)(uint32_t* applied, uint32_t* faults);
};
