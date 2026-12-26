#!/usr/bin/env sh
# Thin bootstrap build and test entry point for Cev (Linux / POSIX).
# Build definition lives in CMakeLists.txt at the repository root.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
BUILD_DIR="${CEV_BUILD_DIR:-$ROOT_DIR/build}"
CONFIG="${CEV_BUILD_TYPE:-Release}"
MIN_CLANG_MAJOR=19
MARKER_FILE=".cev-build-dir"

usage() {
    cat <<'EOF'
Usage: ./build.sh [build|test|clean] [--debug|--release] [-- <extra cmake build args>]

Commands:
  build   Configure and build cevc into build/ (default)
  test    Build cevc and run syntax, sema, runtime, and e2e test suites
  clean   Remove the build/ directory (requires valid .cev-build-dir marker)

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

resolve_path() {
    target="$1"
    [ -n "$target" ] || return 1
    while [ "$target" != "/" ]; do
        case "$target" in
            */) target="${target%/}" ;;
            *) break ;;
        esac
    done
    [ -n "$target" ] || target="/"
    if [ -d "$target" ]; then
        (CDPATH= cd -- "$target" 2>/dev/null && pwd -P)
        return $?
    fi
    rem=""
    cur="$target"
    while [ ! -d "$cur" ]; do
        base=$(basename -- "$cur")
        parent=$(dirname -- "$cur")
        if [ "$parent" = "$cur" ]; then
            return 1
        fi
        # Refuse '..' after any non-existent path segment (blocks $ROOT_DIR/nope/.. bypasses).
        if [ "$base" = ".." ]; then
            return 1
        fi
        if [ "$base" != "." ]; then
            if [ -z "$rem" ]; then
                rem="$base"
            else
                rem="$base/$rem"
            fi
        fi
        cur="$parent"
    done
    base_real=$(CDPATH= cd -- "$cur" 2>/dev/null && pwd -P) || return 1
    if [ -z "$rem" ]; then
        printf '%s\n' "$base_real"
    elif [ "$base_real" = "/" ]; then
        printf '/%s\n' "$rem"
    else
        printf '%s/%s\n' "$base_real" "$rem"
    fi
}

check_safe_build_dir() {
    raw_dir="$1"
    real_dir="$2"
    [ -n "$raw_dir" ] || die "build directory must not be empty"
    [ -n "$real_dir" ] || die "could not resolve build directory: $raw_dir"
    if [ -L "$raw_dir" ]; then
        die "refusing to use symlink as build directory: $raw_dir"
    fi
    if [ "$real_dir" = "/" ]; then
        die "refusing to use filesystem root '/' as build directory"
    fi
    if [ -n "${HOME:-}" ]; then
        real_home=$(resolve_path "$HOME" 2>/dev/null || printf '%s\n' "$HOME")
        if [ "$real_dir" = "$real_home" ]; then
            die "refusing to use HOME directory '$real_home' as build directory"
        fi
    fi
    if [ "$real_dir" = "$ROOT_DIR" ]; then
        die "refusing to use repository root '$ROOT_DIR' as build directory"
    fi
    case "$ROOT_DIR/" in
        "$real_dir/"*)
            die "refusing to use ancestor of repository root ('$real_dir') as build directory"
            ;;
    esac
}

has_valid_marker() {
    dir="$1"
    mfile="$dir/$MARKER_FILE"
    [ -f "$mfile" ] || return 1
    [ ! -L "$mfile" ] || return 1
    line1=$(sed -n '1p' "$mfile" 2>/dev/null || true)
    line2=$(sed -n '2p' "$mfile" 2>/dev/null || true)
    [ "$line1" = "cev-build-dir-v1" ] && [ "$line2" = "source_root=$ROOT_DIR" ]
}

is_legacy_cev_default_build() {
    dir="$1"
    [ "$dir" = "$ROOT_DIR/build" ] || return 1
    cache="$dir/CMakeCache.txt"
    [ -f "$cache" ] || return 1
    [ ! -L "$cache" ] || return 1
    expected_root="CMAKE_HOME_DIRECTORY:INTERNAL=$ROOT_DIR"
    expected_legacy="CMAKE_HOME_DIRECTORY:INTERNAL=$ROOT_DIR/compiler"
    grep -Fx -- "$expected_root" "$cache" >/dev/null 2>&1 ||
        grep -Fx -- "$expected_legacy" "$cache" >/dev/null 2>&1
}

