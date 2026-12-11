# Freight Elevator and Local Inventory Terminal — Full Technical Report

- Project: `sc-offline` 0.8.0-rc.2 (game build Star Citizen LIVE 4.10.200.58746 / CL 13165946)
- Branch: `verify-cargo-location` → fast-forwarded into `main`; HEAD `08708ed`
- Upstream baseline: `067214d` (corresponds to `main` of `https://github.com/scuba-sc/sc-offline`;
  this checkout now has a `wild` remote pointing at `Wild-card-1/sc-offline-wild`)
- Verification date: 2026-12-11 — all results are **in-game**, not static inference
- Licence: GPL-3.0-only (following upstream)

---

## 1. Summary

In offline mode, Star Citizen's freight elevator and Location Inventory terminal both rely on an
**online persistence graph service**:

- Store/retrieve ultimately go through `AsyncTransferEntityAggregate` / `AsyncStowEntity`, with the
  server writing entities and `STOWED_IN` edges into the EntityGraph;
- the offline graph has **a read channel but no write channel** (all three entry points
  `AsyncMutateEntities` / `AsyncStow` / `AsyncUnstow` were confirmed at 0 hits in Cheat Engine), so
  "1 of 1 succeeded" is a false success — the cargo never actually lands in the graph;
- worse, retrieve needs a **real entity** in the target grid slot. If only snapshot data is moved
  offline, `ValidateAndRepairCargoGrid` cleans it up as an orphan with
  `still has 0 entities stowed`, and the cargo vanishes completely.

This implementation bypasses the persistence graph and keeps the whole flow local, on a
**local snapshot table plus the engine's own attach calls**:

1. create a ghost container entity (class `vgl_backpack_heavy_01_01_01`) as the local ledger for the
   Location Inventory terminal;
2. on store, rewrite the kiosk request's type-3 Location owner to the ghost id and use the engine's
   80 B snapshot batch move;
3. on retrieve, spawn a real cargo entity, attach it to the platform grid with
   `CInventoryContainerComponent::AttachToOpenInventory`, and only then erase the ghost ledger row;
4. a spawned entity is not usable until `RegisterWithExternalSystems` (measured at ~108 ms), so the
   attach runs through a **game-thread tick queue with retries**, mirroring the verification page's
   `ShopLocalDrainPending` structure.

Result: store 1 / retrieve 1, store 3 / retrieve 3, and consecutive retrieves all pass in game; the
cargo is visible and grabbable, the platform raises and lowers normally, and nothing is lost.

---

## 2. Feature areas and file responsibilities

| Feature area | Entry point | Main files | Role |
|---|---|---|---|
| Local inventory terminal (Location Inventory) | Opening the Location grid | `src/ghost_container.cpp/.h` | Spawn the ghost container, rewrite the type-3 Location ownerId, intercept the inventory ctor, local snapshot store/erase, kick kiosk panel content requests |
| Local purchase / verification page | Confirm purchase, cargo_test panel | `src/shop_local.cpp/.h`, `src/cargo_test_service.cpp/.h`, `tools/test-plugins/cargo_test/*` | Spawn items from EntityClassGUID, stow into the ghost container, fake the success popup; the verification page is used for single-item spawn + deferred stow |
| Freight elevator chain | Kiosk panel store/retrieve | `src/elevator_chain.cpp/.h` | Local-authority pre-pass, request/response pump, platform lower/raise, `UnstowEntities`, synthesize `OnUnstowCompleted` |
| Retrieve entity creation | Kiosk retrieve | `src/elevator_take.cpp/.h` | Spawn the cargo entity, delayed-attach queue, erase the ghost row on success |
| Support | Global | `src/spawner.cpp/.h`, `src/dllmain.cpp`, `src/hooks.cpp/.h`, `CMakeLists.txt` | Native spawn chain, class registry, handle resolution, tick wiring, build |

---

## 3. Key data structures (reverse-engineered, measured)

