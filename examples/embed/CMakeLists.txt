cmake_minimum_required(VERSION 3.21)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lib64_embed LANGUAGES C)
    enable_testing()
    add_subdirectory(../.. lib64)
endif()

add_executable(lib64_embed_example main.c)
target_link_libraries(lib64_embed_example PRIVATE lib64::lib64)
dd_c_target(lib64_embed_example)
add_test(NAME lib64-example COMMAND lib64_embed_example)
set_tests_properties(lib64-example PROPERTIES LABELS "lib64;headless")
