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

# The legacy Dear ImGui editor. It still owns every console/CLI entry point
# (--headless, --capture-quality, --capture-rt) and is the fallback UI when
# Qt is not installed.
add_executable(crumblt-studio-legacy
    src/main.cpp
    ${STUDIO_CORE_SOURCES}
    src/studio_ui.cpp
    src/studio_headless.cpp
)
target_link_libraries(crumblt-studio-legacy PRIVATE crumblt-core imgui ${STUDIO_COMMON_LIBS})
target_compile_features(crumblt-studio-legacy PRIVATE cxx_std_20)
if(WIN32)
    set_target_properties(crumblt-studio-legacy PROPERTIES WIN32_EXECUTABLE TRUE)
endif()
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-studio-legacy POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-studio-legacy>
    )
endif()
crumblt_apply_warnings(crumblt-studio-legacy)

if(CRUMBLT_UI_QT_ENABLED)
    add_executable(crumblt-studio
        src/main_qt.cpp
        src/studio_qt_window.cpp
        src/studio_qt_viewport.cpp
        src/studio_qt_panels.cpp
        src/studio_qt_plugins.cpp
        ${STUDIO_CORE_SOURCES}
    )
    set_target_properties(crumblt-studio PROPERTIES
        AUTOMOC ON
        WIN32_EXECUTABLE TRUE
    )
    target_compile_definitions(crumblt-studio PRIVATE CRUMBLT_UI_QT=1)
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
else()
    # No Qt available: the ImGui editor keeps the familiar executable name.
    set_target_properties(crumblt-studio-legacy PROPERTIES OUTPUT_NAME crumblt-studio)
endif()