### 3.1 SInventoryId (24 B)

| Offset | Meaning |
|---|---|
| `+0x00` | ownerId (8 B). Player GEID / ghost entity id / platform entity id |
| `+0x08` | type (4 B). `3` = Location; also 0 = entity container |
| `+0x0C` | kind |
| `+0x10` | locationId (8 B), e.g. `1105811199` (Orison) |

The engine resolves the container by ownerId through the entity registry; when type=3 and the owner
is not an entity, both reads and writes fall into the persistence stub. The ghost approach swaps a
type-3 owner for a ghost entity id so the engine walks a real container.

### 3.2 80 B snapshot inventory entry

| Offset | Content | Notes |
|---|---|---|
| `+0x00` | EntityId | Cargo entity id; matched against this when erasing |
| `+0x08` | 0 | — |
| `+0x10` | 16 B EntityClassGUID | Turned into a class pointer by class-registry `vtbl[0x18]` |
| `+0x20` | CryString data pointer | Contents are the item id string, e.g. `"1375375"`; length at `data-8` |
| `+0x28` | uint32 qty | Measured to always be 1 |
| `+0x30` | Global pointer | p_n230 |
| `+0x38` | uint64 mass | `0xF4240` = 1,000,000 |

### 3.3 Freight elevator kiosk provider

| Offset | Meaning |
|---|---|
| `+0x1470` | `FreightElevatorKioskServerStateUpdate`: 0 none / 1 close platform / 2 retrieve / 3 store |
| `+0x1488` | Response id, must equal the request id at `+0x13E0` |
| `+0x1490` | Response code: 1 success / 2 accepted |
| `+0x13C0` | Platform entity id (`m_pPlatform`) |
| `+0x12E0` | requester id for stow (restored from `+0x1268` when the panel opens) |

### 3.4 Deferred queues

```
PendingStow  (shop_local.cpp)      : itemId, containerId, label, className[64], queuedAt  (cap 16 / 20 s)
PendingAttach(elevator_take.cpp)   : newId, oldId, dstComp, srcMap, srcCnt,
                                     private copy of entry[80], queuedAt       (cap 32 / 20 s)
```

Both are enqueued on the **game thread** and drained from the tick in `dllmain.cpp`; never cache a
container-component pointer — re-resolve it by id every frame.

---

## 4. Flow sequence

### 4.1 Store (platform → local inventory terminal)

```mermaid
sequenceDiagram
    participant P as Player clicks "Store"
    participant K as kiosk provider
    participant H as Hook_ElevatorTake
    participant E as engine snapshot
    participant G as ghost container

    P->>K: SendRequest(mode=0)
    K->>H: Branch B forward (type3 + no container + loc match)
    H->>H: rewrite dst owner to ghostId
    H->>E: native slot13 transfer
    H->>E: g_snapStow(dstComp, batch[all])
    E->>G: write N 80B entries in one shot
    H->>E: g_snapErase(srcMap, srcCnt, id) per entry
    H->>K: echo respId / code=1, close platform
```

### 4.2 Retrieve (local inventory terminal → platform)

```mermaid
sequenceDiagram
    participant P as Player clicks "Retrieve"
    participant K as kiosk provider
    participant T as elevator_take
    participant S as Spawner
    participant Tick as game-thread tick
    participant E as engine attach

    P->>K: SendRequest(mode=1)
    K->>K: serverState=2 while platform is ClosedIdle
    K->>T: UnstowEntities → Hook_ElevatorTake (src=ghost, dst=platform)
    loop for each selected entry
        T->>S: SpawnEntityClassAt(class, platform position)
        S-->>T: EntityId only (entity not registered yet)
        T->>T: enqueue PendingAttach, keep the ghost row
    end
    K->>K: OnUnstowCompleted → platform raises
    loop every tick
        Tick->>Tick: EntityAlive(newId)?
        Tick->>E: EntityHandleById → AttachToOpenInventory(grid, handle, name)
        E-->>Tick: true → attach writes the 80B entry itself
        Tick->>T: g_snapErase(ghost, oldId) (only after success)
    end
```

