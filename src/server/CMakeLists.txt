add_executable(crumblt-server
    src/main.cpp
    src/self_tests.cpp
    src/server_helpers.cpp
    src/server_peer.cpp
)

target_link_libraries(crumblt-server
    PRIVATE
        crumblt-core
        crumblt-net
        wasmtime
        ws2_32
        winmm
)

target_compile_features(crumblt-server PRIVATE cxx_std_20)
crumblt_apply_warnings(crumblt-server)
