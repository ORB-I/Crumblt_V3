add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_demo.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
)

target_include_directories(imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)

target_link_libraries(imgui PUBLIC
    SDL3::SDL3
    OpenGL::GL
)

target_compile_features(imgui PUBLIC cxx_std_20)

# Studio Target Executable
add_executable(crumblt-studio
    src/main.cpp
)

find_package(OpenGL REQUIRED)

target_link_libraries(crumblt-studio
    PRIVATE
        crumblt-core
        imgui
        SDL3::SDL3
        OpenGL::GL
        glu32
        ws2_32
        winmm
)

target_compile_features(crumblt-studio PRIVATE cxx_std_20)

# Copy SDL3.dll next to crumblt-studio if building shared
if(TARGET SDL3-shared)
    add_custom_command(TARGET crumblt-studio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL3-shared>
            $<TARGET_FILE_DIR:crumblt-studio>
    )
endif()
