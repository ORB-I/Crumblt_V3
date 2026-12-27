-- Crumblt demo UGC script (Luau) -- Luau equivalent of scripts/demo_ugc.wat.
-- Spawns a floating cube on init and animates it in on_tick;
-- on user enter, spawns an orange cube at that user. Host API is
-- bound 1:1 with the WASM env module (see luau_sandbox.cpp);
-- optional rx/ry/rz rotation args are Luau-only sugar.

local ugc_id = 0
local phase = 0.0

local function spawn_init_prop()
	-- prop type 1 = orange cube at [3.5, 2.0, -1.0]
	ugc_id = env.spawn_prop(1, 3.5, 2.0, -1.0)
end

function init()
	spawn_init_prop()
end

function on_tick(dt)
	local _ = env.get_users()
	if ugc_id == 0 then
		spawn_init_prop()
	end
	phase = phase + 0.05
	env.set_transform(ugc_id, 3.5, 2.2 + phase * 0.05, -1.0)
end

function on_user_enter(user_id)
	local uid = env.get_local_user()
	env.spawn_prop(1, env.get_entity_x(uid), env.get_entity_y(uid), env.get_entity_z(uid))
end

function on_user_leave(user_id)
	-- No per-user cleanup; props persist in the room.
end
