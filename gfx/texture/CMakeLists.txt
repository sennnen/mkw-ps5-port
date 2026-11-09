# nvtex: NVN 2 texture formats, block-linear layout, ASTC decoding (no dependencies).
add_library(nvtex STATIC src/nvtex_format.c src/nvtex_layout.c src/nvtex_astc.c src/nvtex_bc.c)
target_include_directories(nvtex PUBLIC include)
target_compile_options(nvtex PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(nvtex PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

add_executable(nvtex-selftest tests/selftest.c)
target_include_directories(nvtex-selftest PRIVATE include src)  # includes the sources itself
add_test(NAME texture-selftest COMMAND nvtex-selftest)

# The table's VkFormat numbers against the Vulkan headers, where some are installed.
find_path(NVTEX_VULKAN_INCLUDE vulkan/vulkan_core.h
          HINTS $ENV{MKW_WORK_DIR}/vk-include /opt/homebrew/include /usr/include)
if(NVTEX_VULKAN_INCLUDE)
    add_executable(nvtex-vkcheck tests/vkcheck.c)
    target_include_directories(nvtex-vkcheck PRIVATE src ${NVTEX_VULKAN_INCLUDE})
    add_test(NAME texture-vkcheck COMMAND nvtex-vkcheck)
endif()

# textool: BNTX walker and checks against the game's own data. Needs libzstd (BSD-3-Clause).
# The dump-based tests skip (exit 77) when no dump is configured (config/local.env or env).
find_path(NVTEX_ZSTD_INCLUDE zstd.h HINTS /opt/homebrew/include /usr/local/include)
find_library(NVTEX_ZSTD_LIB zstd HINTS /opt/homebrew/lib /usr/local/lib)
if(NVTEX_ZSTD_INCLUDE AND NVTEX_ZSTD_LIB)
    set(textool_src tools/textool.c)
    if(APPLE)
        enable_language(OBJC)
        list(APPEND textool_src tools/textool_metal.m)
    endif()
    add_executable(textool ${textool_src})
    target_include_directories(textool PRIVATE ${NVTEX_ZSTD_INCLUDE})
    target_link_libraries(textool PRIVATE nvtex ${NVTEX_ZSTD_LIB})
    target_compile_definitions(textool PRIVATE NVTEX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_compile_options(textool PRIVATE -Wall -Wextra)
    if(APPLE)
        target_compile_definitions(textool PRIVATE NVTEX_HAVE_METAL=1)
        set_source_files_properties(tools/textool_metal.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(textool PRIVATE "-framework Metal" "-framework Foundation")
    endif()
    add_test(NAME texture-sdkcheck COMMAND textool sdkcheck)
    add_test(NAME texture-bntx COMMAND textool scan --step 97 --quiet)
    set_tests_properties(texture-sdkcheck texture-bntx PROPERTIES SKIP_RETURN_CODE 77)
    if(APPLE)
        add_test(NAME texture-astc-gpu COMMAND textool astc-gpu --step 997)
        set_tests_properties(texture-astc-gpu PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()
