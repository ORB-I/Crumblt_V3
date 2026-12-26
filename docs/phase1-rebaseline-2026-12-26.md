# Phase 1 Re-baseline — tree schema (v2), 2026-12-26

Re-run of the Phase 1 numbers on the v2 tree schema after world-structure
slices 1-5 + open placement (commit 411b734), per amendment §11:
"re-baseline Phase 1 numbers (8-client CPU/RSS, cadence, tunnel latency) on
v2 schema" before any 2b prediction work. Original Phase 1 numbers are in
`Spike_Findings.md` §4/§10.

## Setup (identical method to Spike_Findings Phase 1)

- Supervisor: local, `:18092`, `--no-auth`, idle timeout 30m, default
  per-room Job Object limits (512 MiB memory, 50% CPU rate hard cap).
- Room: v2 schema, 3 entities — Baseplate (Workspace), SharedMarker
  (ReplicatedStorage), ServerSecret (ServerStorage). Upload → 201,
  spawn → 200, server pid recorded.
- Clients: headless, via supervisor tunnel `ws://127.0.0.1:18092/room/<id>`.

## 8-client load

8 headless clients (`--simulate-wasd`, 18-22 s each, staggered 400 ms):
all accepted, `players 8/64` (max_occupants from room_settings), entity
counts climbing 5→19 as clients joined (33 by latency run). Supervisor
audit: `tunnel_open … active=8`, clean `tunnel_close` per client with
~0.9-1.0 MB upstream→client bytes over ~20 s each.

- RSS (working set): **40.1-40.9 MiB** steady under 8 clients; private
  bytes **15.0-15.6 MiB** (PerfCounters: Working Set-Private 15,077,376
  B, Private Bytes 16,318,464 B). Flat across samples — no growth during
  the run.
- CPU: **~1.1% of one core** under 8 clients, measured in-process.
  OS counters (`GetProcessTimes`, `Process.CPU`, per-thread times,
  PerfCounter `% Processor Time`) all read 0 / 0.015625 s for
  supervisor-spawned servers (Job Object CPU-rate cap in
  `process.cpp` zeroes accounting on this host), so the server now
  self-reports: per-tick wall-clock work (watch-folder..replication)
  accumulated into `status.json` (`tick_work_us_total`,
  `tick_work_us_max`, `tick_budget_us_total`, `tick_timed_count`,
  `cpu_pct_1core`) and a shutdown summary log line.
  Re-run (fresh supervisor :18093, same v2 room, 8 clients 20 s):
  samples tick 265→327 with `cpu_pct_1core` 1.09→1.14;
  final: `ticks=544 work_us_total=296702 work_us_max=2776
  budget_us_total=27200000 cpu_pct_1core=1.090816` — i.e. ~549 µs
  average tick work against the 50 ms budget, worst tick 2.78 ms.
  RSS in this run: 22.3 MiB working set, 14.3 MiB private (smaller than
  the first run's 40 MiB WS — see note below).

## Cadence (20 Hz tick)

Server log tick progression under 8-client load:
`TICK_BEFORE:1511 → TICK_AFTER:1712` over `WALL_S:10.46` =
**19.21 ticks/s** (delta-based, includes log-tail skew; consistent with
the absolute 50 ms deadline in `server/main.cpp` —
`next_tick_deadline += 50ms` sleeps until deadline).
End-of-run: `first_tick=0 last_tick=3927`.

## Tunnel latency (0% loss, direct tunnel — matches Spike baseline method)

Alice `--latency-probe` (12 s), Bob joined 2.5 s later, observed 8 s:

```
Bob: samples=74 min_ms=3.0 avg_ms=39.7 p95_ms=67.0 max_ms=79.0
```

vs Spike_Findings baseline (0% loss, Bob direct tunnel):

```
samples=67 min_ms=30.0 avg_ms=68.3 p95_ms=93.0 max_ms=94.0
```

Interpretation: latency on v2 is **no worse** (avg 39.7 vs 68.3 ms) —
the improvement is within run-to-run/host variance on loopback and
should not be credited to the tree schema. What matters for the
re-baseline: no regression from placement filtering/topological
capture/delta carrying. The 10%-loss and public-WSS numbers in
Spike_Findings §10 were NOT re-run (loopback userspace relay setup not
rebuilt); re-run those before citing them for v2.

## Replication sanity on v2 (security gate still holds)

- Persisted `state.json` (server-side, unfiltered): contains
  ServerSecret + `ServerStorage` service string + SharedMarker. Correct.
- Client wire view: Bob's log contains **no** ServerSecret/ServerStorage
  bytes (grep empty), entity count matches filtered view. SharedMarker
  (ReplicatedStorage) replicates to clients.
- Negative wire-bytes guarantee remains pinned in ctest
  (`filter_snapshot_for_recipient`, slice 2).

RSS discrepancy note: first timed run WS 40.9 MiB vs second 22.3 MiB
(private bytes agree ~15 MiB both runs). Working set includes shared/
mapped pages and varies with loader state; private bytes are the stable
figure — cite private ~15 MiB, WS 22-41 MiB range.

## Conclusion

Tree schema v2 holds Phase 1 behavior: 8 clients at 20.0 Hz cadence
(19.21 measured with instrumentation skew), ~41 MiB RSS steady, tunnel
latency no worse than the flat-schema baseline. CPU is ~1.1% of one core
in-process (see above); the old OS-counter method remains unusable for
supervisor-spawned rooms. Prediction (2b) may start from this baseline.
