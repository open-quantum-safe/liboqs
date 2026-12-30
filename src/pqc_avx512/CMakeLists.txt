# SPDX-License-Identifier: MIT

foreach(backend oqs ml_kem_768_x86_64 ml_kem_1024_x86_64 ml_dsa_65_x86_64)
    if(NOT TARGET ${backend})
        message(FATAL_ERROR "OQS_PQC_AVX512 requires target ${backend}")
    endif()
endforeach()

set(pqc_flags -mavx512f -mavx512bw -mavx512vl -mavx512vbmi -mavx512vbmi2 -mavx512bitalg -mno-vzeroupper)
include(CheckCCompilerFlag)
string(JOIN " " pqc_flags_string ${pqc_flags})
check_c_compiler_flag("${pqc_flags_string}" OQS_PQC_HAS_AVX512_FLAGS)
if(NOT OQS_PQC_HAS_AVX512_FLAGS)
    message(FATAL_ERROR "OQS_PQC_AVX512 requires compiler support for ${pqc_flags_string}")
endif()

find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
add_custom_command(
    OUTPUT keccak8.S
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/keccak8.py"
    DEPENDS keccak8.py VERBATIM)
add_custom_command(
    OUTPUT kem.inc dsa.inc kem_w.h dsa_w.h
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/schedule.py"
    DEPENDS schedule.py VERBATIM)
add_library(pqc_avx512 OBJECT dispatch.c ntt.c packing.c sample.c keccak8.S
            kem.inc dsa.inc kem_w.h dsa_w.h)
set_source_files_properties(ntt.c packing.c sample.c PROPERTIES COMPILE_OPTIONS "${pqc_flags}")
target_include_directories(pqc_avx512 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_sources(oqs PRIVATE $<TARGET_OBJECTS:pqc_avx512>)
if(BUILD_SHARED_LIBS)
    set(pqc_exports "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
    target_link_options(oqs PRIVATE "LINKER:--version-script=${pqc_exports}")
    set_property(TARGET oqs APPEND PROPERTY LINK_DEPENDS "${pqc_exports}")
endif()

foreach(backend ml_kem_768_x86_64 ml_kem_1024_x86_64 ml_dsa_65_x86_64)
    target_include_directories(${backend} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(${backend} PRIVATE OQS_PQC_AVX512)
endforeach()
