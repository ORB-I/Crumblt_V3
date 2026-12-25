;; Crumblt demo UGC script (Phase 1).
;; - Spawns a floating cyan orb on init and animates it in on_tick.
;; - On user enter, spawns an orange cube at that user's position using the
;;   read-only identity + transform query host APIs.

(module
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
  (import "env" "get_local_user" (func $get_local_user (result i32)))
  (import "env" "get_users" (func $get_users (result i32)))
  (import "env" "get_entity_x" (func $get_entity_x (param i32) (result f32)))
  (import "env" "get_entity_y" (func $get_entity_y (param i32) (result f32)))
  (import "env" "get_entity_z" (func $get_entity_z (param i32) (result f32)))

  (global $ugc_id (mut i32) (i32.const 0))
  (global $phase (mut f32) (f32.const 0.0))

  (func $init_prop (result i32)
    ;; prop type 2 = cyan orb at [3.5, 2.0, -1.0]
    i32.const 2
    f32.const 3.5
    f32.const 2.0
    f32.const -1.0
    call $spawn_prop
  )

  (func (export "init")
    call $init_prop
    global.set $ugc_id
  )

  (func (export "on_tick")
    ;; Exercise read-only get_users API.
    call $get_users
    drop

    global.get $ugc_id
    i32.const 0
    i32.eq
    if
      call $init_prop
      global.set $ugc_id
    end

    global.get $phase
    f32.const 0.05
    f32.add
    global.set $phase

    global.get $ugc_id
    f32.const 3.5
    global.get $phase
    f32.const 0.05
    f32.mul
    f32.add
    f32.const 2.2
    f32.const -1.0
    call $set_transform
  )

  (func (export "on_user_enter") (param i32)
    (local $uid i32)
    call $get_local_user
    local.set $uid

    ;; Spawn an orange cube at the entering user's position.
    i32.const 1
    local.get $uid
    call $get_entity_x
    local.get $uid
    call $get_entity_y
    local.get $uid
    call $get_entity_z
    call $spawn_prop
    drop
  )

  (func (export "on_user_leave") (param i32)
    ;; Demo script has no per-user cleanup; props persist in the room.
  )
)
