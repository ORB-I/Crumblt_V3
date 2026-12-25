add_executable(crumblt-supervisor
    src/main.cpp
    src/http_server.cpp
    src/http_server_parse.cpp
    src/http_server.hpp
    src/process.cpp
    src/supervisor_main_helpers.cpp
    src/supervisor_app.cpp
    src/tunnel.cpp
    src/tunnel.hpp
    src/process.hpp
)

target_link_libraries(crumblt-supervisor
    PRIVATE
        crumblt-core
)

if(WIN32)
    target_link_libraries(crumblt-supervisor PRIVATE ws2_32 winmm bcrypt)
endif()

target_compile_features(crumblt-supervisor PRIVATE cxx_std_20)
crumblt_apply_warnings(crumblt-supervisor)
