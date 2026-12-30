# Client Targets
set(CLIENT_COMMON_SOURCES
    src/client_render.cpp
    src/client_session.cpp
    src/client_world.cpp
    src/supervisor_client.cpp
    src/client_login_helpers.cpp
    src/client_login_helpers.hpp
)

find_package(OpenGL REQUIRED)

# The legacy Dear ImGui/SDL client. It owns every automation/headless entry
# point (--headless, --capture-quality, --capture-rt, --self-test-gravity,
# --play-local, ...) and is the fallback UI when Qt is not installed.
add_executable(crumblt-client-legacy
    src/main.cpp
    src/join_menu.cpp
    src/join_menu.hpp
    ${CLIENT_COMMON_SOURCES}
)

target_link_libraries(crumblt-client-legacy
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

target_compile_features(crumblt-client-legacy PRIVATE cxx_std_20)
if(WIN32)
    set_target_properties(crumblt-client-legacy PROPERTIES WIN32_EXECUTABLE TRUE)
endif()
if(CRUMBLT_ALLOW_PLAINTEXT_REMOTE)
    target_compile_definitions(crumblt-client-legacy PRIVATE CRUMBLT_ALLOW_PLAINTEXT_REMOTE=1)
endif()
crumblt_apply_warnings(crumblt-client-legacy)

# Copy SDL3.dll next to crumblt-client-legacy if building shared
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-client-legacy POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-client-legacy>
    )
endif()

if(CRUMBLT_UI_QT_ENABLED)
    add_executable(crumblt-client
        src/main_qt.cpp
        src/client_qt_window.cpp
        src/client_qt_window.hpp
        src/client_qt_world.cpp
        src/client_qt_world.hpp
        ${CLIENT_COMMON_SOURCES}
    )
    set_target_properties(crumblt-client PROPERTIES
        AUTOMOC ON
        WIN32_EXECUTABLE TRUE
    )
    target_compile_definitions(crumblt-client PRIVATE CRUMBLT_UI_QT=1)
    target_include_directories(crumblt-client PRIVATE ${CMAKE_SOURCE_DIR}/src/qt_common)
    if(CRUMBLT_ALLOW_PLAINTEXT_REMOTE)
        target_compile_definitions(crumblt-client PRIVATE CRUMBLT_ALLOW_PLAINTEXT_REMOTE=1)
    endif()
    target_link_libraries(crumblt-client
        PRIVATE
            crumblt-core
            crumblt-net
            imgui
            SDL3::SDL3
            Qt6::Widgets
            Qt6::OpenGLWidgets
            Qt6::OpenGL
            OpenGL::GL
            glu32
            ws2_32
            winmm
    )
    target_compile_features(crumblt-client PRIVATE cxx_std_20)
    if(TARGET SDL3-shared)
        add_custom_command(TARGET crumblt-client POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SDL3-shared>
                $<TARGET_FILE_DIR:crumblt-client>
        )
    endif()
    crumblt_apply_warnings(crumblt-client)
else()
    # No Qt available: the ImGui/SDL client keeps the familiar executable name.
    set_target_properties(crumblt-client-legacy PROPERTIES OUTPUT_NAME crumblt-client)
endif()
