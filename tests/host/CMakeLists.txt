# ambaudio under AAR's SDL host runner (a native PC build), for tests.
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
project(ambaudio_host C)

set(AAR_SDK "" CACHE PATH "Checkout of BlitterStudio/aar")
if(NOT AAR_SDK)
  message(FATAL_ERROR "Set AAR_SDK")
endif()
add_subdirectory(${AAR_SDK}/host-runner aar-host EXCLUDE_FROM_ALL)
# The runner's own sources warn under newer GCC at -O2/-O3: not ours to fix.
target_compile_options(aar-host PRIVATE -Wno-error)

set(TOP ${CMAKE_CURRENT_SOURCE_DIR}/../..)
# libfaad3 from FAAC (the submodule), its decoder files only, as the
# Makefile builds them.
set(FAAC ${TOP}/third_party/faac)
set(FAAD_SRCS)
foreach(f decoder bits asc huffman syntax dequant stereo tns imdct coupling sbr ps sbr_dec_tables)
  list(APPEND FAAD_SRCS ${FAAC}/libfaad/${f}.c)
endforeach()
foreach(f fft sfb_tables sbr_tables)
  list(APPEND FAAD_SRCS ${FAAC}/common/${f}.c)
endforeach()
set(FAAD_DEFS COMMON_PREFIX=faad_ FAAD_DISABLE_USAC FAAD_DISABLE_UNIDRC FAAD_DISABLE_DAB)

add_library(faad_amb STATIC ${FAAD_SRCS} ${TOP}/src/faad3_neaac.c)
set_source_files_properties(${FAAD_SRCS} PROPERTIES COMPILE_OPTIONS "-w;-std=gnu11")
target_include_directories(faad_amb PUBLIC ${TOP}/src ${FAAC}/include
                           PRIVATE ${FAAC}/common ${FAAC}/libfaad)
target_compile_definitions(faad_amb PUBLIC ${FAAD_DEFS})
target_link_libraries(faad_amb PUBLIC m)

set(CORE ${TOP}/src/svc.c ${TOP}/src/half.c ${TOP}/src/aac.c ${TOP}/src/mp4.c ${TOP}/src/io.c)

aar_host_executable(ambaudio SOURCES ${TOP}/src/main.c ${CORE})
target_include_directories(ambaudio PRIVATE ${TOP}/include ${TOP}/src)
target_link_libraries(ambaudio PRIVATE faad_amb)

aar_host_executable(svc_test SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/svc_test.c ${CORE})
target_include_directories(svc_test PRIVATE ${TOP}/include ${TOP}/src ${AAR_SDK}/host-runner/include)
target_link_libraries(svc_test PRIVATE faad_amb)

# The rate halving on its own (plain C, no runner): tones, folding, lengths.
add_executable(half_test ${CMAKE_CURRENT_SOURCE_DIR}/half_test.c ${TOP}/src/half.c)
target_include_directories(half_test PRIVATE ${TOP}/src)
target_link_libraries(half_test PRIVATE m)
