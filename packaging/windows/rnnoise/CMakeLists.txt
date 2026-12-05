# Builds rnnoise.dll (xiph/rnnoise v0.2, BSD-3-Clause; model data CC0) for Windows, which has no system
# package. Used by .github/workflows/windows.yml:
#   cmake -S packaging/windows/rnnoise -B build-rnnoise -DRNNOISE_SRC=<checkout> -DRNNOISE_MODEL=<extracted model>
# MicForge loads the DLL at run time (src/optional/rnnoise_api.cpp); without it Noise Removal is unavailable.
cmake_minimum_required(VERSION 3.21)
project(rnnoise C)
set(CMAKE_C_STANDARD 11)
if(NOT RNNOISE_SRC OR NOT RNNOISE_MODEL)
    message(FATAL_ERROR "Set RNNOISE_SRC (xiph/rnnoise v0.2 checkout) and RNNOISE_MODEL (extracted rnnoise_data tarball)")
endif()
add_library(rnnoise SHARED
    ${RNNOISE_SRC}/src/denoise.c ${RNNOISE_SRC}/src/rnn.c ${RNNOISE_SRC}/src/pitch.c ${RNNOISE_SRC}/src/kiss_fft.c
    ${RNNOISE_SRC}/src/celt_lpc.c ${RNNOISE_SRC}/src/nnet.c ${RNNOISE_SRC}/src/nnet_default.c
    ${RNNOISE_SRC}/src/parse_lpcnet_weights.c ${RNNOISE_SRC}/src/rnnoise_tables.c ${RNNOISE_MODEL}/src/rnnoise_data.c)
target_include_directories(rnnoise PRIVATE ${RNNOISE_SRC}/src ${RNNOISE_SRC}/include ${RNNOISE_MODEL}/src)
target_compile_definitions(rnnoise PRIVATE RNNOISE_BUILD DLL_EXPORT WIN32 _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS
    OPUS_X86_MAY_HAVE_SSE OPUS_X86_MAY_HAVE_SSE2) # x64 always has SSE2 (the plain-C path needs a header v0.2 lacks)
set_target_properties(rnnoise PROPERTIES OUTPUT_NAME rnnoise PREFIX "")
install(TARGETS rnnoise RUNTIME DESTINATION .)
install(FILES ${RNNOISE_SRC}/COPYING DESTINATION . RENAME rnnoise-COPYING.txt)
