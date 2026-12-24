cmake_minimum_required(VERSION 3.16)
project(cevc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_library(cev_core STATIC
    core/arena.c
    core/buf.c
    core/diag.c
    core/lexer.c
    core/ast.c
    core/parser.c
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
