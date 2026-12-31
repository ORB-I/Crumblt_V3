# Crumblt performance benchmarks (M7)

Recorded from the headless reference run on the dev machine (Windows, MinGW
Release build, ledger/synthetic fixtures). Reproduce with:

```powershell
$env:CRUMBLT_RUN_BENCHMARKS = '1'
.\build\tests\crumblt-tests.exe
```

Without `CRUMBLT_RUN_BENCHMARKS=1` the suite skips the opt-in 20-script
benchmark (block 16c) so normal test runs stay fast; the GUI display-list and
avatar skinning fixtures always run.

| Benchmark | Fixture | Result (this run) | Target | Status |
|---|---|---|---|---|
| Server scripting tick, 20 Luau scripts | 20 sandboxes, 20 arithmetic loop iterations + JSONEncode every 10 ticks + `env.get_users()`, 200 ticks at dt=0.05 | avg **0.054 ms**, p50 **0.044 ms**, p95 **0.125 ms**, max **0.223 ms** | <= 8 ms p95 | PASS |
| GUI display list | 500 elements + 50 text labels, `gui_render` layout + display list build | avg **0.31 ms** (0.29-0.46 ms across M5/M7 runs), 1350 primitives, **1 draw call** | <= 2 ms, <= 64 draw calls | PASS |
| Avatar skinning (CPU reference) | 16 avatars x 60 frames, 9,457 vertices/avatar | avg **4.33 ms/frame**, max **4.89 ms/frame** | 16 avatars within budget; 4 ms Color-pass budget enforced with fallback beyond 64 live skinned avatars | PASS (headless reference) |
| DataStore persistence | atomic JSON save on every mutation, 1 MiB cap | covered by test 16a (persist/reload/corrupt/limits) | correct + bounded | PASS |

Notes and limitations:

- The 20-script fixture is a pure Luau workload; WASM fuel-based ticks are
  bounded by the same per-callback budgets and were measured separately in
  M1 (see `Task_Progress.md`). The threshold check is part of block 16c and
  fails the run when p95 exceeds the 8 ms task budget.
- GUI display-list timing is GL-free; draw-call count is the batch count from
  the display list, not a GPU frame time. Windowed visual inspection remains
  a manual checklist item (`docs/gui-renderer-checklist.md`).
- The skinning number is the CPU reference benchmark; GPU rendering cost is
  not measured in the headless environment.
- Soak: `run_soak_test.ps1` (v2) exercises repeated server+client cycles for
  RSS/handle stability. It accepts `-RoomPath` and `-ManifestPath` so a
  scripted room (active scripts, room GUI, avatar animation) can be soaked by
  passing the fixture room; headless clients keep avatars active during each
  cycle. A full 30+ minute soak run is an operator step, not part of the
  automated suite.
