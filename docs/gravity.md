# Physics and gravity

Physics is implemented once in the shared core (`crumblt::physics`,
`src/core/include/crumblt/core/physics.hpp` / `src/core/src/physics.cpp`) and
used by Studio Play Mode, the standalone server, and the client.

## Bodies and colliders

- **Only dynamic body:** the player capsule. The shared constants are
  `kCapsuleRadius = 0.4`, `kCapsuleHeight = 2.0` (tip-to-tip),
  `kCapsuleHalfHeight = 1.0`, `kPlayerGroundY = 1.0`, and
  `kDefaultJumpSpeed = 6.5`. A player position is the capsule center.
- **Static bodies:** the baseplate and placed/UGC props are static box/AABB
  colliders. Any visible non-avatar mesh entity with a static `BoxCollider`
  contributes a world AABB. Placed and assigned models derive their local
  collider box from the model bounds (a crate is treated as a box); primitive
  props default to the unit cube. The world AABB accounts for the entity's
  `Transform` position, scale, and rotation.
- Legacy room files without persisted `collider` data still collide using the
  default local unit-cube collider scaled by the entity transform. User rooms
  are not rewritten automatically.
- Entities with an `Avatar` component are never static colliders.

## Gravity

- Gravity comes from the first ECS `Space` component's `gravity` vector, or
  the shared default `(0, -9.81, 0)` when none is present. Existing custom
  `Space` gravity values are respected.
- Studio **Edit Mode** never runs physics; authored transforms stay where they
  are placed. Physics runs only inside Play Mode, and stopping Play Mode
  restores the captured edit scene. Placed props never fall or move
  dynamically.
- **Studio Play Mode** and the **client** advance the local player capsule with
  `step_player` using the shared capsule constants, gravity, and collected
  static colliders. Space jumps only when grounded.
- The **standalone server** and Studio's embedded Play Mode server simulate
  every avatar as a player capsule at the fixed 20 Hz tick using the same
  `step_player` call. Client `player_input` positions are treated as requested
  horizontal targets (bounded and speed-limited); vertical motion, landing,
  ceilings, and the `grounded` flag are authoritative on the server and
  replicated in snapshots.
- Script `on_tick` runs after the physics step, so script-controlled
  transforms keep final authority each tick.

## Capsule resolution

`step_player` performs:

1. Axis-separated horizontal capsule-vs-AABB blocking with substepping,
   rounded footprint allowance at box corners, and depenetration.
2. Jump when grounded, then gravity integration on the vertical velocity.
3. Substepped vertical landing and ceiling collision against the static AABBs
   under the capsule footprint.
4. Grounded-state updates from landing and support checks.

## Verification

- Studio headless:
  `[Studio] Play Mode gravity: edit_unchanged=ok, prop_static=ok,
  player_fell=ok, player_landed=ok, restored=ok.`
  `[Studio] Capsule physics: fall=ok, land=ok, grounded=ok, wall=ok,
  ceiling=ok.`
- Client: `crumblt-client --self-test-gravity` prints
  `[Client] Gravity self-test: fall=ok, land=ok, jump=ok, wall=ok,
  ceiling=ok, crate=ok, space_gravity=ok.`
