cmake_minimum_required(VERSION 3.16)

option(CEV_USE_LLD "Prefer LLVM lld linker on Linux when building with Clang" ON)
option(CEV_STATIC_MUSL "Build static stripped binary on Linux musl when building with Clang" ON)

# On pure-LLVM musl hosts (no gcc/binutils installed), bootstrap lld + compiler-rt
# before project() so CMake's own compiler ABI link probe succeeds with zero external flags.
file(GLOB _cev_musl_ld "/lib/ld-musl-*.so*")
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND _cev_musl_ld)
    find_program(_cev_lld ld.lld)
    find_program(_cev_clang clang)
    if(_cev_lld AND _cev_clang AND NOT DEFINED ENV{CC} AND NOT CMAKE_C_COMPILER)
        set(CMAKE_C_COMPILER "${_cev_clang}" CACHE FILEPATH "C compiler")
    endif()
    if(_cev_lld AND CEV_USE_LLD AND (CMAKE_C_COMPILER MATCHES "clang" OR "$ENV{CC}" MATCHES "clang"))
        string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -fuse-ld=lld --rtlib=compiler-rt --unwindlib=none")
        find_program(_cev_llvm_ar llvm-ar)
        if(_cev_llvm_ar AND NOT CMAKE_AR)
            set(CMAKE_AR "${_cev_llvm_ar}" CACHE FILEPATH "Archiver")
        endif()
        find_program(_cev_llvm_ranlib llvm-ranlib)
        if(_cev_llvm_ranlib AND NOT CMAKE_RANLIB)
            set(CMAKE_RANLIB "${_cev_llvm_ranlib}" CACHE FILEPATH "Ranlib")
        endif()
    endif()
endif()

if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows" AND (CMAKE_C_COMPILER MATCHES "clang" OR "$ENV{CC}" MATCHES "clang"))
    find_program(_cev_win_ar llvm-ar)
    if(_cev_win_ar AND NOT CMAKE_AR)
        set(CMAKE_AR "${_cev_win_ar}" CACHE FILEPATH "Archiver")
    endif()
    find_program(_cev_win_ranlib llvm-ranlib)
    if(_cev_win_ranlib AND NOT CMAKE_RANLIB)
        set(CMAKE_RANLIB "${_cev_win_ranlib}" CACHE FILEPATH "Ranlib")
    endif()
endif()

project(cevc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_library(cev_core STATIC
    core/arena.c
    core/buf.c
    core/diag.c
    core/lexer.c
    core/num_lit.c
    core/ast.c
    core/parser.c
    core/type_layout.c
    core/sema.c
    core/mir_lower.c
    core/mir_dump.c
    core/frame_plan.c
    core/codegen_ll.c
    core/unit.c
)

target_include_directories(cev_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/core
)

set(CEV_VERSION_STR "" CACHE STRING "Override compiler version string (default: 0.1.0-dev)")
set(CEV_GIT_SHA "" CACHE STRING "Optional short git SHA embedded in cevc --version")
if(NOT CEV_VERSION_STR STREQUAL "")
    target_compile_definitions(cev_core PUBLIC "CEV_VERSION_STR=\"${CEV_VERSION_STR}\"")
endif()
if(NOT CEV_GIT_SHA STREQUAL "")
    target_compile_definitions(cev_core PUBLIC "CEV_GIT_SHA=\"${CEV_GIT_SHA}\"")
endif()

add_executable(cevc
    cli/driver.c
    cli/proc.c
    cli/target.c
    cli/pkg_loader.c
    cli/main.c
)

target_link_libraries(cevc PRIVATE cev_core)
target_include_directories(cevc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cli)

if(WIN32)
    target_compile_definitions(cevc PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(MSVC)
    target_compile_options(cev_core PRIVATE /W4)
    target_compile_options(cevc PRIVATE /W4)
else()
    target_compile_options(cev_core PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(cevc PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    find_program(_cev_linux_lld ld.lld)
    if(CEV_STATIC_MUSL AND _cev_musl_ld AND CEV_USE_LLD AND _cev_linux_lld)
        target_link_options(cevc PRIVATE
            -static
            -fuse-ld=lld
            --rtlib=compiler-rt
            --unwindlib=none
            $<$<NOT:$<CONFIG:Debug>>:-s>
        )
    elseif(CEV_USE_LLD AND _cev_linux_lld)
        target_link_options(cevc PRIVATE -fuse-ld=lld)
    endif()
endif()

if(WIN32 AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    set_property(TARGET cev_core PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    set_property(TARGET cevc PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    find_program(_cev_win_lld lld-link)
    if(CEV_USE_LLD AND _cev_win_lld)
        target_link_options(cevc PRIVATE -fuse-ld=lld)
    endif()
    target_link_options(cevc PRIVATE $<$<NOT:$<CONFIG:Debug>>:-Wl,/OPT:REF,/OPT:ICF>)
endif()
