cmake_minimum_required(VERSION 3.16)
project(cevc_deprecated LANGUAGES NONE)
message(FATAL_ERROR
    "Cev uses a single CMake entry point at the repository root. Run: cmake -S . -B build")
