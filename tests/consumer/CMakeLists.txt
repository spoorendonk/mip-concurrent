# A program that links mip-concurrent as a consumer would: from the installed
# package, through the public header alone.
cmake_minimum_required(VERSION 3.25)
project(mip_concurrent_consumer LANGUAGES CXX)

find_package(mip_concurrent REQUIRED)

add_executable(solve_model solve_model.cpp)
target_link_libraries(solve_model PRIVATE mip_concurrent::mip_concurrent)

# Not part of the example: each installed header compiles on its own from the
# install prefix, `api.h` with the race's usage requirements alone, so it
# needs no HiGHS header.
if(MIP_CONCURRENT_CHECK_HEADERS)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/check_api.cpp" "#include <api.h>\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/check_highs_api.cpp" "#include <highs_api.h>\n")
    add_library(check_api OBJECT "${CMAKE_CURRENT_BINARY_DIR}/check_api.cpp")
    target_link_libraries(check_api PRIVATE mip_concurrent::race)
    add_library(check_highs_api OBJECT "${CMAKE_CURRENT_BINARY_DIR}/check_highs_api.cpp")
    target_link_libraries(check_highs_api PRIVATE mip_concurrent::mip_concurrent)
endif()
