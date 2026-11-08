# Shader translator: Switch 2 GPU machine code (NVN2) -> SPIR-V. See docs/SHADER_ISA.md.
# The library is C++17 with a plain C interface (include/nvsh.h) so the Mac runtime and the
# PS5 title (prospero-clang) can both link it. It has no dependencies.
add_library(nvshader STATIC src/decode.cpp src/translate.cpp)
target_include_directories(nvshader PUBLIC include)
set_target_properties(nvshader PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_options(nvshader PRIVATE -Wall -Wextra)

add_executable(nvsh tools/nvsh.cpp)
target_link_libraries(nvsh PRIVATE nvshader)
target_compile_options(nvsh PRIVATE -Wall -Wextra)

add_executable(nvsh-c-api-test tests/c_api_test.c)
target_link_libraries(nvsh-c-api-test PRIVATE nvshader)
set_target_properties(nvsh-c-api-test PROPERTIES LINKER_LANGUAGE CXX C_STANDARD 99)
target_compile_options(nvsh-c-api-test PRIVATE -Wall -Wextra -pedantic)
add_test(NAME shader-c-api COMMAND nvsh-c-api-test)

find_program(SPIRV_VAL spirv-val)
if(SPIRV_VAL)
    # Hand-encoded programs, no game data.
    add_test(NAME shader-selftest
             COMMAND nvsh selftest --spirv-val ${SPIRV_VAL} --out ${CMAKE_BINARY_DIR}/shader-selftest)
    # The sead reference pairs from the dump (MKW_DUMP_DIR from the environment or
    # config/local.env); skipped when there is no dump. Outputs go to MKW_WORK_DIR, outside the repo.
    add_test(NAME shader-reference
             COMMAND nvsh reftest --spirv-val ${SPIRV_VAL} --config ${CMAKE_SOURCE_DIR}/config/local.env)
    set_tests_properties(shader-reference PROPERTIES SKIP_RETURN_CODE 77)
else()
    message(STATUS "spirv-val not found: shader tests disabled")
endif()
