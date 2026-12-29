# AGENTS.md

Repository guide for AI coding agents and contributors working on **Cev**.

Cev is a statically typed systems programming language with an explicit `sync`/`async` split, a completion-based multi-worker runtime (`preserve_nonecc` + `musttail`), and a text LLVM IR compiler (`cevc`). Clang/LLVM >= 19 is a **runtime dependency** of `cevc`, not only a build dependency.

## Repository Map

- `compiler/include/`, `compiler/core/` — `cev_core` static library (lexer, parser, AST, sema, frontend `comptime fn` evaluator in `sema_comptime.c`, escape/callgraph analysis, MIR `@comptime` / `TypeNode` evaluator in `comptime.c`, CFG-MIR lowering, `frame_plan`, LLVM IR codegen). Zero file I/O, zero global mutable state, pure ISO C11, zero third-party dependencies.
- `compiler/cli/` — `cevc` CLI driver, package discovery (`pkg_loader`), compiler/linker invocation, content-addressed object cache.
- `runtime/` — Freestanding C11 runtime core (`cev_rt.c`, `cev_rt.h`), allocator (`cev_alloc.c`), Windows `-nostdlib` primitives (`cev_win_nostdlib.c`), and `runtime/os/` platform adapters (Win32 IOCP, Linux raw-syscall `io_uring`, POSIX offload, signals, timers).
- `std/` — Standard library packages (`mem`, `reflect`, `vec`, `str`, `buf`, `fmt`, `json`, `path`, `io`, `pipe`, `stdio`, `os`, `fs`, `log`, `time`, `cpu`), each with a `cev.pkg` manifest and platform-suffixed implementation files where needed.
- `tests/` — Automated verification suites: `check_rt_abi.py`, `run_syntax_tests.py`, `run_sema_tests.py`, `run_ir_lint.py`, `run_runtime_tests.py`, `run_e2e_tests.py`.
- `tools/` — Unified local/CI differential runner (`ci.py`, schema template `ci.example.json`).
- `docs/` — Modular language design chapters (`docs/design/`) and open-question research memos (`docs/decisions/`).
- `examples/` — Minimal runnable `.cev` examples (`hello.cev`, `primes.cev`, `arena.cev`, `offload_affinity.cev`, `pipe_wc.cev`, `pipe_json_sum.cev`, `duplex_actor.cev`). Every example must be wired into `tests/e2e/manifest.json` so it stays build- and run-verified in CI.

## Authoritative Documentation & Lifecycle

- [`DESIGN.md`](DESIGN.md) — Design overview, core invariants, and `§0–§19` chapter index pointing into [`docs/design/`](docs/design/):
  - [`docs/design/execution-and-concurrency.md`](docs/design/execution-and-concurrency.md) (`§2–§5`, `§8–§9`, `§14`)
  - [`docs/design/language-and-types.md`](docs/design/language-and-types.md) (`§7`, `§10`, `§12–§13`)
  - [`docs/design/runtime-abi-and-io.md`](docs/design/runtime-abi-and-io.md) (`§11`)
  - [`docs/design/packages-and-modules.md`](docs/design/packages-and-modules.md) (`§6`)
  - [`docs/design/debugging.md`](docs/design/debugging.md) (planned observability & debugging architecture)
  - [`docs/design/open-questions.md`](docs/design/open-questions.md) (`§18`) and [`docs/design/changelog.md`](docs/design/changelog.md) (`§19`)
- [`TODO.md`](TODO.md) — Active backlog and intentionally deferred engineering boundaries.
- [`DONE.md`](DONE.md) — Historical archive of verified completed milestones.

**Documentation rules:**
- Do **not** load `DONE.md` during normal development turns; consult it only for historical audits or when archiving completed items.
- When archiving verified completed entries from `TODO.md` into `DONE.md`, copy them verbatim with completion dates rather than rewriting or summarizing.
- Do not delete established design decisions from `DESIGN.md` / `docs/design/`; when a decision is superseded, annotate it in place with the rationale and link to the replacement.
- Keep documentation strictly truthful: clearly separate shipped implementation from planned or experimental design, and avoid marketing language.
- Keep root `README.md` and `README.zh-CN.md` synchronized with top-of-file language switcher links.

## Engineering & Architectural Invariants

