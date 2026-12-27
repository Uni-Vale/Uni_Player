file(GLOB TEST_SRC CONFIGURE_DEPENDS *.cpp)
add_executable(uni_tests ${TEST_SRC})
target_link_libraries(uni_tests PRIVATE uni_backend_core uni_ui_core)
add_test(NAME uni_tests COMMAND uni_tests)
