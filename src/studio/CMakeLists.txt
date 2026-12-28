# Studio Target Executable
add_executable(crumblt-studio
    src/main.cpp
    src/studio_render.cpp
    src/studio_scene.cpp
    src/studio_project.cpp
    src/studio_play.cpp
    src/studio_console.cpp
    src/studio_ui.cpp
    src/studio_publish.cpp
    src/studio_headless.cpp
)

find_package(OpenGL REQUIRED)

target_link_libraries(crumblt-studio
    PRIVATE
        crumblt-core
        imgui
        enet
        wasmtime
        SDL3::SDL3
        OpenGL::GL
        glu32
        ws2_32
        winmm
        psapi
        advapi32
        userenv
        bcrypt
        ntdll
)

target_compile_features(crumblt-studio PRIVATE cxx_std_20)
if(WIN32)
    set_target_properties(crumblt-studio PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

# Copy SDL3.dll next to crumblt-studio if building shared
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-studio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-studio>
    )
endif()
crumblt_apply_warnings(crumblt-studio)
