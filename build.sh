#!/usr/bin/env sh
# Thin bootstrap build and test entry point for Cev (Linux / POSIX).
# Build definition lives in compiler/CMakeLists.txt.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BUILD_DIR="${CEV_BUILD_DIR:-$ROOT_DIR/build}"
CONFIG="${CEV_BUILD_TYPE:-Release}"
MIN_CLANG_MAJOR=19

usage() {
    cat <<'EOF'
Usage: ./build.sh [build|test|clean] [--debug|--release] [-- <extra cmake build args>]

Commands:
  build   Configure and build cevc into build/ (default)
  test    Build cevc and run syntax, sema, runtime, and e2e test suites
  clean   Remove the build/ directory

Options:
  --debug    Build cevc with CMAKE_BUILD_TYPE=Debug
  --release  Build cevc with CMAKE_BUILD_TYPE=Release (default)
  -h, --help Show this help message

Environment overrides:
  CEV_BUILD_DIR   Override build directory (default: ./build)
  CEV_BUILD_TYPE  Override CMake build type (default: Release)
EOF
}

die() {
    printf 'error: %s\n' "$*" >&2
    exit 1
}

check_cmake() {
    command -v cmake >/dev/null 2>&1 || die "cmake (>= 3.16) not found in PATH. Install CMake to build cevc."
}

check_clang() {
    if ! command -v clang >/dev/null 2>&1; then
        die "clang (>= ${MIN_CLANG_MAJOR}) not found in PATH. Note: Clang/LLVM >= ${MIN_CLANG_MAJOR} is a runtime dependency of cevc (not just a build dependency), required to compile emitted LLVM IR (preserve_nonecc / musttail) and runtime sources."
    fi
    clang_ver=$(clang --version 2>/dev/null | head -n 1 || true)
    clang_major=$(printf '%s\n' "$clang_ver" | sed -n 's/.*version \([0-9][0-9]*\)\..*/\1/p')
    if [ -z "$clang_major" ]; then
        printf 'warning: could not parse clang version from: %s\n' "$clang_ver" >&2
        return 0
    fi
    if [ "$clang_major" -lt "$MIN_CLANG_MAJOR" ]; then
        die "clang ${clang_major} found (${clang_ver}), but Clang/LLVM >= ${MIN_CLANG_MAJOR} is required. Clang is a runtime dependency of cevc (not just a build dependency) for preserve_nonecc / musttail lowering."
    fi
}

find_python() {
    if command -v python3 >/dev/null 2>&1; then
        printf 'python3\n'
    elif command -v python >/dev/null 2>&1; then
        printf 'python\n'
    else
        die "python3 not found in PATH. Python 3 is required to run the test suites."
    fi
}

CMD="build"
if [ $# -gt 0 ]; then
    case "$1" in
        build|test|clean)
            CMD="$1"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
    esac
fi

EXTRA_ARGS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --debug)
            CONFIG="Debug"
            shift
            ;;
        --release)
            CONFIG="Release"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            break
            ;;
        *)
            break
            ;;
    esac
done

if [ "$CMD" = "clean" ]; then
    rm -rf "$BUILD_DIR"
    printf 'Removed %s\n' "$BUILD_DIR"
    exit 0
fi

check_cmake
check_clang

cmake -S "$ROOT_DIR/compiler" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE="$CONFIG"
cmake --build "$BUILD_DIR" "$@"

CEVC_BIN="$BUILD_DIR/cevc"
if [ ! -x "$CEVC_BIN" ]; then
    die "expected compiler binary at $CEVC_BIN after build"
fi

if [ "$CMD" = "build" ]; then
    printf 'Built %s (%s)\n' "$CEVC_BIN" "$CONFIG"
    exit 0
fi

PY=$(find_python)
cd "$ROOT_DIR"
"$PY" tests/run_syntax_tests.py "$CEVC_BIN"
"$PY" tests/run_sema_tests.py "$CEVC_BIN"
"$PY" tests/run_ir_lint.py "$CEVC_BIN"
"$PY" tests/run_runtime_tests.py
"$PY" tests/run_e2e_tests.py "$CEVC_BIN"
