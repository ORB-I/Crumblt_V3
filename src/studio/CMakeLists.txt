# Studio Target Executable
set(STUDIO_CORE_SOURCES
    src/studio_render.cpp
    src/studio_scene.cpp
    src/studio_project.cpp
    src/studio_play.cpp
    src/studio_console.cpp
    src/studio_publish.cpp
)

find_package(OpenGL REQUIRED)

set(STUDIO_COMMON_LIBS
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
    shell32
)

# Qt 6 Widgets Studio. The interactive editor and the CLI/automation entry
# points (--headless, --capture-quality, --capture-rt) live in this binary.
add_executable(crumblt-studio
    src/main_qt.cpp
    src/studio_qt_window.cpp
    src/studio_qt_viewport.cpp
    src/studio_qt_panels.cpp
    src/studio_qt_plugins.cpp
    src/studio_qt_help.cpp
    src/studio_qt_code_editor.cpp
    src/studio_qt_gui_preview.cpp
    src/studio_headless.cpp
    ${STUDIO_CORE_SOURCES}
)
set_target_properties(crumblt-studio PROPERTIES
    AUTOMOC ON
    WIN32_EXECUTABLE TRUE
)
target_include_directories(crumblt-studio PRIVATE ${CMAKE_SOURCE_DIR}/src/qt_common)
target_link_libraries(crumblt-studio PRIVATE
    crumblt-core
    Qt6::Widgets
    Qt6::OpenGLWidgets
    Qt6::OpenGL
    ${STUDIO_COMMON_LIBS}
)
target_compile_features(crumblt-studio PRIVATE cxx_std_20)
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-studio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-studio>
    )
endif()
crumblt_apply_warnings(crumblt-studio)
