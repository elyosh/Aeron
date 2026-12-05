# imgbake — shared encoder backend for replacement assets.
#
# Provides HD upscaling, atlas packing, KTX2 (BC7/BC6H/BC5/RGBA16F + zstd)
# encoding, PNG, JPEG and Radiance HDR I/O, environment-cube filtering, palette
# helpers, and TTF/glyph font-atlas baking.
#
# Image containers (Image8/AnimImage) come from delt.h/anim.h as TYPES
# only; the DELT/ANIM decoders stay game-side (each baker fills the
# containers from its own source format). Host build only.

enable_language(CXX)

set(IMGBAKE_TP ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party)

# BC6H, and BC7 when it is there, use the ISPC Texture Compressor
# (third_party/ispc_texcomp), whose kernel is compiled by the ISPC compiler
# for the target CPU. It is a separate library, imgbake_ispc, so the
# libraries that don't use it need no ISPC. The add-on's cooker
# (AERON_GLTF_COOK_STANDALONE) doesn't build it: its BC7 uses bc7enc.
if(DEFINED AERON_ISPC_EXECUTABLE AND AERON_ISPC_EXECUTABLE STREQUAL "")
    unset(AERON_ISPC_EXECUTABLE CACHE)
endif()
find_program(AERON_ISPC_EXECUTABLE NAMES ispc
    DOC "Path to the ISPC compiler (1.30 or later) used for imgbake's BC6H encoder")
set(AERON_ISPC_KERNEL_DIR "" CACHE PATH
    "A folder with the kernel already compiled by tools/imgbake/ispc_kernel.cmake for this system; ISPC isn't run")
include(${CMAKE_CURRENT_SOURCE_DIR}/ispc_kernel.cmake)
imgbake_ispc_kernel_settings(${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR} ${CMAKE_C_OUTPUT_EXTENSION}
    IMGBAKE_ISPC_FLAGS imgbake_ispc_files)
if(AERON_ISPC_KERNEL_DIR)
    set(IMGBAKE_ISPC_DIR ${AERON_ISPC_KERNEL_DIR})
else()
    set(IMGBAKE_ISPC_DIR ${CMAKE_CURRENT_BINARY_DIR}/ispc)
endif()
list(TRANSFORM imgbake_ispc_files PREPEND ${IMGBAKE_ISPC_DIR}/)
set(IMGBAKE_ISPC_OBJ ${IMGBAKE_ISPC_DIR}/kernel${CMAKE_C_OUTPUT_EXTENSION})
set(IMGBAKE_ISPC_HEADER ${IMGBAKE_ISPC_DIR}/kernel_ispc.h)
set(IMGBAKE_ISPC_OUTPUTS ${imgbake_ispc_files})
list(REMOVE_ITEM IMGBAKE_ISPC_OUTPUTS ${IMGBAKE_ISPC_HEADER})
if(AERON_ISPC_KERNEL_DIR)
    foreach(file ${imgbake_ispc_files})
        if(NOT EXISTS ${file})
            message(FATAL_ERROR "imgbake: AERON_ISPC_KERNEL_DIR has no ${file}")
        endif()
    endforeach()
    set(IMGBAKE_HAVE_ISPC ON)
