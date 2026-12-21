> From [sumeru](https://github.com/PratyushChauhan/sumeru) by Pratyush Chauhan (MIT). If you reuse these rules, please keep this credit.

# Agent rules

- Implement features in as few lines of code as possible.
- Bonus points if adding a feature reduces total lines of code.
- Keep UI consistent across the board.
- Use Doc strings with specified inputs and outputs for functions (Doxygen `@param`/`@return` in C++).
- Keep the docs updated.
- Add tests where required and keep them updated.
- "dev" is the working branch, main is the production branch.
- macOS UI is native SwiftUI (`macos/`) over `sumeru engine`; Linux keeps the Tauri/Svelte UI. App commands live once in `src-tauri/src/api.rs` (both UIs call `dispatch`). Swift follows the same rules (docstrings with inputs/outputs, minimal code); run `npm run test:macos`.
- PRs that ship a feature or change behavior/state must show it: screenshots and/or a short screen recording of the main flow plus every state touched (empty, loading, error, success, flag/route variants). Backend-only changes: a command + response screenshot or a ~10s clip that reproduces it. Pure docs/chore PRs are exempt. Put media in the PR body; never commit large videos.
- If a shot doesn't make the change obvious, annotate it: outline what changed and label the state (before/after, rest/hover, empty/error, desktop/narrow, or a measured size). Annotated images go in the PR body, not the repo. Skip annotation when the shot is already clear.

## Safety rules

Adapted from Holzmann's [Power of 10](https://spinroot.com/gerard/pdf/P10.pdf) (NASA/JPL). They apply to all C++, Swift and JS code. C++ is C++23, built with exceptions off.

1. Simple control flow: no direct or indirect recursion, no `goto`, no `setjmp`/`longjmp`, no exceptions (`throw`, `try`/`catch`). Early returns are fine.
2. Every loop has a provable bound: retry/poll/reconnect/read loops need a cap or timeout. Intentionally endless loops (servers) must be obviously so.
3. No unbounded growth: cap buffers, caches, queues and body reads fed by external input. No `new`/`delete`/`malloc`/`free`: own memory with containers, `std::unique_ptr` and RAII.
4. Functions stay under ~60 lines.
5. Check invariants: validate parameters and preconditions and return an error (aim for ~2 checks per non-trivial function); no filler asserts.
6. Smallest scope: no mutable globals or mutable `static`s; declare data where it's used.
7. Errors are values: fallible C++ functions return `std::expected<T, E>` (`std::optional<T>` when absence is the only failure) and are `[[nodiscard]]`. Never drop an error silently: no `(void)` cast, ignored result, `try?` or empty `catch` on fallible calls without a comment saying why. No `.value()`, `*` or `->` on an `expected`/`optional` you haven't checked, and no Swift `!` on runtime input. Don't call APIs that throw on runtime input (with exceptions off they abort): use `std::from_chars` over `std::stoi`, check bounds before indexing, and use non-throwing parser overloads.
8. Preprocessor only for `#include`, `#pragma once` and platform `#if` splits. No function-like macros (use `constexpr`, functions or templates), no token pasting, no variadic or recursive macros.
9. No owning raw pointers, pointer arithmetic, `reinterpret_cast`, C-style casts, unions, or more than one level of dereference. Avoid indirection that hides control flow (function pointers, `std::function`, virtual dispatch, dispatch by string): turn a string into an `enum class` once at the boundary (e.g. engine method names), then `switch` on it with no `default` so a missing case fails the build.
10. Zero warnings: the C++ compiler, clang-tidy, cppcheck, the Swift compiler, ESLint and svelte-check must pass clean.

In C++, call `sumeru_strict(<target>)` from `cmake/SumeruWarnings.cmake` on every target. It compiles with `-std=c++23 -fno-exceptions -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wold-style-cast -Werror`, builds everything with ASan and UBSan when configured with `-DSUMERU_SANITIZE=ON` (test builds), and runs clang-tidy and cppcheck on every compile (`-DSUMERU_LINT=OFF` skips them locally; CI keeps them on). `.clang-tidy` (`WarningsAsErrors: '*'`) enforces rules 1 (`misc-no-recursion`, `cppcoreguidelines-avoid-goto`), 3 (`cppcoreguidelines-owning-memory`, `cppcoreguidelines-no-malloc`), 4 (`readability-function-size` with `LineThreshold: 60`), 6 (`cppcoreguidelines-avoid-non-const-global-variables`), 7 (`bugprone-unused-return-value`, `bugprone-unchecked-optional-access`), 8 (`cppcoreguidelines-macro-usage`) and 9 (`cppcoreguidelines-pro-bounds-pointer-arithmetic`, `cppcoreguidelines-pro-type-reinterpret-cast`, `cppcoreguidelines-pro-type-union-access`, `cppcoreguidelines-pro-type-cstyle-cast`). Mark a justified exception on the line before it with `// NOLINTNEXTLINE(<check>) -- <reason>` (clang-tidy) or `// cppcheck-suppress <id> -- <reason>`.

Swift builds with `-warnings-as-errors` in `macos/Package.swift`. In JS/Svelte, `npm run lint` runs ESLint (`eslint.config.js`: rules 4, 7 and 9) and svelte-check with zero warnings allowed; mark an exception with `// eslint-disable-next-line <rule> -- <reason>`. Until the C++ port replaces it, Rust in `src-tauri/` keeps its clippy setup (`Cargo.toml`, `clippy.toml`).
