# OpenTycoonDeluxe

**An autonomous AI railway builder living inside the native C++ core of OpenTTD.**

*Русская версия: [README.md](README.md)*

OpenTycoonDeluxe is an experimental fork of [OpenTTD](https://www.openttd.org/) where the AI that
plans and builds the transport network is not a Squirrel script sitting on top of a narrow API,
but part of the engine itself. It walks the tile map, queries real construction costs, lays
track, digs routes through mountains, spans rivers, sites stations and depots, buys rolling
stock, couples wagons and closes lines into rings — and it writes down every decision it took,
so a human can read the reasoning afterwards instead of guessing.

The long-term target is a **network**, not a single lucky line: several hub-and-spoke lines
sharing stations, surviving an already-built map, on a 1000×1000+ map with real relief and
rivers.

> Status: actively developed. One line is reliable, the second and later lines are the current
> engineering frontier (see [Known limitations](#known-limitations) and [Roadmap](#roadmap)).

![A line closed by the AI builder: a corridor through the forest, a bridge and a running train](docs/screenshots/railway_line.jpg)

---

## Contents

- [Why](#why)
- [What is inside](#what-is-inside)
- [Architecture](#architecture)
- [Observability](#observability)
- [Building](#building)
- [Running the AI](#running-the-ai)
- [Results](#results)
- [Known limitations](#known-limitations)
- [Roadmap](#roadmap)
- [Licence and upstream](#licence-and-upstream)

---

## Why

OpenTTD's built-in AIs are scripts. They see the world through a filtered API, pay scripting
overhead per call, and hide their reasoning inside a black box. This project takes the opposite
route:

1. **The builder is native C++.** It shares the tile map, the command queue and the cost
   queries with the game, so route validation costs microseconds instead of API round trips.
2. **The route is planned before anything is built.** A route that cannot be finished used to
   be discovered half a corridor later, leaving junk rail across the map. Now the whole
   corridor, all station plots, all bridges and the budget are checked first (`PREFLIGHT_*`).
3. **Every decision is auditable.** Structured log lines carry coordinates, the reason, the
   cost and the author of the decision — builder, planner or model.
4. **The planner can be a model, or not.** A deterministic local planner is the fallback; an
   optional HTTP bridge can hand the strategic choice to an LLM (local llama.cpp or an
   OpenAI-compatible proxy). The game never blocks on the network.

---

## What is inside

| Area | State | Notes |
|---|---|---|
| Route search over track tiles | works | A\* with turn costs, crossing protection, water guard, bridge hops with real ramps |
| Preflight of a complete route | works | tiles, bridges, station plots and budget are validated before the first command |
| Station siting | works | flat land only, houses demolished explicitly, portals on platform level, 1–2 tracks |
| Station rollback | works | a failed station is removed tile by tile, no platform tails left behind |
| Depots and branches | works | depot placed on the ring, branch curve chosen from the engine tables |
| Ring closure | works | A→B and B→A corridors, non-stop orders, no reversing on a closed ring |
| Rolling stock | works | loco + wagons bought as one batch, auto-coupled, refit to the line cargo |
| Orders | works | four stop cycle, cargo pinned after insertion (`CmdInsertOrder` rejects refit orders) |
| Loading policy | works | `LoadIfPossible` — a train leaves with what it has instead of waiting forever |
| Experience memory | works | decisions, failures and taboo patterns, surfaced in the AI panel |
| Thought log | works | in-game window listing planner and builder steps |
| LLM planner bridge | optional | HTTP to a local proxy; offline fallback keeps building |
| DX12 display driver | works | `-v win32-dx12`, dirty-rect uploads, screen-space shader effects |
| 3D rolling stock | experimental | OBJ prototypes under `media/models`, not yet wired into the renderer |

---

## Architecture

```
              ┌──────────────────────┐
              │  strategic_planner   │  picks the industry/cargo pair
              │  (native + optional  │  and hands portals to the model
              │   LLM over HTTP)     │  or to the local heuristic
              └──────────┬───────────┘
                         │ decision (action, origin, dest, budget, reasoning)
                         v
              ┌──────────────────────┐
              │   neural_context     │  builds the candidate pair list,
              │                      │  estimates cost, filters blocked
              └──────────┬───────────┘
                         v
   ┌────────────────────────────────────────────┐
   │            neural_builder (C++)            │
   │  preflight → stations → corridors → depots │
   │  → rolling stock → orders → self-check     │
   └───────┬───────────────────────┬────────────┘
           │                       │
           v                       v
   ┌───────────────┐       ┌────────────────┐
   │ experience    │       │  ai_thought_log │
   │ memory        │       │  (in-game UI)   │
   └───────────────┘       └────────────────┘
```

| File | Responsibility |
|---|---|
| `src/ai/neural_builder.cpp` | the builder itself: pathfinder, stations, depots, bridges, rings, rollback, guards |
| `src/ai/strategic_planner.cpp` | pair selection, failed-route memory, cooldowns |
| `src/ai/neural_context.cpp` | candidate generation, cost estimation, affordability |
| `src/ai/neural_bridge.cpp` | async HTTP bridge to the model, local heuristic fallback |
| `src/ai/neural_server_mgr.cpp` | embedded llama.cpp server management |
| `src/ai/experience_memory.cpp` | decisions, failures, taboo rules |
| `src/ai/ai_thought_log.cpp` | ring buffer behind the in-game thought log |
| `src/ai/ai_challenge_gui.cpp` | AI Challenge window: server, personality, memory stats |
| `src/video/win32_dx12.cpp` | DirectX 12 display driver |
| `src/video/dx12_shaders.hlsl` | post-processing, seasonal tinting, shadows |
| `tools/gemini_brain.py` | local proxy that translates the game's `/v1/decide` into an OpenAI-compatible chat call |

---

## Observability

Every step is a line in `ai_debug_console.log`:

```
[T+1452] C1 [PREFLIGHT_OK] STEP (0->0) | tiles=152 out=74 in=78 bridges=buildable budget_ok=1 |
[T+1452] C1 [STATION]      STEP (0->0) | A@517199 (new) B@487535 (new) tracks=2/2 len=3/3 throat=front |
[T+6020] C1 [FLEET_OK]     STEP (0->0) | loco=SH8B wagons=5 cargo=11 orders=4 |
[T+6020] C1 [RING]         STEP (0->0) | Ring closed! A->B=1 B->A=1 |
[T+6058] C1 [TRAIN_STOP]   STEP (0->0) | veh=30 tile=499161(473,487) order=3 cargo=8 cap=105 train came to a halt |
[T+9000] C1 [PLAN_FAIL]    STEP (0->0) | A@12,44 B@89,97 stuck=3 dist=180 nodes=4211 |
```

Counters used in the test loop: `PREFLIGHT_OK/FAIL`, `PLAN_OK/FAIL`, `BRIDGE_FAIL`, `REJECT`,
`CROSS_GUARD`, `WATER_GUARD`, `ROLLBACK`, `STATION_FAIL`, `FLEET_OK`, `Ring closed`,
`TRAIN_REVERSE`, `TRAIN_STUCK`.

---

## Building

Windows, Visual Studio 2022 (or Build Tools), vcpkg with `x64-windows-static`.

```bat
git clone <this-repo>
cd OpenTycoonDeluxe
vcpkg install --triplet=x64-windows-static

cmake -B build -G Ninja ^
  -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DCMAKE_TOOLCHAIN_FILE="<vcpkg>/scripts/buildsystems/vcpkg.cmake" ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static

cmake --build build -j 8
```

Dependencies come from `vcpkg.json`, so a plain `cmake` configure with the vcpkg toolchain file
is enough. The resulting binary is `build/openttd.exe`.

The DX12 driver is selected at runtime with `-v win32-dx12`.

---

## Running the AI

```bat
set OTT_OPEN_AI_CHALLENGE=1
openttd.exe -v win32-dx12 -g save\test.sav
```

`OTT_OPEN_AI_CHALLENGE=1` auto-starts a neural AI company on load. The builder then works on its
own: pick a pair, preflight, build stations, close the ring, buy the train.

Without any model the local heuristic planner runs — no network, no keys, same logs. The
optional model bridge listens on `http://127.0.0.1:8085/v1/decide`:

```bat
python tools/gemini_brain.py
```

The proxy forwards the strategic question to any OpenAI-compatible endpoint (a local llama.cpp
server or a remote proxy). Endpoint and model are configuration, not code.

---

## Results

A representative 10-minute run on a 1024×1024 map with relief and rivers:

| Metric | Value |
|---|---|
| Lines closed (`Ring closed`) | 6 |
| Trains bought (`FLEET_OK`) | 6 |
| Reversals (`TRAIN_REVERSE`) | 0 |
| Crossings refused (`CROSS_GUARD`) | 0 |
| Rollbacks (`ROLLBACK`) | 0 |
| Build failures (`BUILD_FAIL`) | 0 |
| Route failures (`PLAN_FAIL`) | 11 |
| Bridge failures (`BRIDGE_FAIL`) | 5 |

The reversal counter is the key health metric: a closed ring must never make a train turn around
in a throat. The route and bridge failures are the current work item — they cluster on the
second and later lines, when the map is already populated.

---

## Known limitations

- **The second line is the hard one.** After the first ring the map holds rail, stations and
  bridges; a share of new corridors still fails preflight (`PLAN_FAIL`) or dies on a bridge
  (`BRIDGE_FAIL`). The failure is always logged with coordinates, and the pair is put on
  cooldown instead of being retried forever.
- **Economy is not tuned.** The builder is not yet profitable on a hard difficulty; finances are
  not a constraint in test runs.
- **The model is optional and imperfect.** The deterministic planner is what ships; the LLM
  bridge adds variance. When the model is unavailable the builder must keep working — that is a
  hard requirement, not a fallback.
- **3D rolling stock is a prototype.** OBJ models exist, the renderer does not use them yet.
- **No save/load of builder state.** A loaded game restarts the strategic layer from scratch.

---

## Roadmap

**Phase 1 — Network stability (current)**
- Close the remaining `PLAN_FAIL` / `BRIDGE_FAIL` clusters on a populated map.
- Hub semantics: lines attach to a shared hub without crossing its throat.
- Multi-line budget: the cost estimate must account for the network, not one corridor.
- Fuzz the builder on 20+ seeds; a run is green only with zero reversals.

**Phase 2 — Real economy**
- Profitability-aware pair selection, maintenance costs, vehicle replacement.
- Cargo chains (FIRS): source → hub → destination, not just point-to-point.
- Timetables and capacity matching (train length vs industry output).

**Phase 3 — Scale**
- 2048×2048 maps, tunnels, multi-track trunk lines, junctions with real signal blocks.
- Parallel construction of independent lines.

**Phase 4 — Presentation**
- 3D rolling stock: OBJ/GLB locomotives and wagons through DX12 instancing.
- Radius-smoothed track curves on top of the tile graph (visual only).
- Diorama lighting: sun grid, soft shadows, tilt-shift, night loco headlights.

**Long term**
- A transport company that survives a full campaign on default difficulty, unattended, with a
  readable decision log for every line it ever built.

---

## Licence and upstream

This is a fork of OpenTTD and is distributed under the **GNU General Public License v2** —
see [`COPYING.md`](COPYING.md). All upstream copyright notices are kept.

OpenTTD is a trademark of the OpenTTD team. This fork is not affiliated with or endorsed by the
OpenTTD project; it is an independent experiment on top of their codebase.

Upstream: <https://github.com/OpenTTD/OpenTTD>

Route-building ideas were studied in [AdmiralAI](https://github.com/TrueBrain/AdmiralAI)
(Squirrel, GPL) — reference only, no code is vendored here.
