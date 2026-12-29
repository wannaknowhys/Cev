[English](README.md) | [简体中文](README.zh-CN.md)

# Cev

> **实验性项目**：Cev 正处于早期活跃开发阶段，语言语法、标准库 API、运行时内部实现与 CLI 参数均不提供稳定性承诺。

Cev 是一门静态类型系统编程语言，具有显式的 `sync`/`async` 函数分层、基于完成队列（completion-based）的多 Worker 运行时（`preserve_nonecc` + `musttail`），以及文本 LLVM IR 后端（`cevc`）。

*（注：Cev 是独立项目，与同步响应式语言 **Céu** 无关。）*

## 架构与构建模型

当前编译并运行一个 Cev 程序分为两个阶段：

1. **编译器（`cevc`）**：纯 ISO C11 编写，由根目录 [`CMakeLists.txt`](CMakeLists.txt) 定义（零第三方库依赖）。CMake 仅负责构建 `cevc`。
2. **用户程序**：编译时，`cevc` 将 `.cev` 源码降级为 LLVM IR（`.ll`），并调用 `clang` 将其与 `runtime/`（`cev_rt.c`、`cev_os.c`、`cev_alloc.c`）及 `std/` 一并编译链接为最终可执行文件。

因此，**Clang/LLVM 是 `cevc` 的运行期依赖，而不仅仅是构建依赖**。（未来可能探索内嵌 LLVM 后端的自包含工具链，因此根目录构建脚本保持薄封装。）

## 前置依赖

- **CMake >= 3.16**（配合 C11 编译器及 Ninja、Make 或 MSVC 生成器）
- **Clang/LLVM >= 19**（须在 `PATH` 中；硬下限：`preserve_nonecc` 自 LLVM 19.1 起提供，同时依赖 opaque `ptr` 与 `musttail` 降级）
  - **macOS 注意**：Apple Clang 不含上游 `preserve_nonecc`；需安装 Xcode Command Line Tools（`xcode-select --install`）与 Homebrew LLVM（`brew install llvm`），并将 `$(brew --prefix llvm)/bin` 置于 `PATH` 中 `/usr/bin` 之前。
- **Python 3**（仅运行测试套件时需要）

已验证工具链：
- **Windows (x86_64)**：Clang 22.1.8（`x86_64-pc-windows-msvc`）、MSVC、CMake 4.2.1、Python 3.12
- **Linux (glibc, x86_64)**：Debian/Ubuntu、GCC + Clang 19–22、`io_uring`、Python 3
- **Linux (musl, x86_64)**：Alpine Linux、Clang 23 + `lld` + `compiler-rt`、`io_uring`、Python 3
- **macOS (arm64)**：Xcode Command Line Tools + Homebrew LLVM >= 19、Python 3

## 构建

根目录脚本 `build.bat`（Windows）与 `build.sh`（Linux / macOS）为标准构建入口，默认以 `Release` 模式输出至 `build/`（传入 `--debug` 切换至 `Debug`）。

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

也可以直接调用根目录 [`CMakeLists.txt`](CMakeLists.txt)：`cmake -S . -B build && cmake --build build`。

**LLVM 工具链默认策略（Linux）**：
- **构建 `cevc`（CMake 选项）**：
  - `CEV_USE_LLD`（默认 `ON`）：在 Linux 下使用 Clang 且检测到 `ld.lld` 时，默认启用 `-fuse-ld=lld`（纯 LLVM musl 宿主同时选用 `llvm-ar`/`llvm-ranlib`）。传 `-DCEV_USE_LLD=OFF` 可关闭。
  - `CEV_STATIC_MUSL`（默认 `ON`）：在 Linux musl 宿主（如仅安装 `clang lld llvm compiler-rt cmake samurai musl-dev`、无 `gcc` 的 Alpine）使用 Clang 时，默认构建静态剥离符号的二进制（`-static -fuse-ld=lld --rtlib=compiler-rt --unwindlib=none`，非 Debug 模式附加 `-s`）。传 `-DCEV_STATIC_MUSL=OFF` 可切换为动态链接。
