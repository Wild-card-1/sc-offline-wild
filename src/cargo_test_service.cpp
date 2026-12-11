// SPDX-License-Identifier: GPL-3.0-only
// Verification branch (verify-cargo-location) only. See cargo_test_service.h.
//
// ROLLED BACK 22:36 to the 21:41 "able to enter game" state: this file is now a PURE service
// bridge with NO engine patches. The stow gate nop (22:05) and the capacity detour (22:18-22:30)
// both caused startup crashes and are removed. The two open issues (stow refused / capacity 0/0)
// will be fixed with call-site patches on a clean baseline, one at a time.
#include "cargo_test_service.h"
#include "common.h"
#include "ghost_container.h"
#include "shop_local.h"
#include <sco/host.h>

namespace sc_offline::cargo_test_service {
namespace {

static int Grant(const char* entityClass, char* out, uint32_t outSize) {
    return ShopLocalGrantByName(entityClass, out, outSize) ? 1 : 0;
}

static int Ready() {
    return GhostContainerId() != 0 ? 1 : 0;
}

static void Stats(uint32_t* applied, uint32_t* faults) {
    if (applied) *applied = 0;   // no hook installed on the clean baseline
    if (faults)  *faults  = 0;
}

static const sc_cargo_test_v1 kTable = {
    sizeof(kTable), 0,
    &Grant,
    &Ready,
    &Stats,
};

static bool g_installed = false;

}  // namespace

void Install() {
    if (g_installed) return;
    const sco::Result r = sco::host::ProvideGameService(
        SC_CARGO_TEST_NAME, SC_CARGO_TEST_VERSION, &kTable);
    if (r != sco::Result::Ok) {
        Log("[!] cargo_test: could not publish %s (%s); the verification panel will be unavailable",
            SC_CARGO_TEST_NAME, sco::ResultName(r));
        return;
    }
    g_installed = true;
    Log("[+] cargo_test: published %s (verification branch; spawn-by-name -> ghost container)",
        SC_CARGO_TEST_NAME);
}

void Shutdown() {
    if (!g_installed) return;
    (void)sco::host::WithdrawGameService(SC_CARGO_TEST_NAME);
    g_installed = false;
}

}  // namespace sc_offline::cargo_test_service