**Key invariant**: the ghost row is never erased before a successful attach. Any failure keeps the
entry, so "cargo vanishing" can never happen again.

---

## 5. Reverse-engineering anchors (valid only for game build 4.10.200.58746)

> RVAs are relative to image base `0x140000000`; these are private engine details at the game-pack
> layer, not public SDK contracts.

### 5.1 Attach / position

| Address (IDA VA) | Purpose |
|---|---|
| `sub_1443CBEA0` | `AttachEntityToOpenInventoryContainer` (outer, includes the `vtbl[1960]` authority check) |
| `sub_1443CC470` | `CInventoryContainerComponent::AttachToOpenInventory(IEntityPtr, CryStringT<char>)` (inner, **no** authority check, writes the 80 B entry itself at the tail) |
| `sub_1403D2B20` | Get container transform: `→ +56 → +0x10` three floats |
| `sub_1443B7640` | `GetGridItem` |
| `sub_1443AA900` | snapshot batch stow |
| `sub_1403FD040` | snapshot erase by EntityId |
| `sub_14040E4E0` | lazy get of the container holder |

### 5.2 Elevator chain

| Address | Purpose |
|---|---|
| `sub_145246020` | `UnstowEntities` |
| `sub_1451B3850` | `OnUnstowCompleted` (single arg RCX = provider) |
| `sub_145150390` | response pump |
| `sub_1451FE080` | close platform / lower |
| `sub_145250790` | write serverState |
| `sub_145246020` | entity transfer for retrieve |
| `sub_1443C6940` | stow worker |

### 5.3 Globals and slots

| Name | Value | Meaning |
|---|---|---|
| `qword_149E68B88` | RVA `0x9E68B88` | **Entity id registry**; `vtbl[296]` turns an id into an entity handle (only registered entities resolve) |
| entity system | `vtbl[0xC0]` | class registry; `vtbl[0x18]` GUID → class pointer |
| entity system | `vtbl[0x120]` | id → raw entity pointer |
| entity system | `vtbl[0x128]` | id → `IEntityPtr` handle (with tag bits); **only this resolves a freshly spawned entity** |
| `qword_14A01A700` | — | offline EntityGraph store: `+0x38` query vtable / `+0x58` in-memory graph / `+0x90` request queue |
| `qword_14A1D7E78+0xDE0` | — | InventoryManager |
| `qword_148031B98` | `"STOWED_IN"` | persistence edge name |

Edge types: ATTACHED_TO(11)→1, STOWED_IN(9)→2, REFERENCES(10)→3.

### 5.4 The two registries must not be mixed up

- `qword_149E68B88` is the **entity id** registry; feeding a 16 B EntityClassGUID to its `vtbl[296]`
  yields a small integer (this is where the early v24 `class 0x2954d6` came from).
- GUID → class must go through `entitySystem->vtbl[0xC0]` to get the class registry, then
  `registry->vtbl[0x18](&guid16)` (the same path the shop uses to buy).
- A class object lives on the **heap**; only its vtable is inside the image. The check must be
  `InImage(*(uintptr_t*)obj)`, not `InImage(obj)` (the v25 bug).

---

## 6. Failure evolution and root causes (v20 → v28)

