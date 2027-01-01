add_executable(crumblt-tests tests.cpp)
target_link_libraries(crumblt-tests PRIVATE crumblt-core crumblt-net)
if(WIN32)
    # Multi-config generators (Visual Studio) place the test exe in a config
    # subdirectory, so copy the runtime DLL beside the target itself.
    add_custom_command(TARGET crumblt-tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll
            $<TARGET_FILE_DIR:crumblt-tests>/wasmtime.dll
        COMMENT "Copying wasmtime.dll next to crumblt-tests"
    )
endif()
if(WIN32)
    target_link_libraries(crumblt-tests PRIVATE crumblt-launcher-core crumblt-supervisor-lib)
endif()
target_compile_features(crumblt-tests PRIVATE cxx_std_20)
add_test(NAME crumblt-tests COMMAND crumblt-tests)
# Tests load fixtures relative to the repository root (e.g.
# scripts/crumblt_state_blob_test.wat), independent of the build directory.
set_tests_properties(crumblt-tests PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
crumblt_apply_warnings(crumblt-tests)
