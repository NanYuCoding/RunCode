add_executable(rc_m0_tests m0_tests.cpp)
target_link_libraries(rc_m0_tests PRIVATE rc_compiler RunCodeRunner)

add_test(NAME rc_m0_tests COMMAND rc_m0_tests)
