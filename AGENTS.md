> From [sumeru](https://github.com/PratyushChauhan/sumeru) by Pratyush Chauhan (MIT). If you reuse these rules, please keep this credit.

# Agent rules

- Implement features in as few lines of code as possible.
- Bonus points if adding a feature reduces total lines of code.
- Keep UI consistent across the board.
- Use Doc strings with specified inputs and outputs for functions.
- Keep the docs updated.
- Add tests where required and keep them updated.
- "dev" is the working branch, main is the production branch.
- macOS UI is native SwiftUI (`macos/`) over `sumeru engine`; Linux keeps the Tauri/Svelte UI. App commands live once in `src-tauri/src/api.rs` (both UIs call `dispatch`). Swift follows the same rules (docstrings with inputs/outputs, minimal code); run `npm run test:macos`.
- PRs that ship a feature or change behavior/state must show it: screenshots and/or a short screen recording of the main flow plus every state touched (empty, loading, error, success, flag/route variants). Backend-only changes: a command + response screenshot or a ~10s clip that reproduces it. Pure docs/chore PRs are exempt. Put media in the PR body; never commit large videos.
- If a shot doesn't make the change obvious, annotate it: outline what changed and label the state (before/after, rest/hover, empty/error, desktop/narrow, or a measured size). Annotated images go in the PR body, not the repo. Skip annotation when the shot is already clear.

## Safety rules

Adapted from Holzmann's [Power of 10](https://spinroot.com/gerard/pdf/P10.pdf) (NASA/JPL). They apply to all Rust, Swift and JS code.

1. Simple control flow: no direct or indirect recursion. Early returns are fine.
2. Every loop has a provable bound: retry/poll/reconnect/read loops need a cap or timeout. Intentionally endless loops (servers) must be obviously so.
3. No unbounded growth: cap buffers, caches, queues and body reads fed by external input.
4. Functions stay under ~60 lines.
5. Check invariants: validate preconditions and return an error (aim for ~2 checks per non-trivial function); no filler asserts.
6. Smallest scope: no mutable globals; declare data where it's used.
7. Never drop errors silently: no `let _ =`, `.ok()`, `try?` or empty `catch` on fallible calls without a comment saying why; no `unwrap`/`expect`/`!` on runtime input.
8. Keep `#[cfg]`/`#if` to platform splits; keep macros simple.
9. No `unsafe` or raw pointers; avoid indirection that hides control flow (`Box<dyn Fn>`, dispatch by string).
10. Zero warnings: clippy, the Swift compiler, ESLint and svelte-check must pass clean.

In Rust, clippy lints in `src-tauri/Cargo.toml` (limits in `clippy.toml`) enforce rules 4, 7 and 9 (and rule 2 for `loop`s with no exit). Warnings are errors: `warnings = "deny"` in `Cargo.toml` and `-warnings-as-errors` in `macos/Package.swift`, so any rustc, clippy or Swift warning fails the build. Mark a justified exception with `#[expect(lint, reason = "...")]` at the line it applies to, and use `log_err` for best-effort calls whose failure should still be visible. In JS/Svelte, `npm run lint` runs ESLint (`eslint.config.js`: rules 4, 7 and 9) and svelte-check with zero warnings allowed; mark an exception with `// eslint-disable-next-line <rule> -- <reason>`.
