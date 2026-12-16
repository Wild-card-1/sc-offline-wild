#!/usr/bin/env bash
# Compile both game DLLs, verify the ON/OFF identities, and deploy them to the RUN package.
#
#   bash tools/deploy-rust-menu.sh [RUN_DIR]
#
# RUN_DIR defaults to C:/Users/0963/WorkBuddy/spaces/RUN/sc-offline-v0.8.0-rc.2.
# The build dir is _build_rc40 at the repository root (configure with
# -DSCO_BUILD_RUST_MENU_HOST=ON; see docs/build.md and docs/rust-menu.md).
#
# Why this exists: menu=rust makes the launcher install dinput8-rust-menu.dll as the game's
# dinput8.dll. That file MUST be the ON build (SCO_HOST_MENU_CLIENT=ON, carries the Rust menu hook).
# Building only `dinput8` and copying it under both names looks fine but silently loses the Rust
# menu and falls back to ImGui. This script compiles BOTH targets from one configure and refuses
# to deploy unless the two outputs have the right, DIFFERENT identities.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$REPO/_build_rc40"
RUN_DIR="${1:-/c/Users/0963/WorkBuddy/spaces/RUN/sc-offline-v0.8.0-rc.2}"

CLI_BIN="$BUILD/bin/Release"
SRC_DLL="$CLI_BIN/dinput8.dll"
SRC_RUST="$CLI_BIN/dinput8-rust-menu.dll"

OFF_MARK='needs the Rust launcher and its game DLL'   # only in the OFF build (src/menu.cpp, #ifndef SCO_HOST_MENU_CLIENT)
ON_MARK='rust menu %s started'                        # only in the ON build (src/menu_rust.cpp)
ON_MARK2='dispatch_events faulted'                    # only in the ON build

die() { echo "[!] $*" >&2; exit 1; }
say() { echo "[+] $*"; }

[ -f "$BUILD/CMakeCache.txt" ] || die "no CMake cache at $BUILD; configure first with -DSCO_BUILD_RUST_MENU_HOST=ON"
grep -q '^SCO_BUILD_RUST_MENU_HOST:BOOL=ON' "$BUILD/CMakeCache.txt" || die "SCO_BUILD_RUST_MENU_HOST is not ON in $BUILD/CMakeCache.txt"

# MSBuild chokes when both HTTPS_PROXY and https_proxy are set (case-insensitive key collision,
# MSB6001). Drop the lowercase spellings; the uppercase ones still reach the compiler/linker.
say "compiling dinput8 (OFF) and dinput8_rust_menu (ON) ..."
env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
    cmake --build "$BUILD" --config Release --target dinput8 dinput8_rust_menu --parallel

[ -f "$SRC_DLL" ] || die "missing $SRC_DLL"
[ -f "$SRC_RUST" ] || die "missing $SRC_RUST"

has() { grep -a -q -F "$1" "$2"; }
count() { grep -a -c -F "$1" "$2" || true; }

# OFF build: classic menu, no Rust hook.
has "$OFF_MARK" "$SRC_DLL"   || die "dinput8.dll is not the OFF build (missing classic-menu marker)"
! has "$ON_MARK" "$SRC_DLL"  || die "dinput8.dll unexpectedly carries the Rust menu hook"
! has "$ON_MARK2" "$SRC_DLL" || die "dinput8.dll unexpectedly carries the Rust menu hook"

# ON build: Rust menu hook present, classic-only fallback line absent.
has "$ON_MARK" "$SRC_RUST"   || die "dinput8-rust-menu.dll is NOT the ON build (no Rust hook) - this is the ImGui-fallback bug"
has "$ON_MARK2" "$SRC_RUST"  || die "dinput8-rust-menu.dll is NOT the ON build (no dispatch_events marker)"
! has "$OFF_MARK" "$SRC_RUST" || die "dinput8-rust-menu.dll is the OFF build - this is the ImGui-fallback bug"

# The two targets must differ byte-for-byte. Identical hashes are the failure mode this guards.
SHA_DLL="$(sha256sum "$SRC_DLL" | cut -d' ' -f1)"
SHA_RUST="$(sha256sum "$SRC_RUST" | cut -d' ' -f1)"
[ "$SHA_DLL" != "$SHA_RUST" ] || die "both builds have the same sha256 ($SHA_DLL) - a wrong build is being copied under both names"

say "verified: dinput8.dll OFF ($SHA_DLL), dinput8-rust-menu.dll ON ($SHA_RUST)"

[ -d "$RUN_DIR" ] || die "RUN_DIR not found: $RUN_DIR"
grep -q '^menu = rust' "$RUN_DIR/sc-offline.ini" || die "RUN_DIR/sc-offline.ini does not say 'menu = rust'; set it first or this deploy has no effect"

STAMP="$(date +%Y%m%d-%H%M%S)"
for f in dinput8.dll dinput8-rust-menu.dll; do
    [ -f "$RUN_DIR/$f" ] && cp -v "$RUN_DIR/$f" "$RUN_DIR/$f.bak-deploy-$STAMP"
    cp -v "$CLI_BIN/$f" "$RUN_DIR/$f"
done

# Post-deploy check: hashes must match the build outputs and still differ from each other.
[ "$(sha256sum "$RUN_DIR/dinput8.dll" | cut -d' ' -f1)" = "$SHA_DLL" ] || die "deployed dinput8.dll hash mismatch"
[ "$(sha256sum "$RUN_DIR/dinput8-rust-menu.dll" | cut -d' ' -f1)" = "$SHA_RUST" ] || die "deployed dinput8-rust-menu.dll hash mismatch"

say "deployed to $RUN_DIR"
say "dinput8.dll           $SHA_DLL  (OFF / classic)"
say "dinput8-rust-menu.dll $SHA_RUST  (ON / Rust menu)"
say "on next Play, mod.log should contain: [menu] rust menu <version> started (SC_OFFLINE_MENU=rust)"
