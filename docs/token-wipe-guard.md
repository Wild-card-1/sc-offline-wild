# The token wipe guard (re-assert) — role judgment

Date: 2026-12-03. Analysis only; no code changed. Evidence: five in-game sessions
(12:19 / 12:24 / 13:22 / 16:51 / 17:18 local) plus the Hex-Rays pass over
`ChangeTokenState` (RVA `0x50D2FB0`) and `OnVehicleSpawnCancelled`
(`sub_1451B3F80`, RVA `0x51B3F80`).

## What the guard does

`ChangeTokenStateHook` (services.cpp) keeps two filters in front of the engine's
`ChangeTokenState(atc, token**, newState, ownerId, vehicleId, ...)`:

1. **Ghost-Reserved guard** — if the token is already `Free` with no vehicle and
   the call wants `Reserved` with no vehicle, the call is dropped entirely.
2. **Wipe guard (re-assert)** — if the token currently holds a vehicle
   (`state` 4 or 6, `vehicle != 0`) and the call would keep a non-Free state while
   erasing a field (`vehicle == 0`, or `owner == 0` while the token has an owner),
   the call is rewritten field by field: keep the token's state (Occupied stays
   Occupied), keep the owner when the caller passed 0, keep the vehicle when the
   caller passed 0, then forwarded to the original function.

Pass-through matrix (verified against the code and the logs):

| Call | Guard behaviour |
|---|---|
| `0 → 6` spawn reserve (veh set) | passes (token not live) |
| `6 → 4` occupy (veh new id) | passes; only re-fills owner if caller passed 0 (rc20) |
| `4 → 4` overwrite rebind (veh new id) | passes (the engine's own native rebind) |
| `4 → 6` cancel with `veh 0` | **blocked, re-asserted** |
| `state 3` (PlayerChangingShip) writes | passes — state 3 is not "live" |
| anything → `Free` | always passes |

## Every firing observed in the five sessions

| Session | Context | Outcome |
|---|---|---|
| 12:24 Store Freelancer | engine's `4 → 6 (veh 0)` blocked; engine never reached its own `ClearToken(Despawned)`; mod had to free manually → the double-release crash (fixed by dropping the extra `ReleaseTokenRef`) | guard + manual free are one mechanism |
| 13:22 rc12 takeover spawn | `wipe blocked 4 -> 6`, re-asserted the **dead stored id** (no P3 rebind existed yet) → token pinned to a stored ship → `matchingVehicleId[0]` → no Store key | harm, but root cause was the missing P3 rebind |
| 17:18.416/.417 | `P3 rebind` ran 1 ms **before** the wipe; because the rebind key was wrong it logged `no Occupied token`, so the re-assert again kept the stored id | same as above; with the fixed key (`93b7a93`) the re-assert snapshot is the live ship, which is exactly what the engine's native path ends up holding |

## Judgment: keep it — it is half of a pair

The two calls the guard blocks are indistinguishable by arguments: both are
`newState = Reserved, vehicle = 0` on an Occupied token.

- *Stale cancel* — an old entity's spawn-cancel arrives after a new ship owns the
  token → blocking is correct; letting it through recreates the original
  "Reserved by nobody" token leak that `token_leak_fix` was written for.
- *Store-despawn cancel* — the engine releasing the pad while storing the ship →
  blocking breaks the engine's own cleanup chain and defers the release to
  `HangarFreePadToken` on the Store success path.

There is no reliable offline follow-up if the `4 → 6` is let through: in the
Freelancer session the engine produced no `ClearToken` after its cancel was
blocked, and a `Reserved` token with no vehicle is unobtainable by
`FindValidToken`. So "just let the engine clean up" is the leak, not a plan.

The working design is therefore **guard + `HangarFreePadToken` as one unit**:
the guard turns the cancel into "stay Occupied", the Store success path frees it
deliberately (`state → Free` always passes the guard). Removing either half
reintroduces a ghost token; removing the guard alone also reintroduces the
original leak.

## Interaction with the ship-swap takeover (step 3)

All writes that matter during `PlayerChangingShip` pass the guard untouched:

- state 3 is not "live", so the swap flow's own token writes go through;
- freeing the old ship's token (`→ Free`) always goes through;
- after the takeover frees the token, any late engine cancel lands on a Free
  token with no vehicle and is dropped by the ghost-Reserved guard.

No bypass flag or window is needed for step 3 as far as this matrix shows. If a
run ever contradicts it, `SCO_ATC_TOKEN_FIX=0` still disables the wipe guard for
a zero-cost A/B test of the pre-fix leak behaviour.

## Field references

- token: state `+0x94`, owner `+0x08`, vehicle `+0x10`; ATC lists `+0x3B8/0x410/0x448`.
- `OnVehicleSpawnCancelled` (`sub_1451B3F80`) is the caller behind the
  `6 + veh 0` shape; `ChangeTokenState` consumes the passed `shared_ptr`
  (`sub_1402C5DD0`) on every exit — callers must supply a `CopyTokenRef` copy and
  never release it again.
