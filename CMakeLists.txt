cmake_minimum_required(VERSION 3.16)

option(CEV_USE_LLD "Prefer LLVM lld linker on Linux when building with Clang" ON)
option(CEV_STATIC_MUSL "Build static stripped binary on Linux musl when building with Clang" ON)

# On pure-LLVM musl hosts (no gcc/binutils installed), bootstrap lld + compiler-rt
# before the first project() so CMake's own compiler ABI link probe succeeds with zero external flags.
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

project(cev C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CEV_COMPILER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/compiler")

add_library(cev_core STATIC
    ${CEV_COMPILER_DIR}/core/arena.c
    ${CEV_COMPILER_DIR}/core/buf.c
    ${CEV_COMPILER_DIR}/core/diag.c
    ${CEV_COMPILER_DIR}/core/lexer.c
    ${CEV_COMPILER_DIR}/core/num_lit.c
    ${CEV_COMPILER_DIR}/core/ast.c
    ${CEV_COMPILER_DIR}/core/ast_walk.c
    ${CEV_COMPILER_DIR}/core/parser.c
    ${CEV_COMPILER_DIR}/core/type_layout.c
    ${CEV_COMPILER_DIR}/core/sema_c_abi.c
    ${CEV_COMPILER_DIR}/core/sema_escape.c
    ${CEV_COMPILER_DIR}/core/sema_pattern.c
    ${CEV_COMPILER_DIR}/core/sema_callgraph.c
    ${CEV_COMPILER_DIR}/core/comptime.c
    ${CEV_COMPILER_DIR}/core/sema_comptime.c
    ${CEV_COMPILER_DIR}/core/sema.c
    ${CEV_COMPILER_DIR}/core/mir_lower.c
    ${CEV_COMPILER_DIR}/core/mir_move.c
    ${CEV_COMPILER_DIR}/core/mir_dump.c
    ${CEV_COMPILER_DIR}/core/frame_plan.c
    ${CEV_COMPILER_DIR}/core/ll_emit.c
    ${CEV_COMPILER_DIR}/core/codegen_ll_inst.c
    ${CEV_COMPILER_DIR}/core/codegen_ll_async.c
    ${CEV_COMPILER_DIR}/core/codegen_ll.c
    ${CEV_COMPILER_DIR}/core/unit.c
)

target_include_directories(cev_core
    PUBLIC
        ${CEV_COMPILER_DIR}/include
    PRIVATE
        ${CEV_COMPILER_DIR}/core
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
    ${CEV_COMPILER_DIR}/cli/cache.c
    ${CEV_COMPILER_DIR}/cli/driver.c
    ${CEV_COMPILER_DIR}/cli/paths.c
    ${CEV_COMPILER_DIR}/cli/proc.c
    ${CEV_COMPILER_DIR}/cli/target.c
    ${CEV_COMPILER_DIR}/cli/pkg_loader.c
    ${CEV_COMPILER_DIR}/cli/main.c
)

target_link_libraries(cevc PRIVATE cev_core)
target_include_directories(cevc PRIVATE ${CEV_COMPILER_DIR}/cli)

if(WIN32)
    target_compile_definitions(cevc PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(MSVC)
    target_compile_options(cev_core PRIVATE /W4)
    target_compile_options(cevc PRIVATE /W4)
    # Match Linux/macOS default 8 MiB thread stack so deeply nested ASTs do not overflow Windows' 1 MiB default in Debug builds.
    target_link_options(cevc PRIVATE /STACK:8388608)
else()
    target_compile_options(cev_core PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(cevc PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    find_program(_cev_linux_lld ld.lld)
    if(CEV_STATIC_MUSL AND _cev_musl_ld)
        if(NOT CEV_USE_LLD)
            message(WARNING "CEV_STATIC_MUSL=ON requires CEV_USE_LLD=ON on Linux musl; skipping static musl link flags.")
        elseif(NOT _cev_linux_lld)
            message(WARNING "CEV_STATIC_MUSL=ON requested on Linux musl, but ld.lld was not found; falling back to default linker.")
        else()
            target_link_options(cevc PRIVATE
                -static
                -fuse-ld=lld
                --rtlib=compiler-rt
                --unwindlib=none
                $<$<NOT:$<CONFIG:Debug>>:-s>
            )
        endif()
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
    target_link_options(cevc PRIVATE -Wl,/stack:8388608)
    target_link_options(cevc PRIVATE $<$<NOT:$<CONFIG:Debug>>:-Wl,/OPT:REF,/OPT:ICF>)
endif()
