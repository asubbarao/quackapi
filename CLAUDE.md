# quackapi — agent notes

Before every commit that touches `src/` or `test/`, run `make format-ci`. It formats with the
exact tools the Code Quality check uses (clang-format 11.0.1, black 24, via uv); `make format-fix`
uses whatever clang-format is on PATH, which formats differently or is missing, and a
format-only red CI run is the result. `make format-ci-check` is the check CI runs.

GitHub runs no checks for a push whose newest commit message contains `[skip ci]`, also when `git revert` only quotes
it from the commit it undoes. Reword such a message before you push, and never read "no checks" as "checks passed".