| Version | Symptom | Root cause | Fix |
|---|---|---|---|
| v20 | kiosk panel stuck at "transferring" | Response fields `+0x1470/+0x1488/+0x1490` semantics wrong; `OnUnstowCompleted` never fired | local-authority pre-pass, response pump |
| v21 | platform lowers then raises again; stored items disappear | pump cleared in-flight to settled; dst assembled by requester into a type-3 Location persistence stub | pump keeps the fields; Branch B rewrites dst owner to ghostId |
| v22 | retrieve does nothing | authority only calls `UnstowEntities` in ClosedIdle | retrieve mirrors store; Branch B id rewrite extended to both src and dst |
| v23 | platform stuck in ClosedIdle | `sub_145246020` waits for a network receipt that never arrives offline | proactively call `sub_1451B3850(provider)` to synthesize the completion callback |
| v24 | platform empty after retrieve, cargo vanishes | only snapshot data moved, no entity created → `AsyncQueryEntities result was empty` → `still has 0 entities stowed` cleaned up as orphan | spawn a real entity + engine attach; keep the ghost row on failure |
| v25 | `class 0x2954d6` is not a pointer | GUID was fed to the entity id registry | use the class registry `vtbl[0x18]` instead |
| v26 | class discarded by its own validation | class object is on the heap, but the check was written as `InImage(obj)` | check `*(qword*)obj` instead |
| v27 | `spawned ... but the registry will not resolve it` | a one-byte CE hotfix of the v25 check exposed a second failure: the id registry does not recognize a freshly spawned entity | add `EntityHandleById()` (0x128 → 0x120) |
| v28 | `alive 0` | spawn only returns an id; the entity does not really exist until `RegisterWithExternalSystems` ~108 ms later. Resolving + attaching in the same call always hits this window | **mirror the verification page's queue structure**: spawn → enqueue; in the tick wait for alive → attach → erase the ghost row only on success |

---

## 7. In-game verification (2026-12-11, v28)

Key lines from `data/mod.log`:

```
21:06:02.432 [take] spawned 0x2e912bb18d for entry 0x2e912bb0e9, queued attach to grid 0x317bd005568
21:06:02.432 [ghost] take: spawn+queue 1 / 1 onto grid 0x317bd005568 (kept 0, miss 0)
21:06:02.632 [take] attached entry 0x2e912bb0e9 -> entity 0x2e912bb18d ... after 187 ms (handle via 1)

21:07:34.854 [take] spawned 0x2e912bb378 ... queued attach ...
21:07:34.854 [take] spawned 0x2e912bb379 ... queued attach ...
21:07:34.855 [take] spawned 0x2e912bb37a ... queued attach ...
21:07:35.044 [take] attached entry 0x2e912bb283 -> entity 0x2e912bb378 ... after 187 ms (handle via 1)
21:07:35.045 [take] attached entry 0x2e912bb282 -> entity 0x2e912bb37a ... after 187 ms (handle via 1)
21:07:35.045 [take] attached entry 0x2e912bb284 -> entity 0x2e912bb379 ... after 187 ms (handle via 1)

21:07:53.833 [ghost] take: moved 3 / 3 in one batch (miss 0) dst 0x5c6900040c0 mass 0 -> 3000000

21:08:02.530 [take] attached entry 0x2e912bb378 -> entity 0x2e912bb37c ... after 203 ms (handle via 1)
21:08:02.531 [take] attached entry 0x2e912bb379 -> entity 0x2e912bb37d ... after 203 ms (handle via 1)
```

Coverage: 1→1, 1→1, 3→3, 2→2, all `handle via 1`, all `kept 0`. No `attach refused`,
`never became alive`, or `queue full`. The platform raises/lowers normally and cargo is visible and
grabbable on the grid. spawn→attach took 187–203 ms, consistent with the ~108 ms registration delay
plus the 100 ms tick granularity.

---

## 8. Build, deployment, and switches

```bash
# --config Release must be explicit, otherwise the output lands in bin/Debug
env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  cmake --build _build_rc40 --target dinput8_rust_menu --config Release -j 8
```

- Artifact: `_build_rc40/bin/Release/dinput8-rust-menu.dll`
- v28 SHA256: `1792d3c60a217c2b3f65748f945e3ebc3035563375f9b9af8cbb3234649cdeac`
- Deployment path: `RUN/sc-offline-v0.8.0-rc.2/dinput8-rust-menu.dll` (the Rust-menu build is
  installed as `dinput8.dll` by `sc-offline.exe`)