1. **Pure ISO C11, zero warnings, zero dependencies (`cevc`)**: Compiler code must build cleanly under Clang (`-Wall -Wextra -Wpedantic -Werror`) and MSVC (`/W4 /WX`) without adding third-party libraries.
2. **Explicit `sync` / `async` and zero hidden mechanisms**:
   - `sync fn` cannot call asynchronous `fn` or suspend.
   - No implicit numeric conversions, no array-to-pointer decay, no C11 anonymous member promotion inside Cev types, no hidden task cancellation, and no runtime closures.
   - All generated LLVM IR functions must keep static `alloca` instructions in the `entry:` block (required for `preserve_nonecc` / `musttail` soundness across LLVM 19+).
3. **Three-way Runtime ABI Guard**: Any change to `CevFrameHdr`, `CevSqe`, `CevCqe`, `CevRing`, `CevWorker`, `CevUserMboxNode`, or `preserve_nonecc` runtime exports must keep `runtime/cev_rt.h`, `runtime/cev_rt.c`, and `compiler/core/rt_abi.h` synchronized, bump `CEV_RT_ABI_VERSION` on incompatible changes, and pass `python3 tests/check_rt_abi.py`.
4. **Error handling & safety modes**:
   - Follow fail-closed error handling: do not silently swallow errors or fall back ambiguously across distinct failure modes.
   - Respect the four build modes (`-O Debug | ReleaseSafe | ReleaseFast | ReleaseSmall`): compile-time static checks always apply; `Debug`/`ReleaseSafe` enforce lightweight runtime traps (integer overflow, bounds checks, `@memcpy` overlap, `@mode_require(offload)`); `T ! E` `.@unwrap()` and `reentrant` shutdown leak checks trap in all four modes.
5. **Code & repository hygiene**:
   - Write all source code comments in English.
   - Never commit machine-specific paths, credentials, secrets, or local toolchain overrides.
   - Place scratch scripts, temporary outputs, and caches under the gitignored `temp/` directory; never leave temporary files in the repository root or source trees.
   - Maintain cross-platform support (Windows and Linux/POSIX) using platform-native APIs and path helpers.

## Build & Verification Commands

Standard entry points (build into `build/`):

```sh
# Linux / macOS
./build.sh              # Release build
./build.sh --debug      # Debug build
./build.sh test         # Build + run all test suites

# Windows
build.bat
build.bat --debug
build.bat test
```

Individual test runners (once `cevc` is built):

```sh
python3 tests/check_rt_abi.py
python3 tests/run_syntax_tests.py <path-to-cevc>
python3 tests/run_sema_tests.py <path-to-cevc>
python3 tests/run_ir_lint.py <path-to-cevc>
python3 tests/run_runtime_tests.py
python3 tests/run_e2e_tests.py <path-to-cevc>
```

Unified differential CI runner (optional, configured via gitignored `tools/ci-local/ci.json`; see `tools/ci.example.json`):

```sh
python3 tools/ci.py --local-only
```

`tools/ci.py` verifies multi-compiler builds (e.g., Clang + MSVC), Stage 1 byte-for-byte identical LLVM IR and diagnostic output across compilers and optimization modes, and full Stage 2 test suites. GitHub Actions CI also runs Linux ASan+UBSan (`--sanitize=address,undefined`), Alpine musl static builds, Linux LLVM 19–22 (including `--require-io-uring`), Windows Clang+MSVC differential checks, and macOS arm64 Homebrew LLVM.

## Change & Refactoring Discipline

- **Behavior-preserving refactors** (parser, sema, MIR, `frame_plan`, codegen): capture baseline `.ll` and diagnostic snapshots across optimization modes before editing and verify 0-byte diffs afterward.
- **Language / runtime / `std` changes**: add both positive and negative tests (`tests/syntax/{pass,fail}`, `tests/sema/fail`, `tests/e2e/{lang,compiler,pkg}`) and update the relevant `docs/design/` chapter and `TODO.md` / `DONE.md`.
- **Keep diffs scoped**: avoid bundling unrelated cleanups or speculative abstractions with a targeted fix or feature.
- **Syntax sugar discipline**: when developing `std` packages or examples and hitting repeated syntactic friction, do not add ad-hoc language syntax sugar in passing; record the concrete friction in `TODO.md` under the deferred syntax-sugar backlog and propose it only after accumulating at least 2–3 real caller pain points.
