# Dependency-free tests: each is a program that returns non-zero on failure.
add_executable(coder_test coder_test.cpp)
target_link_libraries(coder_test PRIVATE mp3packercpp_core)
add_test(NAME coder COMMAND coder_test)

add_executable(bitstream_test bitstream_test.cpp)
target_include_directories(bitstream_test PRIVATE ${CMAKE_SOURCE_DIR}/src/core/include)
add_test(NAME bitstream COMMAND bitstream_test)

add_executable(simd_test simd_test.cpp)
target_link_libraries(simd_test PRIVATE mp3packercpp_core)
add_test(NAME simd COMMAND simd_test)

# The fuzz target needs a compiler with libFuzzer; Apple's clang does not ship the
# runtime, so this stays opt-in rather than being built with everything else.
# Point CMAKE_CXX_COMPILER at an LLVM clang++ and configure with
# -DMP3PACKERCPP_BUILD_FUZZER=ON.
option(MP3PACKERCPP_BUILD_FUZZER "Build the libFuzzer target for Packer::process" OFF)
if(MP3PACKERCPP_BUILD_FUZZER)
    add_executable(fuzz_process fuzz_process.cpp)
    target_link_libraries(fuzz_process PRIVATE mp3packercpp_core)
    target_include_directories(fuzz_process PRIVATE ${CMAKE_SOURCE_DIR}/third_party/minimp3)
    target_compile_options(fuzz_process PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)
    target_link_options(fuzz_process PRIVATE -fsanitize=fuzzer,address,undefined)
endif()

add_executable(scalefactor_test scalefactor_test.cpp)
target_link_libraries(scalefactor_test PRIVATE mp3packercpp_core)
add_test(NAME scalefactor COMMAND scalefactor_test)

add_executable(layout_test layout_test.cpp)
target_link_libraries(layout_test PRIVATE mp3packercpp_core)
add_test(NAME layout COMMAND layout_test)

# fixture maker for scripts/test_matrix.sh, not a test of its own
add_executable(sf_inflate sf_inflate.cpp)
target_link_libraries(sf_inflate PRIVATE mp3packercpp_core)

# float decoder for scripts/test_matrix.sh; standalone, since the core builds minimp3
# with 16-bit output. Scalar: minimp3's float-output SIMD initialisers do not compile
# under MSVC for ARM64, and the matrix only ever compares two decodes of this one build.
add_executable(minimp3_pcm minimp3_pcm.cpp)
target_include_directories(minimp3_pcm PRIVATE ${CMAKE_SOURCE_DIR}/third_party/minimp3)
target_compile_definitions(minimp3_pcm PRIVATE MINIMP3_NO_SIMD)

add_executable(search_test search_test.cpp)
target_link_libraries(search_test PRIVATE mp3packercpp_core)
add_test(NAME search COMMAND search_test)
