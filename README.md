[English](README.md) | [简体中文](README.zh-CN.md)

# Cev

> **Experimental**: Cev is under active development. Language syntax, standard library APIs, runtime internals, and CLI flags have no stability guarantees.

Cev is a statically typed systems programming language with an explicit `sync`/`async` split, a completion-based multi-worker runtime (`preserve_nonecc` + `musttail`), and a text LLVM IR backend (`cevc`).

*(Note: Cev is an independent project and is unrelated to the synchronous reactive language **Céu**.)*

## Architecture & Build Model

Building and running a Cev program currently happens in two stages:

1. **Compiler (`cevc`)**: Pure ISO C11, defined in [`CMakeLists.txt`](CMakeLists.txt) (no third-party libraries). CMake builds only `cevc`.
2. **User programs**: At compile time, `cevc` lowers `.cev` sources to LLVM IR (`.ll`) and invokes `clang` to compile and link them together with `runtime/` (`cev_rt.c`, `cev_os.c`, `cev_alloc.c`) and `std/`.

Because of stage 2, **Clang/LLVM is a runtime dependency of `cevc`, not only a build dependency**. (A self-contained toolchain with an embedded LLVM backend is a possible future direction, so the root build scripts keep the bootstrap interface thin.)

## Prerequisites

- **CMake >= 3.16** (with a C11 compiler and generator such as Ninja, Make, or MSVC)
- **Clang/LLVM >= 19** in `PATH` (hard minimum: `preserve_nonecc` first shipped in LLVM 19.1, alongside opaque `ptr` and `musttail` lowering)
  - On **macOS**, Apple Clang does not ship upstream `preserve_nonecc`; install Xcode Command Line Tools (`xcode-select --install`) and Homebrew LLVM (`brew install llvm`), then put `$(brew --prefix llvm)/bin` ahead of `/usr/bin` in `PATH`.
- **Python 3** in `PATH` (only required to run the test suites)

Verified toolchains:
- **Windows (x86_64)**: Clang 22.1.8 (`x86_64-pc-windows-msvc`), MSVC, CMake 4.2.1, Python 3.12
- **Linux (glibc, x86_64)**: Debian/Ubuntu, GCC + Clang 19–22, `io_uring`, Python 3
- **Linux (musl, x86_64)**: Alpine Linux, Clang 23 + `lld` + `compiler-rt`, `io_uring`, Python 3
- **macOS (arm64)**: Xcode Command Line Tools + Homebrew LLVM >= 19, Python 3

## Build

The root scripts `build.bat` (Windows) and `build.sh` (Linux / macOS) are the standard entry points. They default to `Release` (`--debug` switches to `Debug`) and output to `build/`.

### Windows

```bat
build.bat
```

### Linux

```sh
./build.sh
```

### macOS

```sh
export PATH="$(brew --prefix llvm)/bin:$PATH"
./build.sh
```

You can also invoke the single root [`CMakeLists.txt`](CMakeLists.txt) directly via `cmake -S . -B build && cmake --build build`.

**LLVM Toolchain Defaults (Linux)**:
- **Building `cevc` (CMake options)**:
  - `CEV_USE_LLD` (default `ON`): when building with Clang on Linux and `ld.lld` is available, links with `-fuse-ld=lld` (and uses `llvm-ar`/`llvm-ranlib` on pure-LLVM musl hosts). Pass `-DCEV_USE_LLD=OFF` to disable.
  - `CEV_STATIC_MUSL` (default `ON`): when building with Clang on a Linux musl host (e.g. Alpine with `clang lld llvm compiler-rt cmake samurai musl-dev`, no `gcc` required), builds a static, stripped binary (`-static -fuse-ld=lld --rtlib=compiler-rt --unwindlib=none`, plus `-s` for non-Debug configs). Pass `-DCEV_STATIC_MUSL=OFF` for dynamic linking.
