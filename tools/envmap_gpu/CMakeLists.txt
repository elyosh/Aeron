# aeron_envmap_gpu blurs environment cubes on the GPU (envmap_gpu.h).
set(envmap_gpu_shader_sources ${CMAKE_CURRENT_SOURCE_DIR}/shaders/envmap_ggx.comp.hlsl)
aeron_compile_hlsl(envmap_gpu_shader_files ${CMAKE_CURRENT_BINARY_DIR}/shaders ${envmap_gpu_shader_sources})

add_library(aeron_envmap_gpu STATIC envmap_gpu.c)
aeron_embed_shaders(aeron_envmap_gpu envmap_gpu_shaders ${envmap_gpu_shader_files})
target_include_directories(aeron_envmap_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aeron_envmap_gpu PUBLIC aeron_cnn imgbake_bc6h)
set_target_properties(aeron_envmap_gpu PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON)
if(MSVC)
    target_compile_options(aeron_envmap_gpu PRIVATE /W4)
else()
    target_compile_options(aeron_envmap_gpu PRIVATE -Wall -Wextra -Wpedantic -fno-common)
endif()
