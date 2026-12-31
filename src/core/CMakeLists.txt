add_library(crumblt-core STATIC
    src/math.cpp
    src/room_state.cpp
    src/snapshot.cpp
    src/snapshot_parse.cpp
    src/snapshot_write.cpp
    src/snapshot_binary.cpp
    src/component_schema.cpp
    src/entity_class.cpp
    src/native_plugin.cpp
    src/services.cpp
    src/assets.cpp
    src/gltf.cpp
    src/avatar_model.cpp
    src/avatar_animation.cpp
    src/avatar_render.cpp
    src/datastore.cpp
    src/studio_plugin_package.cpp
    src/studio_plugins.cpp
    src/studio_plugin_api.cpp
    src/api_reference.cpp
    src/gui.cpp
    src/gui_script.cpp
    src/gui_render.cpp
    src/capabilities.cpp
    src/script_errors.cpp
    src/wasm_sandbox.cpp
    src/wasm_host_abi.cpp
    src/luau_sandbox.cpp
    src/luau_stdlib.cpp
    src/client_script_runtime.cpp
    src/remotes.cpp
    src/physics.cpp
    src/json.cpp
    src/io.cpp
    src/identity.cpp
    src/room_schema.cpp
    src/http_client.cpp
    src/supabase_client.cpp
    src/http_url.cpp
    src/sha256.cpp
    src/tokens.cpp
    src/logger.cpp
    src/tls.cpp
    include/crumblt/core/math.hpp
    include/crumblt/core/room_state.hpp
    include/crumblt/core/logger.hpp
    include/crumblt/core/ecs.hpp
    include/crumblt/core/ecs/components.hpp
    include/crumblt/core/ecs/snapshot.hpp
    include/crumblt/core/ecs/component_schema.hpp
    include/crumblt/core/ecs/entity_class.hpp
    include/crumblt/core/native_plugin.hpp
    include/crumblt/core/render_quality.hpp
    include/crumblt/core/shadow_gl.hpp
    include/crumblt/core/assets.hpp
    include/crumblt/core/avatar_model.hpp
    include/crumblt/core/avatar_animation.hpp
    include/crumblt/core/avatar_render.hpp
    include/crumblt/core/datastore.hpp
    include/crumblt/core/studio_plugins.hpp
    include/crumblt/core/api_reference.hpp
    include/crumblt/core/gui.hpp
    include/crumblt/core/gui_render.hpp
    include/crumblt/core/gui_script.hpp
    include/crumblt/core/capabilities.hpp
    include/crumblt/core/script_errors.hpp
    include/crumblt/core/wasm_sandbox.hpp
    include/crumblt/core/wasm_host_abi.hpp
    include/crumblt/core/luau_sandbox.hpp
    include/crumblt/core/luau_stdlib.hpp
    include/crumblt/core/client_script_runtime.hpp
    include/crumblt/core/remotes.hpp
    include/crumblt/core/physics.hpp
    include/crumblt/core/json.hpp
    include/crumblt/core/io.hpp
    include/crumblt/core/identity.hpp
    include/crumblt/core/room_schema.hpp
    include/crumblt/core/http_client.hpp
    include/crumblt/core/supabase_client.hpp
    include/crumblt/core/tls.hpp
    include/crumblt/core/auth.hpp
    include/crumblt/core/sha256.hpp
    include/crumblt/core/tokens.hpp
    include/crumblt/core/imgui_style.hpp
)

target_link_libraries(crumblt-core
    PUBLIC
        EnTT::EnTT
        Jolt::Jolt
        wasmtime
        crumblt-luau
        # avatar_render.cpp uses fixed-function OpenGL (GL 1.1 compat); every
        # consumer (client, studio, tests) resolves the same GL symbols.
        OpenGL::GL
)

if(WIN32)
    target_link_libraries(crumblt-core PUBLIC secur32 crypt32 advapi32)
endif()

target_include_directories(crumblt-core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/stb
)

target_compile_features(crumblt-core PUBLIC cxx_std_20)

# ENet-compatible WebSocket transport used by the remote client/server. Kept
# separate from crumblt-core so Studio Play Mode can keep using real ENet
# without duplicate transport symbols.
add_library(crumblt-net STATIC
    src/net_ws.cpp
    src/ws_key.cpp
    src/ws_parse.cpp
    src/ws_url.cpp
    include/crumblt/core/ws_key.hpp
    include/crumblt/core/ws_url.hpp
    include/crumblt/core/net_ws.hpp
)

target_include_directories(crumblt-net
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(crumblt-net PUBLIC cxx_std_20)

if(WIN32)
    target_link_libraries(crumblt-net PUBLIC ws2_32 bcrypt)
endif()

target_link_libraries(crumblt-net PUBLIC crumblt-core)

crumblt_apply_warnings(crumblt-core)
crumblt_apply_warnings(crumblt-net)