- **Linking user programs (`cevc` driver)**:
  - On Linux, `cevc` automatically probes for `ld.lld` and Clang `compiler-rt` builtins; when found, it links with `-fuse-ld=lld` and `--rtlib=compiler-rt --unwindlib=none` (skipped when `--cc` is `zig cc`, and falls back to the compiler's default linker/runtime when absent).
  - Pass `--no-lld` and/or `--no-compiler-rt` to opt out.

## Quickstart

Compile and run [`examples/hello.cev`](examples/hello.cev):

### Windows

```bat
build\cevc.exe examples\hello.cev -o build\hello.exe
build\hello.exe
```

*(If using a multi-config MSVC generator, the compiler binary is at `build\Release\cevc.exe`.)*

### Linux / macOS

```sh
./build/cevc examples/hello.cev -o build/hello
./build/hello
```

Expected output:

```text
Hello, Cev!
```

For a taste of Cev's explicit `sync`/`async` split, structured concurrency (`spawn` / `await.all`), explicit allocators, reentrant `std/pipe` streaming, and full-duplex two-actor pipelines, see [`examples/primes.cev`](examples/primes.cev), [`examples/arena.cev`](examples/arena.cev), [`examples/pipe_wc.cev`](examples/pipe_wc.cev), and [`examples/duplex_actor.cev`](examples/duplex_actor.cev):

```sh
./build/cevc examples/primes.cev -o build/primes && ./build/primes
./build/cevc examples/arena.cev -o build/arena && ./build/arena
./build/cevc examples/pipe_wc.cev -o build/pipe_wc && ./build/pipe_wc
./build/cevc examples/duplex_actor.cev -o build/duplex_actor && ./build/duplex_actor
```

## Running Tests

Run all test suites (RT ABI, syntax, sema, IR lint+verify, runtime, e2e) via the root scripts:

### Windows

```bat
build.bat test
```

### Linux / macOS

```sh
./build.sh test
```

Individual runners can also be invoked directly once `cevc` is built:

```sh
python3 tests/check_rt_abi.py
python3 tests/run_syntax_tests.py <path-to-cevc>
python3 tests/run_sema_tests.py <path-to-cevc>
python3 tests/run_ir_lint.py <path-to-cevc>
python3 tests/run_runtime_tests.py
python3 tests/run_e2e_tests.py <path-to-cevc>
```

Note: On Linux containers with `seccomp` blocking `io_uring_setup`, the `io_uring` e2e cases detect `EPERM` via a direct syscall probe and report `[SKIP]` automatically.

## Current Status

- **Completed**: Async I/O and `std/fs` (`open`, `read_at`/`write_at`, `file_size`, `truncate`, `stat`/`lstat`/`exists`, `read_file`/`write_file`, `mkdir`/`mkdir_all`, `remove_*`, `rename`, DIO-first `copy_file`, `read_dir`, and `file_node` pipe adapter) work end-to-end across Linux (`io_uring` + offload fallback), Windows (`IOCP` + offload fallback), and macOS (POSIX offload); `std/mem` explicit allocator foundation (including `TrapAllocator` and `comptime_alloc`); zero-overhead `?T` niche optionals; first-class anonymous tuples (`()` == `void`, `.len`, and compile-time `tup[ct_idx]` subscripting); modern range/slice/`str`/comptime-unrolled `for` loops (`for (x in ...)` / `0..n` / `0..=n`, indexed & by-pointer `x.&`, plus heterogeneous tuple & reflection-slice unrolling); frontend-expanded adaptive & polymorphic `inline fn` and monomorphized `reentrant fn` (untyped params, `comptime` type/scalar/array/TypeNode/callable-fn params, heterogeneous `args...` tuple packs, inferred return types, zero standalone inline IR symbols, fusing async suspension points into callers); read-only static reflection (`std/reflect.TypeNode`, `@type_node(T)`/`expr.@type_node`) plus dynamic value tree (`std/reflect.Node`), compile-time `expr.@type` and `expr.@field(name)` with `if`/`switch` dead-branch pruning (zero-DOM reflection), layout-exact CFG-MIR `@comptime(expr)` evaluation (dual execution into `.rodata`), and compile-time metaprogramming (`comptime fn` with `TypeNode` reflection traversal, `str` indexing/slicing, nested `[N] T` comptime arrays & dependent-length signatures, `@emit struct`/`@emit enum`, compile-time `[N] T` array lengths, `.rodata` LUT materialization, and `@compile_error`); C variadic FFI (`extern sync fn` with `...`); parameterized `std/vec` (`Vec(T)`, freestanding & `@comptime` compatible); package-local static error `handler` (`handler (e: E_in) E_out` / `trap`); package-level `global` state and topological `init()`/`fini()`; user-level reentrant frames (`reentrant fn` / `receive` / `reply` / `@mbox_empty()`); freestanding lexical, formatting & JSON foundation (`std/str`, `std/buf`, `std/fmt` with compile-time-checked `format`/`append_format`, `std/json` zero-DOM static + `reflect.Node` dynamic serializer/parser, `std/path`); `std/io` zero-state I/O vocabulary & error taxonomy; `std/pipe` unified two-phase Push/Pull byte-chunk pipelines (`pipe.Node`); `std/stdio` reentrant `stdin`/`stdout`/`stderr` streams (with Windows TTY UTF-8, `*_is_tty()`, and `*_node()` pipe adapters); `std/os` process args, serialized `reentrant` env service, `cwd`/`set_cwd`, `pid`, and `exit`/`abort`; `std/log` persistent async logging service; C11 freestanding runtime core (`runtime/cev_rt.c`).
- **Known limitations**: Escape checking is scoped to Route A obvious local/parameter escapes (not a full borrow checker); `reentrant` handles are copyable 8-byte pointers whose two-phase shutdown relies on programmer contract (guarded by runtime `CLOSED` and shutdown-leak traps) until `move` ownership lands; on POSIX hosts the runtime still links against the host `libc` (`pthread`/syscalls), while Windows pure Cev executables default to `-nostdlib` (`kernel32.dll` only); `std/` covers `mem`, `reflect`, `vec`, `str`, `buf`, `fmt`, `json`, `path`, `io`, `pipe`, `stdio`, `os`, `fs`, `log`, `time`, and `cpu` so far.

## Documentation

*Note: Design and tracking documents below are currently written in Chinese.*

- [`DESIGN.md`](DESIGN.md) — Architecture & language design overview and section index (chapters in [`docs/design/`](docs/design/))
- [`TODO.md`](TODO.md) — Active roadmap and backlog
- [`DONE.md`](DONE.md) — Historical archive of completed milestones
- [`CONTRIBUTING.md`](CONTRIBUTING.md) — Bug reports, PR expectations, and contribution guidelines
- [`AGENTS.md`](AGENTS.md) — Engineering invariants and verification guide for coding agents

## Development & Acknowledgments

- **Development process**: Cev is developed as a personal project using an AI-assisted workflow for design review, implementation, and auditing. All language design ideas are original or explicitly attributed, and no third-party source code is copied into the repository.
- **Design inspirations**:
  - **[Zig](https://ziglang.org/)**: explicit allocator interfaces (`std/mem`), error-union / `defer` / `errdefer` ergonomics, and single-toolchain distribution philosophy.
  - **[mimalloc](https://github.com/microsoft/mimalloc)**: conceptual inspiration for segment/page-based allocator architecture in `std/mem` (implemented from scratch in Cev).

## License

Cev (compiler, standard library, and runtime) is licensed under the [MIT License](LICENSE). Linking the Cev runtime into your compiled programs imposes no copyleft or viral licensing obligations on your code.