elseif(AERON_ISPC_EXECUTABLE AND IMGBAKE_ISPC_FLAGS)
    add_custom_command(
        OUTPUT ${imgbake_ispc_files}
        COMMAND ${CMAKE_COMMAND} -DISPC=${AERON_ISPC_EXECUTABLE} -DSYSTEM=${CMAKE_SYSTEM_NAME}
                -DPROCESSOR=${CMAKE_SYSTEM_PROCESSOR} -DEXTENSION=${CMAKE_C_OUTPUT_EXTENSION}
                -DOUT=${IMGBAKE_ISPC_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/ispc_kernel.cmake
        DEPENDS ${IMGBAKE_ISPC_KERNEL_SOURCE} ${CMAKE_CURRENT_SOURCE_DIR}/ispc_kernel.cmake
        COMMENT "ISPC texture compressor kernel"
        VERBATIM)
    set(IMGBAKE_HAVE_ISPC ON)
else()
    set(imgbake_ispc_problem "the ISPC compiler was not found (brew install ispc, the distribution's ispc package, or a release from https://github.com/ispc/ispc/releases; or set AERON_ISPC_EXECUTABLE)")
    if(AERON_ISPC_EXECUTABLE)
        set(imgbake_ispc_problem "ISPC has no target for processor '${CMAKE_SYSTEM_PROCESSOR}'")
    endif()
    if(AERON_BUILD_TOOLS AND NOT AERON_GLTF_COOK_STANDALONE)
        message(FATAL_ERROR "imgbake: ${imgbake_ispc_problem}")
    endif()
    message(STATUS "imgbake: ${imgbake_ispc_problem}; imgbake_bc6h cannot be built")
    add_custom_command(
        OUTPUT ${imgbake_ispc_files}
        COMMAND ${CMAKE_COMMAND} -E echo "imgbake: ${imgbake_ispc_problem}"
        COMMAND ${CMAKE_COMMAND} -E false
        VERBATIM)
    set(IMGBAKE_HAVE_ISPC OFF)
endif()

# The ISPC Texture Compressor: BC6H, and BC7 for imgbake when the compiler
# is there.
add_library(imgbake_ispc STATIC
    ${IMGBAKE_TP}/ispc_texcomp/ispc_texcomp.cpp
    ${IMGBAKE_ISPC_HEADER}
    ${IMGBAKE_ISPC_OUTPUTS})
target_include_directories(imgbake_ispc
    PUBLIC ${IMGBAKE_TP}/ispc_texcomp       # ispc_texcomp.h
    PRIVATE ${IMGBAKE_ISPC_DIR})            # kernel_ispc.h (generated)
if(MINGW)
    target_sources(imgbake_ispc PRIVATE ispc_chkstk_mingw.c)
endif()

add_library(imgbake STATIC
    # C: agnostic image/atlas/font backend.
    upscale.c
    atlas_pack.c
    ktx2_writer.c
    png_write.c
    png_write_atomic.c
    png_read.c
    ldr_read.c
    hdr_read.c
    envmap.c
    optical_flow.c
    palette.c
    srgb8.c
    font_atlas.c
    font_atlas_load.c
    # C++: BC codec facades over vendored encoders.
    bc7_codec.cpp
    bc5_codec.cpp
    ${IMGBAKE_TP}/bc7enc/bc7enc.cpp   # BC7 (bc7_codec)
    ${IMGBAKE_TP}/bc7enc/rgbcx.cpp)   # BC5  (bc5_codec)

target_include_directories(imgbake
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../..    # third_party/bc7enc/...
        ${IMGBAKE_TP}/bc7enc                 # rgbcx.h, bc7enc.h
        ${IMGBAKE_TP}/xxhash                 # block hashes (bc7_codec)
        ${IMGBAKE_TP}/stb)                   # stb_image*/truetype

# zstd — KTX2 supercompressionScheme=2 (aeron already requires it).
# Threads — the BC7 encoder splits large images across threads.
find_package(Threads REQUIRED)
target_link_libraries(imgbake PUBLIC aeron aeron_tool_log ${AERON_ZSTD} PRIVATE Threads::Threads)
if(IMGBAKE_HAVE_ISPC)
    target_link_libraries(imgbake PUBLIC imgbake_ispc)
    set_source_files_properties(bc7_codec.cpp PROPERTIES COMPILE_DEFINITIONS IMGBAKE_HAVE_ISPC)
endif()

set_target_properties(imgbake PROPERTIES C_STANDARD 11)
target_compile_features(imgbake PUBLIC cxx_std_17)

# The BC6H encoder and the BC6H cubemap writer (environment_bake).
add_library(imgbake_bc6h STATIC
    ktx2_writer_bc6h.c
    bc6h_codec.cpp)
target_link_libraries(imgbake_bc6h PUBLIC imgbake imgbake_ispc PRIVATE Threads::Threads)
set_target_properties(imgbake_bc6h PROPERTIES C_STANDARD 11)

# Vendored encoders trip the project's strict warnings (sign compares,
# unused locals, MSVC pragmas); they are correct upstream — suppress
# rather than patch. The encoders are tight numeric loops: force -O3 (this
# is build-host tooling). The BC6H kernel itself is compiled by ISPC.
set_source_files_properties(
    bc7_codec.cpp bc5_codec.cpp bc6h_codec.cpp
    ${IMGBAKE_TP}/bc7enc/bc7enc.cpp
    ${IMGBAKE_TP}/bc7enc/rgbcx.cpp
    ${IMGBAKE_TP}/ispc_texcomp/ispc_texcomp.cpp
    PROPERTIES COMPILE_FLAGS "-w -O3")

# Environment filtering integrates millions of samples per cube, and the
# optical flow matches millions of patch texels per pair of pictures; keep them
# optimized in debug builds too (host tooling).
if(NOT MSVC)
    set_source_files_properties(envmap.c optical_flow.c PROPERTIES COMPILE_OPTIONS "-O3")
endif()
