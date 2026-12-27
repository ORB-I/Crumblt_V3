(module
  (memory (export "memory") 1)
  (global $counter (mut i32) (i32.const 0))
  (global $restored (mut i32) (i32.const 0))

  (func (export "init")
    global.get $restored
    i32.eqz
    if
      i32.const 16
      i32.const 7
      i32.store
      i32.const 7
      global.set $counter
    else
      i32.const 16
      global.get $counter
      i32.store
    end
  )

  (func (export "on_serialize") (result i32 i32)
    i32.const 100
    global.get $counter
    i32.store
    i32.const 100
    i32.const 4
  )

  (func (export "on_deserialize") (param i32 i32)
    local.get 0
    i32.load
    global.set $counter
    i32.const 1
    global.set $restored
  )

  (func (export "on_tick")
    global.get $counter
    i32.const 1
    i32.add
    global.set $counter
  )
)