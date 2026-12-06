# effect_bake and volume_fit — offline bakes of explosion effects: six-way and flat flipbooks, volume packs
# and their lighting tables, and the volumes' flat flipbooks.

# The code both tools share: threads, text, numpy files, maths on the grids, and the VDB and EXR readers. The EXR
# reader's zlib, stb_zlib.c, is built into each program, which picks whether it brings stb_image_write.
add_library(aeron_effect_tool STATIC
    tool_threads.c
    tool_text.c
    numpy_files.c
    grid_math.c
    vdb_read.c
    exr_read.cc)
target_include_directories(aeron_effect_tool PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(aeron_effect_tool SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/tinyexr)
target_link_libraries(aeron_effect_tool PUBLIC aeron)

# The flipbook writer: the frames to keep, the flows, the pages and the YAML, and the functions that prepare its
# pictures. effect_bake uses it, and so can a game's own importer.
add_library(aeron_flipbook_bake STATIC
    flipbook_bake.c
    flat_flipbook.c
    flat_pictures.c)
target_link_libraries(aeron_flipbook_bake PUBLIC aeron_effect_tool imgbake)

add_executable(effect_bake
    effect_bake.c
    flat_bake.c
    volume_flipbook.c
    volume_render.c
    volume_grids.c
    volume_pack.c
    sixway_bake.c
    sixway_calibration.c
    sixway_light.c
    sixway_motion.c
    sixway_pages.c
    sixway_look.c
    volume_tables.c
    stb_zlib.c)
target_include_directories(effect_bake SYSTEM PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party/tinyexr
    ${PROJECT_SOURCE_DIR}/third_party/stb)
# Its libraries already have stb_image_write. volume-flipbook draws the volumes with the shaders of the build.
file(RELATIVE_PATH EFFECT_BAKE_SHADER_DIR "${CMAKE_BINARY_DIR}" "${AERON_SHADER_OUTPUT_DIR}")
target_compile_definitions(effect_bake PRIVATE STB_ZLIB_NO_WRITE EFFECT_BAKE_SHADER_DIR="${EFFECT_BAKE_SHADER_DIR}")
# imgbake, through aeron_flipbook_bake, has the BC7 and BC5 encoders and zstd; the six-way flipbooks' light and fire
# are in BC6H; aeron_scene draws the volumes.
target_link_libraries(effect_bake PRIVATE aeron_flipbook_bake imgbake_bc6h aeron_scene)
add_dependencies(effect_bake aeron_shaders)
aeron_drop_unused_code(effect_bake)

# The explosion volume's look fitted to EmberGen's renders.
add_executable(volume_fit
    volume_fit.c
    volume_fit_march.c
    volume_fit_solve.c
    volume_tables.c
    stb_zlib.c)
target_include_directories(volume_fit SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_link_libraries(volume_fit PRIVATE aeron_effect_tool)

foreach(tool effect_bake volume_fit)
    set_target_properties(${tool} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    foreach(config IN LISTS CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${config}" config_upper)
        set_target_properties(${tool} PROPERTIES RUNTIME_OUTPUT_DIRECTORY_${config_upper} ${CMAKE_BINARY_DIR})
    endforeach()
endforeach()