- **链接用户程序（`cevc` 驱动）**：
  - 在 Linux 下，`cevc` 自动探测 `ld.lld` 与 Clang `compiler-rt` builtins；可用时默认传递 `-fuse-ld=lld` 与 `--rtlib=compiler-rt --unwindlib=none`（当 `--cc` 为 `zig cc` 时跳过，缺失时自动回退至编译器默认链接器/运行时）。
  - 可传 `--no-lld` 与/或 `--no-compiler-rt` 显式关闭。

## 快速开始

编译并运行 [`examples/hello.cev`](examples/hello.cev)：

### Windows

```bat
build\cevc.exe examples\hello.cev -o build\hello.exe
build\hello.exe
```

*（若使用多配置 MSVC 生成器，编译器位于 `build\Release\cevc.exe`。）*

### Linux / macOS

```sh
./build/cevc examples/hello.cev -o build/hello
./build/hello
```

预期输出：

```text
Hello, Cev!
```

查看显式 `sync`/`async` 分层、结构化并发（`spawn` / `await.all`）、显式分配器、可重入 `std/pipe` 流式管线与全双工双 Actor 双向流用法，可运行 [`examples/primes.cev`](examples/primes.cev)、[`examples/arena.cev`](examples/arena.cev)、[`examples/pipe_wc.cev`](examples/pipe_wc.cev) 与 [`examples/duplex_actor.cev`](examples/duplex_actor.cev)：

```sh
./build/cevc examples/primes.cev -o build/primes && ./build/primes
./build/cevc examples/arena.cev -o build/arena && ./build/arena
./build/cevc examples/pipe_wc.cev -o build/pipe_wc && ./build/pipe_wc
./build/cevc examples/duplex_actor.cev -o build/duplex_actor && ./build/duplex_actor
```

## 运行测试

通过根目录脚本运行全部测试套件（RT ABI、syntax、sema、IR lint+verify、runtime、e2e）：

### Windows

```bat
build.bat test
```

### Linux / macOS

```sh
./build.sh test
```

构建 `cevc` 后也可单独运行各个测试脚本：

```sh
python3 tests/check_rt_abi.py
python3 tests/run_syntax_tests.py <path-to-cevc>
python3 tests/run_sema_tests.py <path-to-cevc>
python3 tests/run_ir_lint.py <path-to-cevc>
python3 tests/run_runtime_tests.py
python3 tests/run_e2e_tests.py <path-to-cevc>
```

说明：在 `seccomp` 拦截 `io_uring_setup` 的 Linux 容器中，`io_uring` 端到端用例会通过直连 syscall 探测 `EPERM` 并自动报告 `[SKIP]`。

## 当前状态

