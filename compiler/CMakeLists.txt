cmake_minimum_required(VERSION 3.16)
project(cevc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_executable(cevc
    src/arena.c
    src/diag.c
    src/lexer.c
    src/ast.c
    src/parser.c
    src/main.c
)

if(WIN32)
    target_compile_definitions(cevc PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(MSVC)
    target_compile_options(cevc PRIVATE /W4)
else()
    target_compile_options(cevc PRIVATE -Wall -Wextra -Wpedantic)
endif()
