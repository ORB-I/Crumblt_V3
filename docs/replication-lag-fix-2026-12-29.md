# Replication lag fix for mass script-moved props (2026-12-29)

## Symptom
A room script moving 256 UGC props every tick with `env.set_transform` produced
"physics lag" and heavy player rubber banding while the client FPS stayed flat.
Server profiling showed tick work at only ~1.2 ms avg (~2% of one core), so the
server was not CPU-bound and multithreading physics was not the fix.

## Root causes
1. **Client default packet-loss simulation was 10%** (`simulated_loss_rate = 0.10`),
   silently dropping one in ten non-join packets in every normal client session.
   Default is now 0; `--drop-rate <0..1>` still enables loss testing.
2. **Delta chain baselined on the last sent snapshot over an unreliable,
   fragmented channel.** One lost delta made the client reject every later delta
   and request a resync; each resync sent a ~60 KB full snapshot. With 10% loss
   this cycled ~24 times in 12 s and rewound the player each time.
3. **Full-entity deltas** for 256 moved props were ~58 KB/tick (~1.16 MB/s per
   client, ~42 fragments). A moved prop now carries only its changed components.
4. **Debug spam:** per-entity delta/snapshot dumps printed ~62k stdout lines in
   12 s. Now gated behind `--verbose-network`.

## Changes
- **Compact partial binary delta (wire kind 3)** in core: per-entity component
  mask (`kEntityField*`); only masked components are serialized (a presence byte
  still encodes component removal). `apply_to_snapshot` merges masked components
  into the existing entity. JSON and legacy kind-2 deltas still decode unchanged.
- **Client** accepts kinds 2 and 3, applies deltas with merge semantics, counts
  stale deltas/keyframes, guards against stale keyframes rewinding the snapshot,
  records a [Reconcile] summary line, and logs per-entity dumps only with
  `--verbose-network`.
- **Server** keeps a bounded ring of recent filtered snapshots sent to each peer
  (64 entries). A `resync_request` carrying `have_tick` is answered with a
  reliable compact recovery delta from that snapshot; only if the tick is no
  longer in history does it fall back to a full keyframe. Recovery restarts the
  delta chain from the current tick.
- **Client reconcile stats** show displayed correction after replay vs the
  authoritative snapshot error, separating "prediction was wrong" from "player
  visibly snapped".

## Measurements (same room script/harness, 12 s, 256 moved props, 1 client)
| scenario | deltas applied | resyncs | full-snapshot fallbacks | wire total | client log lines |
|---|---|---|---|---|---|
| before, `--drop-rate 0` (old build) | 239 | 0 | 0 | ~6.8 MB in ~6 s (~1.1 MB/s) | 62,332 |
| before, default 10% loss (old build) | chain repeatedly broken | 24 | 24 | — | — |
| after, default (0% loss) | 238 | 0 | 0 | 2.9 MB | ~390 |
| after, `--drop-rate 0.10` | 92 | 6 | 0 | 1.2 MB | ~300 |
| after, continuous movement probe | 239 | 0 | 0 | 2.9 MB | ~490 |

Continuous movement probe amid the orbiting props: 153 reconciles, average
authoritative error 0.088 m, average **displayed** correction (replay) 0.000 m.
Under 10% loss: 34 reconciles, 7 resyncs all answered with recovery deltas,
average displayed correction 0.009 m. Server tick work remains ~2% of one core,
replication ~12.6 KB/packet.

## Tests
Unit tests in `tests/tests.cpp` cover compact delta round-trip, sparse decode,
merge into an existing snapshot, a new entity carrying all present components,
component removal, and legacy kind-2 fallback size/decoding. Full suite passes.
