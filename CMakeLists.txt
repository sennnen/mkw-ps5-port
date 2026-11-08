cmake_minimum_required(VERSION 3.25)
project(mkw_native LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(recomp STATIC recomp/src/lift.cpp recomp/src/module.cpp)
target_include_directories(recomp PUBLIC recomp/include)
target_compile_options(recomp PRIVATE -Wall -Wextra)

add_executable(mkw-lift recomp/src/main.cpp)
target_link_libraries(mkw-lift PRIVATE recomp)

enable_testing()
add_subdirectory(gfx/texture)
add_subdirectory(gfx/shader)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
# Differential test: native ARM64 execution against lifted C. Needs an arm64 host.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    add_test(NAME lifter-differential
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tests/lifter/run_tests.py
                     --lift $<TARGET_FILE:mkw-lift> --out ${CMAKE_BINARY_DIR}/lifter-tests)
endif()

# Runtime function table and the lifted code's inline cache (runtime/functable.c, recomp/rt/cpu.h).
add_executable(functable-test tests/runtime/functable_test.c runtime/functable.c)
target_include_directories(functable-test PRIVATE recomp/rt runtime)
target_compile_options(functable-test PRIVATE -Wall -Wno-unused-function)
add_test(NAME runtime-functable COMMAND functable-test)
