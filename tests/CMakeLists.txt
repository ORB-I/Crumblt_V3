add_executable(crumblt-tests tests.cpp)
target_link_libraries(crumblt-tests PRIVATE crumblt-core crumblt-net)
target_compile_features(crumblt-tests PRIVATE cxx_std_20)
add_test(NAME crumblt-tests COMMAND crumblt-tests)
# Tests load fixtures relative to the repository root (e.g.
# scripts/crumblt_state_blob_test.wat), independent of the build directory.
set_tests_properties(crumblt-tests PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
crumblt_apply_warnings(crumblt-tests)
