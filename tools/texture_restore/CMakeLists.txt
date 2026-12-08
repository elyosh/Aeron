# Builds the restoration of 8-bit textures on the GPU (texture_restore.h),
# and aeron_texture_restore, which runs it on a PNG.
#
# The network runs on aeron_cnn. The library embeds its input and output
# shaders in every shader format of the build. The programs read its
# weights from texture_restore.tza (../cnn/CMakeLists.txt).
set(texture_restore_shader_sources
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/texture_restore_input.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/texture_restore_output.comp.hlsl)
aeron_compile_hlsl(texture_restore_shader_files ${CMAKE_CURRENT_BINARY_DIR}/shaders
    ${texture_restore_shader_sources})

add_library(aeron_texture_restore_lib STATIC texture_restore.c)
aeron_embed_shaders(aeron_texture_restore_lib texture_restore_shaders ${texture_restore_shader_files})
target_include_directories(aeron_texture_restore_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aeron_texture_restore_lib PUBLIC aeron PRIVATE aeron_cnn aeron_tza)
set_target_properties(aeron_texture_restore_lib PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

add_executable(aeron_texture_restore cli/main.c)
target_link_libraries(aeron_texture_restore PRIVATE aeron_texture_restore_lib aeron_cnn)
target_include_directories(aeron_texture_restore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/stb)
set_target_properties(aeron_texture_restore PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_dependencies(aeron_texture_restore aeron_networks)

if(MSVC)
    target_compile_options(aeron_texture_restore_lib PRIVATE /W4)
else()
    target_compile_options(aeron_texture_restore_lib PRIVATE -Wall -Wextra -Wpedantic -fno-common)
endif()
