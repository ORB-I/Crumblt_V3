add_executable(crumblt-server
    src/main.cpp
    src/self_tests.cpp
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
