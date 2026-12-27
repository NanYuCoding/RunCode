add_executable(rc_m0_tests m0_tests.cpp)
target_link_libraries(rc_m0_tests PRIVATE rc_compiler RunCodeRunner)

add_test(NAME rc_m0_tests COMMAND rc_m0_tests)

add_executable(rc_m0_conformance conformance_runner.cpp)
target_link_libraries(rc_m0_conformance PRIVATE rc_compiler RunCodeRunner)

add_test(
    NAME rc_m0_conformance
    COMMAND rc_m0_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)
