# aeron_bcn_gpu encodes BC7 and BC6H on the GPU (bcn_gpu.h), and
# aeron_bcn_gpu_test compares it with the CPU encoders in imgbake.
set(bcn_gpu_shader_sources
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/bcn_gpu_bc7.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/bcn_gpu_bc6h.comp.hlsl)
aeron_compile_hlsl(bcn_gpu_shader_files ${CMAKE_CURRENT_BINARY_DIR}/shaders ${bcn_gpu_shader_sources})

add_library(aeron_bcn_gpu STATIC bcn_gpu.c)
aeron_embed_shaders(aeron_bcn_gpu bcn_gpu_shaders ${bcn_gpu_shader_files})
target_include_directories(aeron_bcn_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aeron_bcn_gpu PRIVATE aeron_cnn imgbake_bc6h)

add_executable(aeron_bcn_gpu_test test.c)
target_include_directories(aeron_bcn_gpu_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/stb
    ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/bcdec)
target_link_libraries(aeron_bcn_gpu_test PRIVATE aeron_bcn_gpu aeron_cnn imgbake_bc6h)
if(NOT MSVC)
    target_link_libraries(aeron_bcn_gpu_test PRIVATE m)
endif()

set_target_properties(aeron_bcn_gpu aeron_bcn_gpu_test PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
if(MSVC)
    target_compile_options(aeron_bcn_gpu PRIVATE /W4)
else()
    target_compile_options(aeron_bcn_gpu PRIVATE -Wall -Wextra -Wpedantic -fno-common)
endif()
