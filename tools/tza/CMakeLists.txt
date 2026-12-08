# Builds the TZA reader (tza.h), which loads the weights of the emissive
# light bake's denoiser and the texture restoration.
add_library(aeron_tza STATIC tza.c)
target_include_directories(aeron_tza PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(aeron_tza PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(MSVC)
    target_compile_options(aeron_tza PRIVATE /W4)
else()
    target_compile_options(aeron_tza PRIVATE -Wall -Wextra -Wpedantic -fno-common)
endif()
