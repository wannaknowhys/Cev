# Contributing to Cev

Cev is a personal experimental language project in active early development. Design discussions, bug reports, and feedback are welcome, though response times are best-effort.

## Bug Reports

Please include:
- `cevc --version` output and your OS / LLVM version (`clang --version`)
- A minimal `.cev` reproduction file
- The exact command run and observed output / error message

## Pull Requests

- Before submitting a large change, open an issue to align on scope and design against [`DESIGN.md`](DESIGN.md).
- Keep compiler core code in pure ISO C11 with zero third-party dependencies (`-Wall -Wextra -Wpedantic -Werror`).
- Write code comments in English and ensure all test suites (`check_rt_abi`, `syntax`, `sema`, `ir_lint`, `runtime`, and `e2e`) pass.
- **AI-assisted contributions**: AI tools are used in Cev's own development, so AI-assisted PRs are not rejected on principle—however, you are responsible for understanding, verifying, and testing every line you submit, and for ensuring no third-party code is copied without attribution.
