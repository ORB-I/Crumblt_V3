add_executable(crumblt-client
    src/main.cpp
    src/client_render.cpp
    src/client_session.cpp
    src/client_world.cpp
    src/join_menu.cpp
    src/supervisor_client.cpp
    src/join_menu.hpp
)

find_package(OpenGL REQUIRED)

target_link_libraries(crumblt-client
    PRIVATE
        crumblt-core
        crumblt-net
        imgui
        SDL3::SDL3
        OpenGL::GL
        glu32
        ws2_32
        winmm
)

target_compile_features(crumblt-client PRIVATE cxx_std_20)
if(WIN32)
    set_target_properties(crumblt-client PROPERTIES WIN32_EXECUTABLE TRUE)
endif()
if(CRUMBLT_ALLOW_PLAINTEXT_REMOTE)
    target_compile_definitions(crumblt-client PRIVATE CRUMBLT_ALLOW_PLAINTEXT_REMOTE=1)
endif()
crumblt_apply_warnings(crumblt-client)

# Copy SDL3.dll next to crumblt-client if building shared
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-client POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-client>
    )
endif()
