cmake_minimum_required(VERSION 3.20)

project(aeron C CXX)

# Aeron — SDL3-based portable engine (window, GPU HAL, layer composition,
# input snapshot, audio mixer, VFS, time, log, config). Consumed either
# standalone or via add_subdirectory() from a game repository.

option(AERON_DEBUG_UI "Build the Dear ImGui debug overlay into aeron" OFF)
option(AERON_BUILD_TOOLS "Build Aeron asset and diagnostic tools" ${PROJECT_IS_TOP_LEVEL})
option(AERON_BUILD_SCENE_CAPTURE "Build scene capture independently of other tools" OFF)
option(AERON_HOST_TOOLS_ONLY "Build only tools that must run on the build host" OFF)
# Builds the aeron_gltf_cook that the Blender add-on packages, which must run
# without the build's libraries: zstd is linked in (into everything this
# build links), and so is MinGW's C++ runtime. It still loads SDL, so its
# packages put SDL next to it.
option(AERON_GLTF_COOK_STANDALONE "Link aeron_gltf_cook to run without the build's libraries" OFF)
option(AERON_ENABLE_COMPAT "Build the Win32/DirectX-era API compatibility target" OFF)
option(AERON_ENABLE_DPLAY "Build DirectPlay support in aeron_compat" OFF)

find_package(SDL3 3.4.16 REQUIRED CONFIG COMPONENTS SDL3-shared)

# Every build uses the SDL that packaging/dependencies/sdl/version pins: a
# commit of SDL's main branch or a release. packaging/dependencies/build-sdl.sh
# builds it. The script writes the full commit into SDL_revision.h, which is
# what this check reads.
option(AERON_ALLOW_OTHER_SDL "Only warn when SDL is not the version that aeron pins" OFF)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/packaging/dependencies/sdl/version"
    AERON_SDL_PINNED_VERSION LIMIT_COUNT 1)
string(STRIP "${AERON_SDL_PINNED_VERSION}" AERON_SDL_PINNED_VERSION)
get_target_property(AERON_SDL_INCLUDE_DIRS SDL3::Headers INTERFACE_INCLUDE_DIRECTORIES)
set(AERON_SDL_REVISION "")
foreach(dir IN LISTS AERON_SDL_INCLUDE_DIRS)
    if(EXISTS "${dir}/SDL3/SDL_revision.h")
        file(STRINGS "${dir}/SDL3/SDL_revision.h" aeron_sdl_revision_lines
            REGEX "^#define SDL_REVISION \"[^\"]*\"$")
        if(aeron_sdl_revision_lines)
            list(GET aeron_sdl_revision_lines 0 aeron_sdl_revision_line)
            string(REGEX REPLACE "^#define SDL_REVISION \"([^\"]*)\"$" "\\1"
                AERON_SDL_REVISION "${aeron_sdl_revision_line}")
        endif()
        break()
    endif()
endforeach()
if(AERON_SDL_PINNED_VERSION MATCHES "^[0-9a-f]+$")
    string(FIND "${AERON_SDL_REVISION}" "${AERON_SDL_PINNED_VERSION}" aeron_sdl_pin_position)
    if(aeron_sdl_pin_position EQUAL -1)
        set(AERON_SDL_IS_PINNED OFF)
    else()
        set(AERON_SDL_IS_PINNED ON)
    endif()
elseif(SDL3_VERSION VERSION_EQUAL AERON_SDL_PINNED_VERSION)
    set(AERON_SDL_IS_PINNED ON)
else()
    set(AERON_SDL_IS_PINNED OFF)
endif()
if(NOT AERON_SDL_IS_PINNED)
    set(aeron_sdl_message
        "SDL in ${SDL3_DIR} is ${SDL3_VERSION} (${AERON_SDL_REVISION}), but aeron is pinned to "
        "${AERON_SDL_PINNED_VERSION}.")
    if(AERON_ALLOW_OTHER_SDL)
        message(WARNING ${aeron_sdl_message})
    else()
        message(FATAL_ERROR ${aeron_sdl_message}
            " Build the pinned SDL with "
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/dependencies/build-sdl.sh <prefix> and add "
            "the prefix to CMAKE_PREFIX_PATH, or set AERON_ALLOW_OTHER_SDL=ON to use this SDL "
            "anyway.")
    endif()
endif()

# VR through OpenXR. SDL has OpenXR support on Vulkan and D3D12 only, so
# there is none on macOS.
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(aeron_xr_default ON)
else()
    set(aeron_xr_default OFF)
endif()
option(AERON_XR "Build VR support (OpenXR)" ${aeron_xr_default})
if(AERON_XR)
    set(aeron_sdl_has_openxr OFF)
    foreach(dir IN LISTS AERON_SDL_INCLUDE_DIRS)
        if(EXISTS "${dir}/SDL3/SDL_openxr.h")
            set(aeron_sdl_has_openxr ON)
        endif()
    endforeach()
    if(NOT aeron_sdl_has_openxr)
        message(FATAL_ERROR
            "AERON_XR needs an SDL with OpenXR support (SDL3/SDL_openxr.h), which ${SDL3_DIR} "
            "does not have. Build the pinned SDL with packaging/dependencies/build-sdl.sh, or "
            "set AERON_XR=OFF.")
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # glibc only declares POSIX functions such as strdup when asked to, and
    # the targets build without GNU extensions. C then takes them as functions
    # that return int, and cuts the pointers they return to 32 bits.
    add_compile_definitions(_DEFAULT_SOURCE)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    # GCC before 14 only warns about these.
    add_compile_options($<$<COMPILE_LANGUAGE:C>:-Werror=implicit-function-declaration>
                        $<$<COMPILE_LANGUAGE:C>:-Werror=int-conversion>)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT APPLE AND NOT WIN32)
    # A section per function and variable, so that the linker of the tools
    # can drop the code they don't use (aeron_drop_unused_code). The macOS
    # linker can drop single functions without it.
    add_compile_options(-ffunction-sections -fdata-sections)
endif()

# Lets the linker of an executable drop the functions and data that it
# doesn't use. The tools take only a part of the libraries that they link,
# such as one of the texture compressor's kernels. MinGW can't do it: GNU ld
# keeps the unwind data of every function, which keeps the functions, and
# lld only drops COMDAT sections, which GCC doesn't make for functions.
function(aeron_drop_unused_code target)
    if(APPLE)
        target_link_options(${target} PRIVATE LINKER:-dead_strip)
    elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT WIN32)
        target_link_options(${target} PRIVATE LINKER:--gc-sections)
    endif()
endfunction()

set(AERON_YAML_SOURCES
    third_party/libyaml/src/api.c
    third_party/libyaml/src/dumper.c
    third_party/libyaml/src/emitter.c
    third_party/libyaml/src/loader.c
    third_party/libyaml/src/parser.c
    third_party/libyaml/src/reader.c
    third_party/libyaml/src/scanner.c
    third_party/libyaml/src/writer.c
)

add_library(aeron_yaml STATIC ${AERON_YAML_SOURCES})

target_include_directories(aeron_yaml
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libyaml/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libyaml/src
)

target_compile_definitions(aeron_yaml
    PUBLIC
        YAML_DECLARE_STATIC
    PRIVATE
        YAML_VERSION_MAJOR=0
        YAML_VERSION_MINOR=2
        YAML_VERSION_PATCH=5
        YAML_VERSION_STRING="0.2.5"
)

