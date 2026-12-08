# Fugue

Window UI, changed or added — a `.qml` file, a canvas hit test, a menu, a dialog, or a widget: follow [docs/ui-ergonomics.md](docs/ui-ergonomics.md). Each new control and each control you move meets the rules in that file. Update the file in the same change. [docs/canvas-look.md](docs/canvas-look.md) and [docs/spec.md](docs/spec.md) stay the look and the behavior.

Tests: [docs/testing.md](docs/testing.md) has the rules for what to test and how fast (about 5 s per file, a
minute for the suite) and how to run it. `bin/test --changed` runs only the tests a change can affect; run
the whole `bin/test` before you merge. `bin/build` links shared libraries (`FUGUE_SHARED_LIBS=OFF bin/build` in a fresh `build/` for static; the package is always static).

Worktrees: `bin/worktree <slug>` makes `../fugue-<slug>` on a new branch off a fresh origin/main with the templates and photocraft submodules checked out and the main checkout's `build-helper-*` folders linked in (`bin/link-helpers [worktree]`, idempotent; run it in an older worktree that has none, or Automatic sends AI work to a host); use it instead of `git worktree add` (an empty submodule fails six tests, and a dirty local `main` blocks `git pull`).

RunPod: use only RunPod's v2 REST API (`https://api.runpod.io/v2`, operationIds in docs.runpod.io/api-reference-v2/openapi.json). No GraphQL, no `rest.runpod.io`, no v1 (owner, 2026-11-28). `tests/engine/test_runpod_v2_only.cpp` greps `src/` and `helper/src/` for it.