dir_is_empty() {
    dir="$1"
    [ -z "$(ls -A -- "$dir" 2>/dev/null)" ]
}

write_marker() {
    dir="$1"
    mfile="$dir/$MARKER_FILE"
    if [ -L "$mfile" ] || [ -d "$mfile" ]; then
        die "refusing to overwrite symlink or directory marker: $mfile"
    fi
    tmpfile="$dir/$MARKER_FILE.tmp.$$"
    if [ -L "$tmpfile" ] || [ -e "$tmpfile" ]; then
        die "refusing to overwrite existing temporary marker: $tmpfile"
    fi
    (
        set -C
        printf 'cev-build-dir-v1\nsource_root=%s\n' "$ROOT_DIR" > "$tmpfile"
    ) || die "failed to write temporary marker: $tmpfile"
    mv -f -- "$tmpfile" "$mfile" || {
        rm -f -- "$tmpfile"
        die "failed to install marker: $mfile"
    }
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

REAL_BUILD_DIR=$(resolve_path "$BUILD_DIR") || die "invalid or unresolvable build directory (refusing '..' after non-existent path): $BUILD_DIR"
check_safe_build_dir "$BUILD_DIR" "$REAL_BUILD_DIR"

if [ "$CMD" = "clean" ]; then
    if [ ! -e "$REAL_BUILD_DIR" ]; then
        printf 'Nothing to clean (%s does not exist)\n' "$REAL_BUILD_DIR"
        exit 0
    fi
    [ -d "$REAL_BUILD_DIR" ] || die "refusing to clean non-directory path: $REAL_BUILD_DIR"
    if ! has_valid_marker "$REAL_BUILD_DIR" && ! is_legacy_cev_default_build "$REAL_BUILD_DIR"; then
        die "refusing to remove '$REAL_BUILD_DIR': missing valid $MARKER_FILE for '$ROOT_DIR'"
    fi
    rm -rf -- "$REAL_BUILD_DIR"
    printf 'Removed %s\n' "$REAL_BUILD_DIR"
    exit 0
fi

check_cmake
check_clang

if [ -e "$REAL_BUILD_DIR" ]; then
    [ -d "$REAL_BUILD_DIR" ] || die "build path exists and is not a directory: $REAL_BUILD_DIR"
    if ! dir_is_empty "$REAL_BUILD_DIR" && ! has_valid_marker "$REAL_BUILD_DIR" && ! is_legacy_cev_default_build "$REAL_BUILD_DIR"; then
        die "refusing to build into non-empty directory '$REAL_BUILD_DIR' without valid $MARKER_FILE for '$ROOT_DIR'"
    fi
else
    mkdir -p -- "$REAL_BUILD_DIR"
fi
write_marker "$REAL_BUILD_DIR"

cmake -S "$ROOT_DIR" -B "$REAL_BUILD_DIR" -DCMAKE_BUILD_TYPE="$CONFIG"
cmake --build "$REAL_BUILD_DIR" "$@"

CEVC_BIN="$REAL_BUILD_DIR/cevc"
if [ ! -x "$CEVC_BIN" ]; then
    die "expected compiler binary at $CEVC_BIN after build"
fi

if [ "$CMD" = "build" ]; then
    printf 'Built %s (%s)\n' "$CEVC_BIN" "$CONFIG"
    exit 0
fi

PY=$(find_python)
cd "$ROOT_DIR"
"$PY" tests/check_rt_abi.py
"$PY" tests/run_syntax_tests.py "$CEVC_BIN"
"$PY" tests/run_sema_tests.py "$CEVC_BIN"
"$PY" tests/run_ir_lint.py "$CEVC_BIN"
"$PY" tests/run_runtime_tests.py
"$PY" tests/run_e2e_tests.py "$CEVC_BIN"