set_target_properties(aeron_yaml PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

function(aeron_add_fsr3_shadergen)
    add_executable(aeron_fsr3_shadergen
        tools/fsr3_shadergen/fsr3_shadergen.cpp
    )
    target_compile_features(aeron_fsr3_shadergen PRIVATE cxx_std_17)
    target_link_libraries(aeron_fsr3_shadergen PRIVATE aeron_yaml SDL3::SDL3)
    if(MSVC)
        target_compile_options(aeron_fsr3_shadergen PRIVATE /W4)
    else()
        target_compile_options(aeron_fsr3_shadergen PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

if(AERON_HOST_TOOLS_ONLY)
    aeron_add_fsr3_shadergen()
    install(TARGETS aeron_fsr3_shadergen RUNTIME DESTINATION bin)
    return()
endif()

# libzstd — KTX2 supercompressionScheme=2 path in aeron_scene's reader.
find_package(zstd REQUIRED CONFIG)
if(AERON_GLTF_COOK_STANDALONE)
    set(AERON_ZSTD zstd::libzstd_static)
else()
    set(AERON_ZSTD zstd::libzstd)
endif()

# SDL 3.4 can request optional Vulkan feature chains during GPU-device
# creation. Keep Vulkan headers optional so Metal- and D3D12-only builds do
# not acquire a Vulkan SDK dependency.
find_path(AERON_VULKAN_INCLUDE_DIR NAMES vulkan/vulkan.h)

# find_program skips its search whenever the cache entry already holds a value,
# so the entry must never be seeded ahead of it. An empty user-supplied value
# carries no path, so drop it and let the PATH lookup run.
if(DEFINED AERON_SHADERCROSS_EXECUTABLE AND AERON_SHADERCROSS_EXECUTABLE STREQUAL "")
    unset(AERON_SHADERCROSS_EXECUTABLE CACHE)
endif()
find_program(AERON_SHADERCROSS_EXECUTABLE NAMES shadercross
    DOC "Path to the host-native SDL_shadercross command line compiler")

if(NOT EXISTS "${AERON_SHADERCROSS_EXECUTABLE}")
    message(FATAL_ERROR
        "SDL_shadercross was not found; set AERON_SHADERCROSS_EXECUTABLE or add shadercross to PATH")
endif()

if(NOT DEFINED AERON_SHADER_FORMATS)
    if(APPLE)
        set(AERON_SHADER_FORMATS MSL)
    elseif(WIN32)
        set(AERON_SHADER_FORMATS DXIL SPIRV)
    else()
        set(AERON_SHADER_FORMATS SPIRV)
    endif()
endif()
set(AERON_SHADER_FORMATS "${AERON_SHADER_FORMATS}" CACHE STRING
    "Runtime shader formats to build: MSL, SPIRV, and/or DXIL")

set(aeron_validated_shader_formats)
foreach(format IN LISTS AERON_SHADER_FORMATS)
    string(TOUPPER "${format}" format)
    if(NOT format STREQUAL "MSL" AND NOT format STREQUAL "SPIRV" AND NOT format STREQUAL "DXIL")
        message(FATAL_ERROR
            "Unsupported Aeron shader format '${format}'; expected MSL, SPIRV, or DXIL")
    endif()
    list(APPEND aeron_validated_shader_formats "${format}")
endforeach()
list(REMOVE_DUPLICATES aeron_validated_shader_formats)
if(NOT aeron_validated_shader_formats)
    message(FATAL_ERROR "AERON_SHADER_FORMATS must contain at least one shader format")
endif()
set(AERON_SHADER_FORMATS ${aeron_validated_shader_formats})
list(JOIN AERON_SHADER_FORMATS ", " aeron_shader_formats_display)
list(JOIN AERON_SHADER_FORMATS "," AERON_SHADER_FORMATS_CSV)
message(STATUS "Aeron shader formats: ${aeron_shader_formats_display}")

# Compiles each .vert.hlsl / .frag.hlsl / .comp.hlsl file to the configured
# runtime formats in output_dir, appending the generated paths to the
# parent-scope variable named by out_files_var. Consumers call this and hang a
# custom target off the output list. The arguments after FLAGS go to
# shadercross, such as --enable-16bit-types.
function(aeron_compile_hlsl out_files_var output_dir)
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "" "FLAGS")
    set(generated)
    foreach(hlsl IN LISTS arg_UNPARSED_ARGUMENTS)
        get_filename_component(base ${hlsl} NAME)
        if(base MATCHES "\\.vert\\.hlsl$")
            set(stage vertex)
        elseif(base MATCHES "\\.frag\\.hlsl$")
            set(stage fragment)
        elseif(base MATCHES "\\.comp\\.hlsl$")
            set(stage compute)
        else()
            message(FATAL_ERROR "Cannot infer shader stage from ${hlsl}")
        endif()
        string(REGEX REPLACE "\\.hlsl$" "" stem ${base})
        # Includes are shared building blocks; depend on all of them so
        # an .hlsli edit rebuilds every shader (a stale consumer of a
        # changed cbuffer LAYOUT reads garbage — cheap to over-rebuild).
        file(GLOB shader_includes ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsli)
        set(outputs)
        set(commands)
        foreach(format IN LISTS AERON_SHADER_FORMATS)
            if(format STREQUAL "MSL")
                set(extension msl)
            elseif(format STREQUAL "SPIRV")
                set(extension spv)
            else()
                set(extension dxil)
            endif()
            list(APPEND outputs ${output_dir}/${stem}.${extension})
            list(APPEND commands
                COMMAND ${AERON_SHADERCROSS_EXECUTABLE} ${hlsl}
                    --source HLSL --dest ${format} --stage ${stage} --entrypoint main
                    -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders ${arg_FLAGS}
                    --output ${output_dir}/${stem}.${extension}
            )
        endforeach()
        add_custom_command(
            OUTPUT ${outputs}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${output_dir}
            ${commands}
            DEPENDS ${hlsl} ${shader_includes}
            VERBATIM
            COMMENT "shadercross HLSL: ${base}"
        )
        list(APPEND generated ${outputs})
    endforeach()
    set(${out_files_var} ${generated} PARENT_SCOPE)
endfunction()

# Embeds the compiled shaders given after `symbol` (outputs of
# aeron_compile_hlsl) into `target` as byte arrays. Also generates a table
# of them, `const ComputeShaders <symbol>` (tools/cnn/compute_gpu.h). The
# target must link aeron_cnn to see compute_gpu.h.
function(aeron_embed_shaders target symbol)
    set(generated ${CMAKE_CURRENT_BINARY_DIR}/${symbol})
    set(script ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/cmake/embed_file.cmake)
    set(sources)
    set(declarations)
    set(entries)
    foreach(file IN LISTS ARGN)
        get_filename_component(base ${file} NAME)
        string(REGEX REPLACE "\\.comp\\.[a-z]+$" "" name ${base})
        string(REGEX REPLACE "^.*\\.comp\\.([a-z]+)$" "\\1" format ${base})
        set(array ${symbol}_${name}_${format})
        add_custom_command(
            OUTPUT ${generated}/${array}.c
            COMMAND ${CMAKE_COMMAND} -DINPUT=${file} -DOUTPUT=${generated}/${array}.c -DSYMBOL=${array}
                -P ${script}
            DEPENDS ${file} ${script}
            VERBATIM)
        list(APPEND sources ${generated}/${array}.c)
        string(APPEND declarations "extern const unsigned char ${array}[];\nextern const unsigned long ${array}_size;\n")
        string(APPEND entries "\t{ \"${name}\", \"${format}\", ${array}, &${array}_size },\n")
    endforeach()
    list(LENGTH ARGN count)
    file(CONFIGURE OUTPUT ${generated}/${symbol}.c CONTENT
        "/* Generated by aeron_embed_shaders (CMakeLists.txt). Do not edit. */\n#include \"compute_gpu.h\"\n\n${declarations}\nstatic const ComputeShaderCode codes[] = {\n${entries}};\n\nconst ComputeShaders ${symbol} = { codes, ${count}u };\n")
    target_sources(${target} PRIVATE ${sources} ${generated}/${symbol}.c)
endfunction()

# Compiles the model fragment shaders. All of them are built from
# shaders/scene_pbr_mesh_impl.hlsli. The list of shaders is in
# shaders/scene_pbr_mesh.variants: one name per line, and each word in a name
# is a feature.
#
# This function does not know what the words mean. For each name, it compiles
# <name>.frag into output_dir with one define per word: AERON_PBR_WORD_<WORD>.
# The shader file turns these into its own switches. The generated paths are
# appended to the parent-scope variable named by out_files_var.
#
# It also generates inc_file, which src/scene/pbr.c includes. That file has
# one AERON_PBR_MESH_VARIANT(file name, feature flags) line per shader, with
# one AERON_PBR_FEATURE_<WORD> flag per word.
#
# When include_debug is OFF, the shaders with the word `debug` are skipped.
function(aeron_compile_pbr_mesh_variants out_files_var output_dir inc_file include_debug)
    set(table ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_mesh.variants)
    set(source ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_mesh_impl.hlsli)
    # Run CMake again when the list changes.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${table})
    file(GLOB shader_includes ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsli)
    file(STRINGS ${table} names REGEX "^[^#]")
    set(generated)
    set(inc "/* Generated by CMake from shaders/scene_pbr_mesh.variants. Do not edit. */\n")
    foreach(name IN LISTS names)
        string(STRIP "${name}" name)
        if(NOT name MATCHES "^scene_pbr_mesh(_[a-z]+)*$")
            message(FATAL_ERROR "${table}: '${name}' is not a variant name")
        endif()
        string(REGEX REPLACE "^scene_pbr_mesh_?" "" words "${name}")
        string(REPLACE "_" ";" words "${words}")
        if("debug" IN_LIST words AND NOT include_debug)
            continue()
        endif()
        set(defines)
        set(features)
        foreach(word IN LISTS words)
            string(TOUPPER ${word} upper)
            list(APPEND defines -DAERON_PBR_WORD_${upper}=1)
            list(APPEND features AERON_PBR_FEATURE_${upper})
        endforeach()

        set(outputs)
        set(commands)
        foreach(format IN LISTS AERON_SHADER_FORMATS)
            if(format STREQUAL "MSL")
                set(extension msl)
            elseif(format STREQUAL "SPIRV")
                set(extension spv)
            else()
                set(extension dxil)
            endif()
            list(APPEND outputs ${output_dir}/${name}.frag.${extension})
            list(APPEND commands
                COMMAND ${AERON_SHADERCROSS_EXECUTABLE} ${source}
                    --source HLSL --dest ${format} --stage fragment --entrypoint main
                    -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders ${defines}
                    --output ${output_dir}/${name}.frag.${extension}
            )
        endforeach()
        add_custom_command(
            OUTPUT ${outputs}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${output_dir}
            ${commands}
            DEPENDS ${shader_includes}
            VERBATIM
            COMMENT "shadercross HLSL: ${name}.frag"
        )
        list(APPEND generated ${outputs})

        if(features)
            list(JOIN features " | " features)
        else()
            set(features 0)
        endif()
        string(APPEND inc "AERON_PBR_MESH_VARIANT(\"${name}.frag\", ${features})\n")
    endforeach()
    file(CONFIGURE OUTPUT ${inc_file} CONTENT "${inc}" @ONLY)
    set(${out_files_var} ${${out_files_var}} ${generated} PARENT_SCOPE)
endfunction()

# Bakes a TTF into the <basename>.fnt + <basename>.png atlas pair consumed by
# AeronFontAtlas_Load, using the fontbake tool at build time. Sets the
# parent-scope variable named by out_files_var to the two generated paths so
# consumers can hang a custom target off them. Requires AERON_BUILD_TOOLS.
function(aeron_bake_font out_files_var output_dir ttf basename cell_h)
    set(outputs
        ${output_dir}/${basename}.fnt
        ${output_dir}/${basename}.png)
    add_custom_command(
        OUTPUT ${outputs}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${output_dir}
        COMMAND $<TARGET_FILE:fontbake> ${ttf} ${output_dir}/${basename}
            --cell-h ${cell_h}
        DEPENDS fontbake ${ttf}
        VERBATIM
        COMMENT "fontbake TTF: ${basename}"
    )
    set(${out_files_var} ${outputs} PARENT_SCOPE)
endfunction()

set(AERON_SHADER_OUTPUT_DIR ${CMAKE_BINARY_DIR}/shaders)

set(AERON_SHADER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/fullscreen.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/fullscreen.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/xr_quad.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/xr_quad.frag.hlsl
    # aeron_scene "pbr" material class (C2b) — forward, prepass, and
    # alpha-tested velocity-stamp variants for cooked glTF meshes.
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_mesh.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_mesh_anim.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_mesh_instanced.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_emission_instanced.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_emission_stamp_instanced.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_emission_bloom_instanced.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_emission.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_emission_bloom.frag.hlsl
    # A `_list` version of each colour shader that uses point lights, for
    # instances that have a light list (src/scene/light_list.h).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_backface.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_backface.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_mask.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_mask.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_msaa_depth.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_msaa_depth.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_msaa_depth_mask.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_msaa_depth_mask.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_stamp.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_stamp_instanced.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_stamp.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_pbr_prepass_stamp_screen.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_clustered_lights.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_exposure_histogram.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_exposure_adapt.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_probe_occlusion_grid.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_probe_occupancy_compose.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_probe_occupancy_downsample.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_emissive_light_colours.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_emissive_light_lightmap.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_planar_reflection_resolve.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_hidden_area.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_hidden_area.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/env_build_store_face.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/env_build_downsample.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/env_build_irradiance.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/env_build_ggx.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_directional_shadow.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_directional_shadow.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_directional_shadow_mask.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_directional_shadow_mask.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_directional_shadow_debug.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_overlay.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_overlay.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_overlay_array.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_overlay_lit.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_overlay_lit_array.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_projection.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_projection_1.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_projection_2.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_projection_3.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_projection_4.frag.hlsl
    # aeron_scene sky cube (AeronScene_SetSkyCube) — fullscreen-triangle
    # cube-map sky under all meshes/billboards, promoted from the TIE
    # shell (flight_skybox.*).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sky_cube.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sky_cube.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sky_overlay.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_sky.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_sky_layer.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_sky_picture.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_sky_layer_picture.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_noise.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_light.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_light_sun.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_integrate.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_integrate_sun.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_upsample.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_picture.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_picture_sun.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_ship_depths.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_ships.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_ships_sun.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fog_spot.comp.hlsl
    # Volume effects: explosions (src/scene/volume_effect.c).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_density.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_shadow.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_light.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_march.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_depth.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_march.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_composite.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_volume_upsample.frag.hlsl
    # Effect sprites: six-way sprites, lit, and flat ones (src/scene/sprites.c).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway_loop.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway_upsample.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway_light.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway_vel.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sixway_vel.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_flat_sprite.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_flat_sprite.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_flat_sprite_blend.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_flat_sprite_loop.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_flat_sprite_vel.frag.hlsl
    # Ribbons: strips of a picture along a line of points (src/scene/ribbons.c).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ribbon.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ribbon.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ribbon_vel.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ribbon_vel.frag.hlsl
    # Particles: small lit sprites from rings of birth records (src/scene/particles.c).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles_flat.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles_mixed.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles_vel.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles_vel.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_particles_sort.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sky_sun.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_sky_sun.frag.hlsl
    # aeron_scene bloom chain + the shared fullscreen-quad VS.
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_fullscreen_quad.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_present.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_bloom_brightpass.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_bloom_downsample.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_bloom_upsample.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_tonemap.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_tonemap_hdr.frag.hlsl
    # aeron_scene SSAO + motion-blur chains (scene-internal post stack).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_receiver_local.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_blur.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_blur_history.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_blur_lq.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_blur_lq_history.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_depth_mips.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_camera_fill.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_velocity_viz.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_fsr_tilemax.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_tilemax.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_reconstruct.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mb_neighbormax.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_temporal_copy.frag.hlsl
    # aeron_scene 2D blit layer (C3a) — batched instanced rect quads +
    # the 4-corner projective variant, moved from the TIE shell
    # (gpu_blit.vert/.frag, gpu_blit4.vert).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit_depth_mask.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit_plane.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit_plane.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d_vel.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d_vel.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d_lens.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d_lens.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_billboard3d_star.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_lens_flare_visibility.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_lens_flare.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_lens_flare.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_lens_flare_smooth.frag.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_blit4.vert.hlsl
    # aeron_scene UI layer — analytic rounded-rect surfaces (fills,
    # gradients, borders, bevels, focus outlines, drop shadows).
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ui_rect.vert.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ui_rect.frag.hlsl
    # Compute HAL validation and fallback storage clear building block.
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_fill.comp.hlsl
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_fill_buffer.comp.hlsl
)

if(AERON_ENABLE_COMPAT)
    list(APPEND AERON_SHADER_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/shaders/dx5/aeron_dx5_projected_triangle.vert.hlsl
        ${CMAKE_CURRENT_SOURCE_DIR}/shaders/dx5/aeron_dx5_projected_triangle.frag.hlsl
    )
endif()

if(AERON_DEBUG_UI)
    list(APPEND AERON_SHADER_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_ssao_debug.frag.hlsl
    )
endif()

aeron_compile_hlsl(AERON_SHADER_OUTPUTS ${AERON_SHADER_OUTPUT_DIR} ${AERON_SHADER_SOURCES})
set(AERON_GENERATED_INCLUDE_DIR ${CMAKE_BINARY_DIR}/aeron_generated)
aeron_compile_pbr_mesh_variants(AERON_SHADER_OUTPUTS ${AERON_SHADER_OUTPUT_DIR}
    ${AERON_GENERATED_INCLUDE_DIR}/aeron_pbr_mesh_variants.inc ${AERON_DEBUG_UI})
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(AERON_SHADER_OUTPUTS ${AERON_SHADER_OUTPUTS} PARENT_SCOPE)
endif()

set(AERON_FSR3_SHADERGEN_EXECUTABLE "" CACHE FILEPATH
    "Optional host-native Aeron FSR shader generator for cross-compiling")
if(AERON_FSR3_SHADERGEN_EXECUTABLE)
    if(NOT EXISTS "${AERON_FSR3_SHADERGEN_EXECUTABLE}")
        message(FATAL_ERROR
            "AERON_FSR3_SHADERGEN_EXECUTABLE does not exist: ${AERON_FSR3_SHADERGEN_EXECUTABLE}")
    endif()
    set(AERON_FSR3_SHADERGEN_COMMAND ${AERON_FSR3_SHADERGEN_EXECUTABLE})
    set(AERON_FSR3_SHADERGEN_DEPENDS ${AERON_FSR3_SHADERGEN_EXECUTABLE})
else()
    if(CMAKE_CROSSCOMPILING)
        message(FATAL_ERROR
            "Cross-compiling requires a host-native AERON_FSR3_SHADERGEN_EXECUTABLE")
    endif()
    aeron_add_fsr3_shadergen()
    set(AERON_FSR3_SHADERGEN_COMMAND $<TARGET_FILE:aeron_fsr3_shadergen>)
    set(AERON_FSR3_SHADERGEN_DEPENDS aeron_fsr3_shadergen)
endif()

set(AERON_FSR3_MANIFEST
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/fsr3/fsr3_shaders.yaml)
set(AERON_FSR3_GPU_INCLUDE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-fsr3/include/FidelityFX/gpu)
set(AERON_FSR3_GENERATED_DIR
    ${CMAKE_CURRENT_BINARY_DIR}/generated/fsr3)
file(GLOB_RECURSE AERON_FSR3_GPU_HEADERS
    ${AERON_FSR3_GPU_INCLUDE}/*.h)

add_custom_command(
    OUTPUT ${AERON_FSR3_GENERATED_DIR}/fsr3_shader_bundle.stamp
    COMMAND ${AERON_FSR3_SHADERGEN_COMMAND}
        --manifest ${AERON_FSR3_MANIFEST}
        --gpu-include ${AERON_FSR3_GPU_INCLUDE}
        --generated-dir ${AERON_FSR3_GENERATED_DIR}
        --shader-output-dir ${AERON_SHADER_OUTPUT_DIR}
        --shadercross ${AERON_SHADERCROSS_EXECUTABLE}
        --formats ${AERON_SHADER_FORMATS_CSV}
    BYPRODUCTS
        ${AERON_FSR3_GENERATED_DIR}/include/aeron_fsr3_shader_manifest.generated.h
        ${AERON_FSR3_GENERATED_DIR}/fsr3_shader_inventory.yaml
    DEPENDS
        ${AERON_FSR3_SHADERGEN_DEPENDS}
        ${AERON_FSR3_MANIFEST}
        ${AERON_FSR3_GPU_HEADERS}
        ${AERON_SHADERCROSS_EXECUTABLE}
    VERBATIM
    COMMENT "Generating and validating FSR 3.1.4 shader variants"
)
add_custom_target(aeron_fsr3_shaders
    DEPENDS ${AERON_FSR3_GENERATED_DIR}/fsr3_shader_bundle.stamp)

# The programs that start aeron's renderer depend on this target, so that
# building them compiles the shaders that they load. The libraries don't, so
# that tools which only link them, such as the cooker, don't compile them.
add_custom_target(aeron_shaders DEPENDS ${AERON_SHADER_OUTPUTS})
add_dependencies(aeron_shaders aeron_fsr3_shaders)

set(AERON_SOURCES
    src/aeron.c
    src/atlas_pack.c
    src/audio.c
    src/audio_hrtf.c
    src/config_file.c
    src/diagnostics.c
    src/dialog.c
    src/events.c
    src/gamepad.c
    src/head_tracker.c
    src/head_tracker_math.c
    src/head_tracker_udp.c
    src/image.c
    src/image_read.c
    src/image_write.c
    src/input.c
    src/log.c
    src/mesh_normals.c
    src/numeric.c
    src/paths.c
    src/random.c
    src/relaunch.c
    src/render_backend.c
    # Math only. It is here and not in aeron_scene because the head tracker
    # uses it.
    src/scene/view_rig.c
    src/surface.c
    src/sync.c
    src/system_info.c
    src/time.c
    src/vfs.c
    src/vfs_iso9660.c
    src/window.c
    src/xr/xr_input.c
    src/xr/xr_session.c
)

add_library(aeron ${AERON_SOURCES})

# Only the files in src/xr use the vendored OpenXR headers.
if(AERON_XR)
    target_sources(aeron PRIVATE
        src/xr/xr_frame.c
        src/xr/xr_loader.c
        src/xr/xr_mask.c
        src/xr/xr_models.c
        src/xr/xr_state.c
        src/xr/xr_swapchain.c)
    target_compile_definitions(aeron PRIVATE AERON_XR=1)
    target_include_directories(aeron PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/include)
else()
    target_compile_definitions(aeron PRIVATE AERON_XR=0)
endif()

# The built-in HRTF data set for headphone output, OpenAL Soft's default
# (third_party/openal-soft-hrtf), embedded as a C array.
set(AERON_HRTF_DATA "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openal-soft-hrtf/Default HRTF.mhr")
set(AERON_HRTF_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/aeron_hrtf_default.c")
add_custom_command(
    OUTPUT "${AERON_HRTF_SOURCE}"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${AERON_HRTF_DATA}" "-DOUTPUT=${AERON_HRTF_SOURCE}"
        -DSYMBOL=aeron_hrtf_default -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake"
    DEPENDS "${AERON_HRTF_DATA}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake"
    COMMENT "Embedding the default HRTF data set"
    VERBATIM)
target_sources(aeron PRIVATE "${AERON_HRTF_SOURCE}")
# The HRTF filtering is the costly part of mixing. Optimizing it in Debug
# builds too lets them mix 32 HRTF voices in real time. -O3, because GCC
# only vectorizes its main loop at -O3.
if(NOT MSVC)
    set_source_files_properties(src/audio_hrtf.c PROPERTIES
        COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O3>")
endif()

set_target_properties(aeron PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(aeron
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# stb_image and stb_image_write. Only src/image_read.c and src/image_write.c
# use them, and compile them as static functions.
set_source_files_properties(src/image_read.c src/image_write.c PROPERTIES
    INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)

foreach(format IN LISTS AERON_SHADER_FORMATS)
    target_compile_definitions(aeron PRIVATE AERON_SHADER_FORMAT_${format}=1)
endforeach()

if(SDL3_VERSION VERSION_GREATER_EQUAL "3.4.0" AND AERON_VULKAN_INCLUDE_DIR)
    target_include_directories(aeron PRIVATE ${AERON_VULKAN_INCLUDE_DIR})
    target_compile_definitions(aeron PRIVATE AERON_HAS_VULKAN_FP16_DEVICE_OPTIONS=1)
endif()

# SDL_GPU capture annotations default to the compiler's debug/release policy
# (enabled without NDEBUG, disabled with it). Profiling optimized builds can
# force them on without changing source.
set(AERON_GPU_DEBUG_LABELS "AUTO" CACHE STRING
    "SDL_GPU debug labels: AUTO, ON, or OFF")
set_property(CACHE AERON_GPU_DEBUG_LABELS PROPERTY STRINGS AUTO ON OFF)
if(AERON_GPU_DEBUG_LABELS STREQUAL "ON")
    target_compile_definitions(aeron PRIVATE AERON_GPU_DEBUG_LABELS=1)
elseif(AERON_GPU_DEBUG_LABELS STREQUAL "OFF")
    target_compile_definitions(aeron PRIVATE AERON_GPU_DEBUG_LABELS=0)
elseif(NOT AERON_GPU_DEBUG_LABELS STREQUAL "AUTO")
    message(FATAL_ERROR "AERON_GPU_DEBUG_LABELS must be AUTO, ON, or OFF")
endif()

target_link_libraries(aeron
    PUBLIC
        SDL3::SDL3
    PRIVATE
        aeron_yaml
)


if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(aeron PRIVATE src/crash_handler_linux.c)
endif()

if(WIN32)
    target_sources(aeron PRIVATE src/crash_handler_win32.c src/head_tracker_trackir_win32.c)
    # ws2_32 is for the head tracker's UDP socket.
    target_link_libraries(aeron PRIVATE advapi32 bcrypt shell32 ws2_32)
endif()

if(AERON_ENABLE_DPLAY AND NOT AERON_ENABLE_COMPAT)
    message(FATAL_ERROR "AERON_ENABLE_DPLAY requires AERON_ENABLE_COMPAT")
endif()

if(AERON_ENABLE_COMPAT)
    set(AERON_COMPAT_SOURCES
        src/compat/config.c
        src/compat/ddraw.c
        src/compat/d3d.c
        src/compat/dinput.c
        src/compat/dsound.c
        src/compat/guids.c
        src/compat/winmm_joystick.c
    )
    if(AERON_ENABLE_DPLAY)
        # The directory worker uses curl_multi_poll/wakeup; ICE uses libjuice's shared worker.
        find_package(CURL 7.68 REQUIRED COMPONENTS HTTPS AsynchDNS)
        find_package(Threads REQUIRED)
        set(AERON_LIBJUICE_SOURCES
            third_party/libjuice/src/addr.c
            third_party/libjuice/src/agent.c
            third_party/libjuice/src/base64.c
            third_party/libjuice/src/conn.c
            third_party/libjuice/src/conn_mux.c
            third_party/libjuice/src/conn_poll.c
            third_party/libjuice/src/conn_thread.c
            third_party/libjuice/src/const_time.c
            third_party/libjuice/src/crc32.c
            third_party/libjuice/src/hash.c
            third_party/libjuice/src/hmac.c
            third_party/libjuice/src/ice.c
            third_party/libjuice/src/juice.c
            third_party/libjuice/src/log.c
            third_party/libjuice/src/random.c
            third_party/libjuice/src/server.c
            third_party/libjuice/src/stun.c
            third_party/libjuice/src/tcp.c
            third_party/libjuice/src/timestamp.c
            third_party/libjuice/src/turn.c
            third_party/libjuice/src/udp.c
        )
        add_library(aeron_juice STATIC ${AERON_LIBJUICE_SOURCES})
        target_include_directories(aeron_juice
            PUBLIC third_party/libjuice/include
            PRIVATE
                third_party/libjuice/include/juice
                third_party/libjuice/src)
        target_compile_definitions(aeron_juice
            PUBLIC JUICE_STATIC
            PRIVATE NO_SERVER USE_NETTLE=0 $<$<CONFIG:Release>:RELEASE=1>)
        target_link_libraries(aeron_juice PRIVATE Threads::Threads)
        set_target_properties(aeron_juice PROPERTIES
            C_STANDARD 11
            C_STANDARD_REQUIRED ON
            C_EXTENSIONS ON
            POSITION_INDEPENDENT_CODE ON)
        if(WIN32)
            target_compile_definitions(aeron_juice PRIVATE WIN32_LEAN_AND_MEAN)
            if(MSVC)
                target_compile_definitions(aeron_juice PRIVATE
                    NOMINMAX _CRT_SECURE_NO_WARNINGS)
            endif()
            target_link_libraries(aeron_juice PRIVATE ws2_32 bcrypt)
        endif()
        list(APPEND AERON_COMPAT_SOURCES
            src/compat/dplay.c
            src/compat/dplay_directory.c
            src/compat/dplay_directory_json.c
            src/compat/dplay_http.c
            src/compat/dplay_ice.c
            src/compat/dplay_roster.c
            src/compat/dplay_session.c
            src/compat/dplay_transport.c
        )
    endif()
    if(AERON_ENABLE_AUDIO_DECODE)
        list(APPEND AERON_COMPAT_SOURCES src/compat/winmm_audio.c)
    endif()
    add_library(aeron_compat STATIC ${AERON_COMPAT_SOURCES})
    set_target_properties(aeron_compat PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_compat
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(aeron_compat PUBLIC aeron)
    if(AERON_ENABLE_DPLAY)
        target_link_libraries(aeron_compat PRIVATE CURL::libcurl aeron_juice aeron_cjson)
        if(WIN32)
            target_link_libraries(aeron_compat PRIVATE ws2_32)
        elseif(UNIX AND NOT APPLE)
            target_link_libraries(aeron_compat PRIVATE m)
        endif()
        add_executable(aeron-netprobe EXCLUDE_FROM_ALL tools/netprobe/netprobe.c)
        target_link_libraries(aeron-netprobe PRIVATE aeron_compat)
        set_target_properties(aeron-netprobe PROPERTIES
            C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
        if(MSVC)
            target_compile_options(aeron-netprobe PRIVATE /W4)
        else()
            target_compile_options(aeron-netprobe PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endif()
    if(AERON_ENABLE_AUDIO_DECODE)
        target_link_libraries(aeron_compat PRIVATE aeron_audio_decode SDL3::SDL3)
    endif()
    if(MSVC)
        target_compile_options(aeron_compat PRIVATE /W4)
    else()
        target_compile_options(aeron_compat PRIVATE -Wall -Wextra -Wpedantic -Wno-deprecated-declarations)
    endif()
endif()

option(AERON_ENABLE_HTTP "Build aeron_http, which downloads files over HTTPS with libcurl" OFF)
if(AERON_ENABLE_HTTP)
    # Without AsynchDNS, the connection time limit doesn't cover the lookup
    # of the server's name.
    find_package(CURL 7.68 REQUIRED COMPONENTS HTTPS AsynchDNS)
    add_library(aeron_http STATIC src/http.c)
    set_target_properties(aeron_http PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_http PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(aeron_http PRIVATE CURL::libcurl SDL3::SDL3)
endif()

option(AERON_ENABLE_UPDATE "Build aeron_update, which reads a game's signed update feed, and downloads and installs its update package" OFF)
if(AERON_ENABLE_UPDATE)
    # slhdsa-c checks SLH-DSA-SHA2-192s signatures and computes SHA-512.
    add_library(aeron_slhdsa STATIC
        third_party/slhdsa-c/sha2_256.c
        third_party/slhdsa-c/sha2_512.c
        third_party/slhdsa-c/slh_dsa.c
        third_party/slhdsa-c/slh_sha2.c
    )
    target_include_directories(aeron_slhdsa PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/slhdsa-c
    )
    set_target_properties(aeron_slhdsa PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    # The updater's tests sign with this library. A signature takes half a
    # second with optimization, and several seconds without.
    if(NOT MSVC)
        target_compile_options(aeron_slhdsa PRIVATE -O2)
    endif()

    add_library(aeron_update STATIC
        src/update/feed.c
        src/update/names.c
        src/update/stage.c
        src/update/state.c
        src/update/status.c
        src/update/swap.c
        src/update/tar.c
        src/update/verify.c
    )
    if(WIN32)
        target_sources(aeron_update PRIVATE src/update/files_win32.c src/update/lock_win32.c)
    else()
        target_sources(aeron_update PRIVATE src/update/files_posix.c src/update/lock_posix.c)
    endif()
    set_target_properties(aeron_update PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_update PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(aeron_update PRIVATE aeron_slhdsa aeron_cjson ${AERON_ZSTD})
    if(MSVC)
        target_compile_options(aeron_update PRIVATE /W4)
    else()
        target_compile_options(aeron_update PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    # The part of the updater that aeron itself calls: Aeron_Init and
    # Aeron_Shutdown install a staged build, and the AeronUpdate_ functions
    # download with aeron_http.
    if(NOT AERON_ENABLE_HTTP)
        message(FATAL_ERROR "AERON_ENABLE_UPDATE needs AERON_ENABLE_HTTP")
    endif()
    target_sources(aeron PRIVATE src/update.c)
    target_compile_definitions(aeron PRIVATE AERON_HAS_UPDATE=1)
    target_link_libraries(aeron PRIVATE aeron_update aeron_http)

    # Tests what the feed reader must refuse, and what the swap does when it
    # fails or is stopped. It needs no network. It is built whenever the
    # library is, and not only with the tools, so that every build with the
    # updater can run it.
    add_executable(aeron_update_test tests/update_test.c)
    target_include_directories(aeron_update_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/update)
    target_link_libraries(aeron_update_test PRIVATE aeron_update aeron_slhdsa)
    set_target_properties(aeron_update_test PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(MSVC)
        target_compile_options(aeron_update_test PRIVATE /W4)
    else()
        target_compile_options(aeron_update_test PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    # Updates a small install of itself on the real system, with a library
    # that it has loaded (tests/update_selftest.c). Run it from the folder
    # that holds both files.
    add_library(aeron_update_selftest_lib MODULE tests/update_selftest_lib.c)
    set_target_properties(aeron_update_selftest_lib PROPERTIES
        PREFIX ""
        OUTPUT_NAME update_selftest_lib
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    add_executable(aeron_update_selftest tests/update_selftest.c)
    add_dependencies(aeron_update_selftest aeron_update_selftest_lib)
    target_include_directories(aeron_update_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/update)
    target_compile_definitions(aeron_update_selftest PRIVATE
        SELFTEST_LIBRARY="$<TARGET_FILE_NAME:aeron_update_selftest_lib>")
    target_link_libraries(aeron_update_selftest PRIVATE
        aeron_update aeron_slhdsa ${AERON_ZSTD} ${CMAKE_DL_LIBS})
    set_target_properties(aeron_update_selftest PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(MSVC)
        target_compile_options(aeron_update_selftest PRIVATE /W4)
    else()
        target_compile_options(aeron_update_selftest PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

option(AERON_ENABLE_AUDIO_DECODE "Build the FFmpeg-backed Aeron audio decoder" OFF)
option(AERON_ENABLE_VIDEO "Build the FFmpeg-backed Aeron video player" ON)

if(AERON_ENABLE_AUDIO_DECODE OR AERON_ENABLE_VIDEO)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG_MEDIA REQUIRED IMPORTED_TARGET
        libavformat
        libavcodec
        libavutil
        libswresample
    )

    add_library(aeron_ffmpeg_vfs STATIC src/ffmpeg_vfs_io.c)
    set_target_properties(aeron_ffmpeg_vfs PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_ffmpeg_vfs
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(aeron_ffmpeg_vfs
        PUBLIC aeron
        PRIVATE PkgConfig::FFMPEG_MEDIA
    )
endif()

if(AERON_ENABLE_AUDIO_DECODE)
    add_library(aeron_audio_decode STATIC src/audio_decode.c)
    set_target_properties(aeron_audio_decode PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_audio_decode
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(aeron_audio_decode
        PUBLIC aeron
        PRIVATE aeron_ffmpeg_vfs PkgConfig::FFMPEG_MEDIA
    )
    if(MSVC)
        target_compile_options(aeron_audio_decode PRIVATE /W4)
    else()
        target_compile_options(aeron_audio_decode PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(AERON_ENABLE_VIDEO)
    pkg_check_modules(FFMPEG_VIDEO REQUIRED IMPORTED_TARGET libswscale)

    add_library(aeron_video
        src/video.c
        src/video_decode.c
    )
    set_target_properties(aeron_video PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_include_directories(aeron_video
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(aeron_video
        PUBLIC
            aeron
        PRIVATE
            aeron_ffmpeg_vfs
            PkgConfig::FFMPEG_MEDIA
            PkgConfig::FFMPEG_VIDEO
            SDL3::SDL3
    )
    if(MSVC)
        target_compile_options(aeron_video PRIVATE /W4)
    else()
        target_compile_options(aeron_video PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

# AMD FidelityFX FSR 3.1.4 host implementation. The public Aeron API remains C;
# this private target contains AMD's C++ host scheduler and object management.
add_library(aeron_fsr3_host STATIC
    third_party/fidelityfx-fsr3/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp
    third_party/fidelityfx-fsr3/src/shared/ffx_assert.cpp
    third_party/fidelityfx-fsr3/src/shared/ffx_message.cpp
    third_party/fidelityfx-fsr3/src/shared/ffx_object_management.cpp
)
target_include_directories(aeron_fsr3_host
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-fsr3/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-fsr3/src/shared
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-fsr3/src/components
        ${CMAKE_CURRENT_SOURCE_DIR}/src/fsr3
)
target_compile_features(aeron_fsr3_host PUBLIC cxx_std_17)
if(MSVC)
    target_compile_options(aeron_fsr3_host PRIVATE /W3)
else()
    target_compile_options(aeron_fsr3_host PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# Reusable SDL_GPU backend for the FSR 3.1.4 host scheduler. The public
# temporal-upscaler facade is added to this target below.
add_library(aeron_fsr3 STATIC
    src/fsr3/backend.cpp
    src/fsr3/temporal.cpp
)
target_include_directories(aeron_fsr3
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/fsr3
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-fsr3/include
        ${AERON_FSR3_GENERATED_DIR}/include
)
target_compile_features(aeron_fsr3 PUBLIC cxx_std_17)
target_link_libraries(aeron_fsr3 PUBLIC aeron PRIVATE aeron_fsr3_host)
add_dependencies(aeron_fsr3 aeron_fsr3_shaders)
if(MSVC)
    target_compile_options(aeron_fsr3 PRIVATE /W4)
else()
    target_compile_options(aeron_fsr3 PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-braces)
endif()

if(MSVC)
    target_compile_options(aeron PRIVATE /W4)
else()
    target_compile_options(aeron PRIVATE -Wall -Wextra -Wpedantic -Wno-deprecated-declarations -fno-common)
endif()

# ---------- Dear ImGui and debug UI ----------
if(AERON_DEBUG_UI OR AERON_BUILD_TOOLS)
    enable_language(CXX)

    add_library(aeron_imgui STATIC
        third_party/imgui/imgui.cpp
        third_party/imgui/imgui_draw.cpp
        third_party/imgui/imgui_tables.cpp
        third_party/imgui/imgui_widgets.cpp
        third_party/imgui/backends/imgui_impl_sdl3.cpp
        third_party/imgui/backends/imgui_impl_sdlgpu3.cpp
    )

    target_include_directories(aeron_imgui PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)
    target_link_libraries(aeron_imgui PUBLIC SDL3::SDL3)
    target_compile_features(aeron_imgui PUBLIC cxx_std_17)
    set_property(TARGET aeron_imgui PROPERTY POSITION_INDEPENDENT_CODE ON)

    if(NOT MSVC)
        target_compile_options(aeron_imgui PRIVATE
            -Wno-pedantic -Wno-unused-but-set-variable -Wno-unused-result)
    endif()
endif()

# The debug host remains part of aeron, while the shared ImGui context and
# SDL backends live in aeron_imgui for reuse by standalone asset tools.
if(AERON_DEBUG_UI)
    target_sources(aeron PRIVATE src/debug_ui.cpp src/audio_debug.cpp)
    target_link_libraries(aeron PUBLIC aeron_imgui)
    target_compile_definitions(aeron PUBLIC AERON_DEBUG_UI=1)
    target_compile_features(aeron PUBLIC cxx_std_17)
endif()

# ---------- aeron_scene — shared mid-level scene / asset layer ----------
#
# Phase C of the shared-architecture migration: game-agnostic asset and
# scene modules extracted from the TIE remaster shell. Games translate
# their own snapshots into these primitives; game-specific shading and
# formats stay game-side. Grows toward AeronScene3D / AeronDrawList2D;
# current contents are the C1 asset layer.
add_library(aeron_cgltf STATIC
    tools/gltf_cook/cgltf_impl.c
)
target_include_directories(aeron_cgltf PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cgltf
)
set_target_properties(aeron_cgltf PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
# Its node transforms feed game simulation data: no floating-point contraction.
target_compile_options(aeron_cgltf PRIVATE -ffp-contract=off)

# meshoptimizer: the simplifier, for the generated levels of detail, and the
# index generator and vertex cache optimizer, for the scene's shadow index
# buffers (mesh.c). The simplifier's output goes into cooked files, so it is
# built without contracting floating-point operations, like flight_data.c.
add_library(aeron_meshoptimizer STATIC
    third_party/meshoptimizer/allocator.cpp
    third_party/meshoptimizer/indexgenerator.cpp
    third_party/meshoptimizer/simplifier.cpp
    third_party/meshoptimizer/vcacheoptimizer.cpp
)
target_include_directories(aeron_meshoptimizer PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/meshoptimizer
)
if(MSVC)
    target_compile_options(aeron_meshoptimizer PRIVATE /fp:precise)
else()
    target_compile_options(aeron_meshoptimizer PRIVATE -ffp-contract=off)
endif()

if(AERON_BUILD_TOOLS)
    # xatlas: the charts and the packing of the emissive light's lightmap
    # (tools/gltf_cook/emissive_light_charts.c), through its C API. Only the
    # cooker links it.
    add_library(aeron_xatlas STATIC third_party/xatlas/xatlas.cpp)
    target_include_directories(aeron_xatlas PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xatlas)
    target_compile_definitions(aeron_xatlas PRIVATE XATLAS_C_API=1)
    find_package(Threads REQUIRED)
    target_link_libraries(aeron_xatlas PRIVATE Threads::Threads)
    set_target_properties(aeron_xatlas PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED ON)
endif()

add_library(aeron_cjson STATIC
    third_party/cjson/cJSON.c
)
target_include_directories(aeron_cjson PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson
)
set_target_properties(aeron_cjson PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

add_library(aeron_opt STATIC
    tools/opt2gltf/opt.c
    tools/opt2gltf/opt_upgrade.c
    tools/opt2gltf/opt_write.c
)
target_include_directories(aeron_opt
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/opt2gltf
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash
)
set_target_properties(aeron_opt PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
# The OPT image writer's output feeds game simulation data: no floating-point
# contraction.
if(MSVC)
    set_source_files_properties(tools/opt2gltf/opt_write.c PROPERTIES COMPILE_OPTIONS "/fp:precise")
else()
    set_source_files_properties(tools/opt2gltf/opt_write.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
endif()

# The OPT to glTF conversion (tools/opt2gltf/opt_gltf.h). The engine runs it
# on original OPTs. File writing and the XWAU reading and writing of the
# converter are in opt2gltf_tool.
add_library(opt2gltf_lib STATIC
    tools/opt2gltf/opt_gltf.c
    tools/opt2gltf/opt_gltf_document.c
    tools/opt2gltf/opt_gltf_material.c
    tools/opt2gltf/opt_gltf_mesh.c
    third_party/mikktspace/mikktspace.c
)
target_include_directories(opt2gltf_lib
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/opt2gltf
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mikktspace
)
target_link_libraries(opt2gltf_lib PUBLIC aeron_opt aeron_cgltf aeron PRIVATE aeron_cjson aeron_flight_model)
if(NOT MSVC)
    target_link_libraries(opt2gltf_lib PUBLIC m)
endif()
set_target_properties(opt2gltf_lib PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
# The converted models feed game simulation data: no floating-point contraction.
target_compile_options(opt2gltf_lib PRIVATE -ffp-contract=off)

# ---------- aeron_collision — triangle BVH for collision queries ----------
#
# Deterministic face BVH, its cooked AERON_flight_model serialization and
# verification, and candidate queries. Results must be bit-identical across
# compilers and architectures: no floating-point contraction.
add_library(aeron_collision STATIC
    src/collision/face_bvh.c
    src/collision/hash.c
)

set_target_properties(aeron_collision PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(aeron_collision
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash
)

if(MSVC)
    target_compile_options(aeron_collision PRIVATE /W4 /fp:precise)
else()
    target_compile_options(aeron_collision PRIVATE -Wall -Wextra -Wpedantic -fno-common -ffp-contract=off)
    target_link_libraries(aeron_collision PRIVATE m)
endif()

# ---------- aeron_flight_model — CPU-only flight model layer ----------
#
# AERON_flight_model parsing and the merged CPU-side render arrays. No GPU
# dependency, so game simulation cores and the asset cooker link it without
# aeron_scene. Diagnostics use the host-provided SDL_Log symbol.
add_library(aeron_flight_model STATIC
    src/asset/flight_model.c
    src/asset/flight_emissive_light.c
    src/asset/flight_light_look.c
    src/asset/flight_probes.c
    src/asset/flight_names.c
    src/asset/flight_tags.c
    src/asset/opt_sim_model.c
    src/asset/opt_sim_image.c
    src/scene/gltf_mesh.c
)

set_target_properties(aeron_flight_model PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(aeron_flight_model
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(aeron_flight_model
    PUBLIC
        aeron_collision
    PRIVATE
        aeron_opt
        aeron_cgltf
        aeron_cjson
        ${AERON_ZSTD}
)

# Simulation data derived here must be bit-identical across compilers and
# architectures: no floating-point contraction.
if(MSVC)
    target_compile_options(aeron_flight_model PRIVATE /W4 /fp:precise)
else()
    target_compile_options(aeron_flight_model PRIVATE -Wall -Wextra -Wpedantic -Wno-deprecated-declarations -fno-common -ffp-contract=off)
endif()

add_library(aeron_scene STATIC
    src/scene/ktx2_reader.c
    src/scene/image_cache.c
    src/scene/sprite_atlas.c
    src/scene/blend_ramp.c
    src/scene/scene3d.c
    src/scene/clustered_lights.c
    src/scene/light_list.c
    src/scene/probe_occlusion.c
    src/scene/planar_reflection.c
    src/scene/view_area.c
    src/scene/fullscreen_mesh.c
    src/scene/world.c
    src/scene/settings.c
    src/scene/environment.c
    src/scene/probe_set.c
    src/scene/emissive_light.c
    src/scene/environment_library.c
    src/scene/environment_builder.c
    src/scene/billboards3d.c
    src/scene/lens_flare.c
    src/scene/mesh.c
    src/scene/mesh_pick.c
    src/scene/effect_atlas.c
    src/scene/mesh_overlay.c
    src/scene/directional_shadow.c
    src/scene/pbr.c
    src/scene/bloom.c
    src/scene/util.c
    src/scene/present.c
    src/scene/exposure.c
    src/scene/fog.c
    src/scene/sixway_flipbook.c
    src/scene/sprites.c
    src/scene/flipbook_pool.c
    src/scene/particles.c
    src/scene/ribbons.c
    src/scene/effects_target.c
    src/scene/colour_treatment.c
    src/scene/volume_effect.c
    src/scene/volume_stream.c
    src/scene/post.c
    src/scene/temporal.c
    src/scene/draw_list2d.c
    src/scene/font_atlas.c
    src/scene/font_face.c
    src/scene/rgba_upload.c
    src/scene/runtime_atlas.c
    src/scene/text2d.c
    src/scene/ui/containers.c
    src/scene/ui/context.c
    src/scene/ui/draw.c
    src/scene/ui/file_picker.c
    src/scene/ui/file_picker_fs.c
    src/scene/ui/focus.c
    src/scene/ui/layout.c
    src/scene/ui/rebind.c
    src/scene/ui/rebind_keyboard.c
    src/scene/ui/submit.c
    src/scene/ui/theme.c
    src/scene/ui/widgets.c
    src/scene/ui/widgets_list.c
    src/scene/ui/widgets_text.c
    src/scene/ui/window.c
)

set_target_properties(aeron_scene PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(aeron_scene
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
        ${AERON_GENERATED_INCLUDE_DIR}
)

target_link_libraries(aeron_scene
    PUBLIC
        aeron
        aeron_flight_model
    PRIVATE
        aeron_yaml
        aeron_fsr3
        aeron_meshoptimizer
        ${AERON_ZSTD}
)

# The Environment debug tool exists only with the ImGui overlay.
if(AERON_DEBUG_UI)
    target_sources(aeron_scene PRIVATE src/scene/environment_debug.cpp)
endif()
if(MSVC)
    target_compile_options(aeron_scene PRIVATE /W4)
else()
    target_compile_options(aeron_scene PRIVATE -Wall -Wextra -Wpedantic -Wno-deprecated-declarations -fno-common)
endif()

# opt2gltf converts 1998 LucasArts OPT ship models to glTF 2.0 (.gltf, .bin
# and .png). It keeps the engine-specific data that the scene renderer reads:
# mesh_type, rotation axes and pivots, hardpoints, and paint-scheme variants
# through KHR_materials_variants. It was moved from the TIE repository (plan
# E1) so that the asset pipelines of both games share one converter. The host
# tool uses Aeron's CPU-only normal builder and has its own copy of the OPT
# parser.
add_subdirectory(tools/tool_log)
add_subdirectory(tools/imgbake)
add_subdirectory(tools/tza)
if(AERON_BUILD_TOOLS)
    # Runs convolutional networks on the GPU (cnn.h). The emissive light
    # bake's denoiser and the texture restoration use it.
    add_subdirectory(tools/cnn)
    # Blurs environment cubes on the GPU (envmap_gpu.h).
    add_subdirectory(tools/envmap_gpu)
endif()
add_subdirectory(tools/gltf_cook)
if(AERON_BUILD_TOOLS)
    # Restores the colors of 8-bit textures on the GPU (texture_restore.h).
    add_subdirectory(tools/texture_restore)
    # Encodes BC7 and BC6H on the GPU (bcn_gpu.h).
    add_subdirectory(tools/bcn_gpu)
endif()
add_subdirectory(tools/fontbake)
add_subdirectory(tools/brdf_lut_gen)

add_library(aeron_asset STATIC
    src/asset/opt_model.c
    src/asset/plain_gltf_model.c
    src/asset/decode_types.c
    src/asset/bmp.c
    src/asset/abp_font.c
    src/asset/lfd.c
    src/asset/pnl.c
    src/asset/image_coverage.c
    src/asset/act.c
    src/asset/bitmap_font.c
)
target_include_directories(aeron_asset
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/opt2gltf
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/gltf_cook
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cgltf
)
target_link_libraries(aeron_asset
    PUBLIC aeron_scene
    PRIVATE opt2gltf_lib aeron_gltf_cook_lib aeron_cjson
)
if(NOT MSVC)
    target_link_libraries(aeron_asset PRIVATE m)
endif()
set_target_properties(aeron_asset PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

if(AERON_BUILD_TOOLS)
    # The readers of the X-Wing Alliance Upgrade files (tools/xwau), with the
    # model tables and the tools' utilities. They fill the data types of
    # opt_gltf.h, but they call no conversion code. opt2gltf and the mod
    # importer link this library.
    add_library(xwau_files STATIC
        tools/xwau/util.c
        tools/xwau/model_tables.c
        tools/xwau/xwau_concourse.c
        tools/xwau/xwau_config.c
        tools/xwau/xwau_dat.c
        tools/xwau/xwau_exe_patches.c
        tools/xwau/xwau_game_tables.c
        tools/xwau/xwau_mat.c
        tools/xwau/xwau_mission_tie.c
        tools/xwau/xwau_hyperspace.c
        tools/xwau/xwau_mission_settings.c
        tools/xwau/xwau_missions.c
        tools/xwau/xwau_names.c
        tools/xwau/xwau_model.c
        tools/xwau/xwau_hangar_crafts.c
        tools/xwau/xwau_object_limits.c
        tools/xwau/xwau_original_films.c
        tools/xwau/xwau_skins.c
        tools/xwau/xwau_used_models.c
        tools/xwau/xwau_weapon_models.c
        third_party/lzma/LzmaDec.c)
    target_include_directories(xwau_files
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/xwau
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lzma
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/bcdec)
    # Threads share the cache of the XWAU paths.
    find_package(Threads REQUIRED)
    target_link_libraries(xwau_files PUBLIC aeron_opt aeron_cgltf PRIVATE aeron_tool_log Threads::Threads)
    if(NOT MSVC)
        target_link_libraries(xwau_files PUBLIC m)
    endif()

    # The XWAU imports that are not models: the mission files, the
    # skyboxes, the clouds, the craft settings, the text overrides, the awards and the
    # hangars. The mod importer and its test link this library.
    add_library(xwau_import_lib STATIC
        tools/xwau/xwau_awards.c
        tools/xwau/xwau_clouds.c
        tools/xwau/xwau_craft.c
        tools/xwau/xwau_cube_faces.c
        tools/xwau/xwau_flight_settings.c
        tools/xwau/xwau_game_files.c
        tools/xwau/xwau_hangars.c
        tools/xwau/xwau_hdr_cube.c
        tools/xwau/xwau_mission_files.c
        tools/xwau/xwau_mission_sounds.c
        tools/xwau/xwau_warhead_pools.c
        tools/xwau/xwau_gunner_seats.c
        tools/xwau/xwau_objects.c
        tools/xwau/xwau_skyboxes.c
        tools/xwau/xwau_sound_banks.c
        tools/xwau/xwau_stats_profiles.c
        tools/xwau/xwau_text.c
        tools/xwau/xwau_weapon_lock.c
        tools/xwau/xwau_weapon_stats.c)
    target_link_libraries(xwau_import_lib PUBLIC xwau_files PRIVATE aeron_flight_model aeron_cjson aeron_gltf_json
        imgbake)

    # Tests the hook file rules, the skin selection, the skybox rotations and
    # the cube faces on fixed texts and images.
    add_executable(xwau_rules_test tools/xwau/tests/xwau_rules_test.c)
    target_link_libraries(xwau_rules_test PRIVATE xwau_import_lib imgbake)
    set_target_properties(xwau_rules_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

    # The parts that the game doesn't use: the conversion of one model, file
    # writing, the XWAU materials, skins, animations and Dynamic Cockpit
    # screens, and the effect library writer. They pass resolved materials to
    # opt2gltf_lib. opt2gltf and the mod importer link this library.
    add_library(opt2gltf_tool STATIC
        tools/opt2gltf/model_conversion.c
        tools/opt2gltf/opt_gltf_write.c
        tools/opt2gltf/xwau_anim.c
        tools/opt2gltf/xwau_active_cockpit.c
        tools/opt2gltf/xwau_dynamic_cockpit.c
        tools/opt2gltf/xwau_effect_bake.c
        tools/opt2gltf/xwau_gltf_material.c
        tools/opt2gltf/xwau_gltf_skins.c
        tools/opt2gltf/xwau_lava.c
        tools/opt2gltf/xwau_library.c)
    target_include_directories(opt2gltf_tool
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/opt2gltf
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cgltf
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash)
    target_link_libraries(opt2gltf_tool
        PUBLIC opt2gltf_lib xwau_files
        PRIVATE imgbake aeron_yaml_json aeron_gltf_json aeron_effect_files aeron_cjson aeron_tool_log
            Threads::Threads)
    if(NOT MSVC)
        target_link_libraries(opt2gltf_tool PUBLIC m)
    endif()

    add_executable(opt2gltf tools/opt2gltf/main.c)
    target_link_libraries(opt2gltf PRIVATE opt2gltf_tool)
    aeron_drop_unused_code(opt2gltf)
    # Linked the same way as aeron_gltf_cook (tools/gltf_cook/CMakeLists.txt),
    # which the Blender add-on packages with it: the unused libraries are
    # dropped, and a standalone MinGW build links its C runtime statically.
    if(APPLE)
        target_link_options(opt2gltf PRIVATE LINKER:-dead_strip_dylibs)
    elseif(UNIX)
        target_link_options(opt2gltf PRIVATE LINKER:--as-needed)
    endif()
    if(AERON_GLTF_COOK_STANDALONE AND WIN32 AND NOT MSVC)
        target_link_options(opt2gltf PRIVATE -static)
    endif()
    set_target_properties(opt2gltf PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
endif()

if(AERON_BUILD_TOOLS)
    add_subdirectory(tools/environment_bake)
    add_subdirectory(tools/effect_bake)

    # Tests cube arrays and 3D textures: KTX2 round trip, uploads, readback.
    add_executable(aeron_texture_layers_test tests/texture_layers_test.c)
    target_link_libraries(aeron_texture_layers_test PRIVATE aeron_scene imgbake)
    add_dependencies(aeron_texture_layers_test aeron_shaders)
    set_target_properties(aeron_texture_layers_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    file(RELATIVE_PATH TEXTURE_TEST_SHADER_DIR "${CMAKE_BINARY_DIR}" "${AERON_SHADER_OUTPUT_DIR}")
    target_compile_definitions(aeron_texture_layers_test PRIVATE TEST_SHADER_DIR="${TEXTURE_TEST_SHADER_DIR}")

    # Tests the OpenXR session state machine and the recentre math, with fake
    # OpenXR functions. It needs no headset, no window and no GPU.
    if(AERON_XR)
        add_executable(aeron_xr_session_test tests/xr_session_test.c src/xr/xr_state.c)
        target_include_directories(aeron_xr_session_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/include)
        target_compile_definitions(aeron_xr_session_test PRIVATE AERON_XR=1)
        target_link_libraries(aeron_xr_session_test PRIVATE SDL3::Headers)
        set_target_properties(aeron_xr_session_test PROPERTIES
            C_STANDARD 99
            C_STANDARD_REQUIRED ON
            C_EXTENSIONS OFF
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
        if(NOT MSVC)
            target_link_libraries(aeron_xr_session_test PRIVATE m)
            target_compile_options(aeron_xr_session_test PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endif()

    # Tests the view rig math: fields of view, view cameras, surround setups.
    # It needs no window and no GPU.
    add_executable(aeron_view_rig_test tests/view_rig_test.c src/scene/view_rig.c)
    target_include_directories(aeron_view_rig_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(aeron_view_rig_test PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(MSVC)
        target_compile_options(aeron_view_rig_test PRIVATE /W4 /fp:precise)
    else()
        target_compile_options(aeron_view_rig_test PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
        target_link_libraries(aeron_view_rig_test PRIVATE m)
    endif()

    # Tests the light lists (src/scene/light_list.h). It needs no window and
    # no GPU.
    add_executable(aeron_light_list_test tests/light_list_test.c src/scene/light_list.c)
    target_include_directories(aeron_light_list_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/scene)
    set_target_properties(aeron_light_list_test PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(MSVC)
        target_compile_options(aeron_light_list_test PRIVATE /W4 /fp:precise)
    else()
        target_compile_options(aeron_light_list_test PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
        target_link_libraries(aeron_light_list_test PRIVATE m)
    endif()

    # Tests the head tracker's math and its UDP reader. It needs no window
    # and no tracker: it sends itself datagrams on the loopback address.
    add_executable(aeron_head_tracker_test
        tests/head_tracker_test.c
        src/head_tracker_math.c
        src/head_tracker_udp.c
        src/scene/view_rig.c)
    target_include_directories(aeron_head_tracker_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    set_target_properties(aeron_head_tracker_test PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(MSVC)
        target_compile_options(aeron_head_tracker_test PRIVATE /W4 /fp:precise)
    else()
        target_compile_options(aeron_head_tracker_test PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
    endif()
    if(WIN32)
        target_link_libraries(aeron_head_tracker_test PRIVATE ws2_32)
    elseif(NOT MSVC)
        target_link_libraries(aeron_head_tracker_test PRIVATE m)
    endif()

    # Tests the audio mixer and the DirectSound shim without an audio device:
    # distance attenuation, panning and buffer cursors. With --bench, it
    # measures the cost of mixing 32 positional voices instead.
    if(TARGET aeron_compat)
        add_executable(aeron_audio_test tests/audio_test.c)
        target_include_directories(aeron_audio_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(aeron_audio_test PRIVATE aeron_compat)
        set_target_properties(aeron_audio_test PROPERTIES
            C_STANDARD 99
            C_STANDARD_REQUIRED ON
            C_EXTENSIONS OFF
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
        if(NOT MSVC)
            target_link_libraries(aeron_audio_test PRIVATE m)
        endif()
    endif()
endif()

if(AERON_BUILD_TOOLS OR AERON_BUILD_SCENE_CAPTURE)
    add_subdirectory(tools/scene_capture)
endif()

# Example apps — small windowed programs demonstrating engine subsystems.
option(AERON_BUILD_EXAMPLES "Build Aeron example apps" OFF)
if(AERON_BUILD_EXAMPLES)
    add_subdirectory(examples/ui_demo)
    add_subdirectory(examples/xr_demo)
endif()

# Include optional modules, tools and examples even when they are not built.
# Vendored third-party sources retain their upstream formatting.
file(GLOB_RECURSE AERON_FORMAT_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hpp"
)
list(APPEND AERON_FORMAT_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/fullscreen.frag.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_fill.comp.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_fill_buffer.comp.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/fullscreen.vert.hlsl"
)

find_program(AERON_CLANG_FORMAT_EXECUTABLE NAMES clang-format)
if(AERON_CLANG_FORMAT_EXECUTABLE)
    add_custom_target(aeron-format
        COMMAND "${AERON_CLANG_FORMAT_EXECUTABLE}" --style=file -i ${AERON_FORMAT_FILES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Formatting Aeron sources with clang-format"
        VERBATIM
    )
else()
    add_custom_target(aeron-format
        COMMAND "${CMAKE_COMMAND}" -E echo "clang-format was not found"
        COMMAND "${CMAKE_COMMAND}" -E false
        VERBATIM
    )
endif()

if(PROJECT_IS_TOP_LEVEL)
    add_custom_target(format DEPENDS aeron-format)
endif()