- Switches: `SCO_ELEV_CHAIN`, `SCO_SHOP_LOCAL`, `SCO_SHOP_HINT` (on by default, `=0` to disable)

---

## 9. Known limitations

1. **A single entry with `qty > 1` still spawns only one entity.** All observed entries had qty 1, so
   this was never triggered; a row with qty=N would produce only one item.
2. The `PendingAttach` queue is capped at 32; entries beyond that keep their ghost row but are not
   retrieved (no cargo loss). The per-request entry cap is 512.
3. The hardcoded game addresses are valid only for build 4.10.200.58746; a game update requires
   re-scanning signatures/slots.
4. When the platform grid is full, `AttachToOpenInventory` refuses; the entry is kept and logged as
   `attach refused`.
5. The shop purchase dialog does not close automatically (`sub_145217310` returns immediately
   offline) — a known leftover unrelated to this project.
6. Not part of officially supported gameplay; for offline local play only.

---

## 10. What to know before upstreaming (issue / PR)

`sc-offline`'s [AGENTS.md](https://github.com/scuba-sc/sc-offline/blob/main/AGENTS.md) states
explicitly:

- "Calling raw memory offsets, pattern scans, or hardcoded `vt[slot]` dispatches inside `plugins/*`
  or `src/*` because `sco-core` lacks a service or method" is a case that should be
  **extracted and upstreamed to the sco-core SDK**;
- "Keep the layer boundary. Product and plugin features consume the SDK; proposals for missing
  engine primitives belong in sco-core";
- PRs require one concern per PR, precise evidence (build number, SDK archive, commands and
  results), and a clear distinction between static resolution, synthetic tests, CI and in-game
  runs; opening a PR means agreeing to GPL-3.0-only.

The bulk of this implementation is exactly hardcoded addresses and `vt[slot]` calls in `src/*`.
Therefore:

- **a direct feature PR to upstream `scuba-sc/sc-offline` has a high chance of rejection** — not
  because of code quality, but because the layering rules do not allow it;
- the compliant path is to extract engine primitives — spawn class-by-GUID, entity id → handle,
  snapshot stow/erase, attach to container — into an `sco-core` game-pack capability, then wire the
  ghost container / elevator chain in as a consumer. That is a much larger effort than the current
  change;
- the practical move is to **open an upstream issue/discussion first** and ask the maintainers
  whether they would accept a game-pack-level implementation. For this session the owner decided
  not to open a PR.

`Pull request/ISSUE_DESCRIPTION.md` has the issue title and body prepared to upstream rules, and
`README_提issue步骤.md` gives the step-by-step instructions.

---

## 11. Accompanying files

These artifacts live in the workspace `Pull request/` folder, not inside this repository:

- `code/`: all files changed relative to upstream baseline `067214d` (original relative paths kept)
- `full-feature.patch`: complete patch from baseline → `7230fb5`
- `last-commit.patch`: patch of the last commit `7230fb5` (also archived in `git-archive/`)
- `ISSUE_DESCRIPTION.md`: issue/Discussion title and body ready to paste into GitHub (current deliverable)
- `README_提issue步骤.md`: steps to open an issue and the materials to prepare
- `PR_DESCRIPTION.md`, `README_提PR步骤.md`: deprecated PR templates, kept for historical reference
- `RELEASE_NOTES.md`: release notes (including the new features)
- `release-package/`: unpacked build artifacts + checksums + report
- `sc-offline-wild-v28-release.zip`: release attachment ready to upload

> The local-only policy and the `pre-push` hook were removed on 2026-12-11 with the repository
> owner's explicit authorization; `main` was pushed to `Wild-card-1/sc-offline-wild` as a
> local-authoritative force update. This English report is committed to the repository root and
> pushed alongside it.
