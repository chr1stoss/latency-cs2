cmake_minimum_required(VERSION 3.20)
project(latency LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "x64 required")
endif()

# ---- Vendored MinHook ----
set(MINHOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/minhook")
if (NOT EXISTS "${MINHOOK_DIR}/src/hook.c")
    message(FATAL_ERROR
        "MinHook sources not found at ${MINHOOK_DIR}.\n"
        "Run from the project root:\n"
        "  git clone https://github.com/TsudaKageyu/minhook.git minhook\n"
        "  git -C minhook checkout v1.3.3"
    )
endif()

add_library(latency SHARED
    src/latency.cpp
    ${MINHOOK_DIR}/src/hook.c
    ${MINHOOK_DIR}/src/trampoline.c
    ${MINHOOK_DIR}/src/buffer.c
    ${MINHOOK_DIR}/src/hde/hde64.c
)

target_compile_definitions(latency PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_include_directories(latency PRIVATE
    ${MINHOOK_DIR}/include
    ${MINHOOK_DIR}/src
    ${MINHOOK_DIR}/src/hde
)

target_link_libraries(latency PRIVATE ws2_32)

set_target_properties(latency PROPERTIES
    OUTPUT_NAME "latency"
    PREFIX ""
)