- **已实现**：异步 I/O 与 `std/fs`（`open`、`read_at`/`write_at`、`file_size`、`truncate`、`stat`/`lstat`/`exists`、`read_file`/`write_file`、`mkdir`/`mkdir_all`、`remove_*`、`rename`、DIO 优先 `copy_file`、`read_dir` 及 `file_node` 管线适配）已在 Linux（`io_uring` + offload 回退）、Windows（`IOCP` + offload 回退）与 macOS（POSIX offload）打通端到端链路；具备 `std/mem` 显式分配器基础（含 `TrapAllocator` 与 `comptime_alloc`）、零开销 `?T` niche 可选类型、一等匿名元组（`()` 等价 `void`，支持 `.len` 与编译期下标 `tup[ct_idx]`）、现代区间/切片/`str`/编译期静态展开 `for` 循环（`for (x in ...)` / `0..n` / `0..=n`，支持索引、按址 `x.&` 及异构元组/反射切片展开）、纯前端展开自适应与多态 `inline fn` 及单态化 `reentrant fn`（无类型形参、`comptime` 类型/标量/数组/`TypeNode`/可调用函数符号形参、`args...` 异构元组包、返回推导、零独立内联 IR 符号、异步挂起点直接融入调用方 Frame）、只读静态反射（`std/reflect.TypeNode`、`@type_node(T)`/`expr.@type_node`）与动态值树（`std/reflect.Node`）、编译期 `expr.@type` 与 `expr.@field(name)` 及 `if`/`switch` 死分支剪除（零 DOM 反射）、布局精确 CFG-MIR `@comptime(expr)` 编译期求值（双执行并物化进 `.rodata`）、编译期元编程与类型合成（`comptime fn` 接入 `TypeNode` 反射遍历、`str` 下标/切片、嵌套 `[N] T` 编译期数组与依赖形参长度签名、`@emit struct`/`@emit enum`、编译期 `[N] T` 数组长度、`.rodata` 查表物化与 `@compile_error`）、C 可变参数 FFI（`extern sync fn` 尾部 `...`）、参数化容器 `std/vec`（`Vec(T)`，全通 `--freestanding` 与 `@comptime`）、包局部静态错误 `handler`（`handler (e: E_in) E_out` / `trap`）、包级 `global` 与拓扑序 `init()`/`fini()`、用户级可重入帧（`reentrant fn` / `receive` / `reply` / `@mbox_empty()`）、独立 freestanding 词法/格式化与 JSON 地基（`std/str`、`std/buf`、`std/fmt` 含编译期校验 `format`/`append_format`、`std/json` 零 DOM 静态 + `reflect.Node` 动态双轨、`std/path`）、零状态 I/O 词汇表与错误分类 `std/io`、统一单句柄两阶段 Push/Pull 字节块管线 `std/pipe`（`pipe.Node`）、基于可重入帧的进程标准流 `std/stdio`（含 Windows TTY UTF-8、`*_is_tty()` 与 `*_node()` 管线适配）、进程接口 `std/os`（参数、可重入串行环境变量服务、`cwd`/`set_cwd`、`pid`、`exit`/`abort`）、常驻异步日志服务 `std/log`，以及独立 freestanding C11 运行时核心（`runtime/cev_rt.c`）。
- **已知限制**：逃逸检查当前采用 Route A 明显局部/形参逃逸拦截（并非完整借用检查器）；`reentrant` 句柄当前为可拷贝 8 字节指针，两阶段关闭在 `move` 所有权落地前靠程序员契约配合运行期 `CLOSED` / 关机泄漏 trap 兜底；POSIX 宿主运行时仍链接系统 `libc`（`pthread`/系统调用），Windows 纯 Cev 可执行文件默认 `-nostdlib`（仅依赖 `kernel32.dll`）；`std/` 目前覆盖 `mem`、`reflect`、`vec`、`str`、`buf`、`fmt`、`json`、`path`、`io`、`pipe`、`stdio`、`os`、`fs`、`log`、`time`、`cpu` 模块。

## 文档

- [`DESIGN.md`](DESIGN.md) — 架构与语言设计总览与章节导航（分章位于 [`docs/design/`](docs/design/)）
- [`TODO.md`](TODO.md) — 活跃路线图与待办清单
- [`DONE.md`](DONE.md) — 已完成里程碑历史归档
- [`CONTRIBUTING.md`](CONTRIBUTING.md) — Bug 报告、PR 规范与贡献说明
- [`AGENTS.md`](AGENTS.md) — 面向 AI 编码代理的工程不变量与验证指南（英文）

## 开发方式与致谢

- **开发方式**：Cev 为个人项目，在设计评审、实现与代码审计中采用 AI 辅助工作流。所有语言设计思路均为原创或明确注明出处，仓库内未复制任何第三方源代码。
- **设计启发**：
  - **[Zig](https://ziglang.org/)**：显式分配器接口（`std/mem`）、错误联合 / `defer` / `errdefer` 语法体验及单工具链分发理念。
  - **[mimalloc](https://github.com/microsoft/mimalloc)**：`std/mem` 中段/页式分配器架构的概念启发（由 Cev 从零实现）。

## 许可证

Cev（编译器、标准库与运行时）采用 [MIT License](LICENSE) 开源。将 Cev 运行时链接到你的编译产物中不会对你的代码施加任何 copyleft 或传染性许可义务。
