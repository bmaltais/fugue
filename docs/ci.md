# CI caches

Policy (owner, 2026-11-28): caches are **built on main, never on a branch**. GitHub lets a run read the caches of its own
ref and of the default branch, and a tag reads main's. The repo has 10 GB for all caches, evicted least-recently-used across
every scope, so a cache saved by a pull request is read by that branch alone and can push main's out.

- **Save** (`actions/cache/save`, `if: github.ref == 'refs/heads/main'`): only a push to main, the weekly schedule and a manual
  run on main. A pull request (a fork's included), a tag and a manual run on another branch **restore only**
  (`actions/cache/restore`). `github.ref` is `refs/heads/main` for push, schedule and dispatch there, never for the others.
- **Warm runs.** A push to main that changes what a cache holds runs the workflow in a build-only form: the build and the
  cache save, with no tests, smoke checks or uploads (`github.event_name == 'push' && github.ref_type != 'tag'` is the warm test).
  The paths: `helper/**` (the stable-diffusion.cpp pin is in `helper/CMakeLists.txt`), `packaging/PKGBUILD`, `CMakeLists.txt`,
  `bin/build*`, `bin/package-helper`, the Qt and libvips versions (they sit in `appimage.yml`), and the workflow file itself.
  The weekly Monday runs stay, to keep entries from expiring (7 days unused) and to catch drift.
- **Concurrency.** A newer push to main cancels the older warm run (group `<workflow>-main`). Tag, schedule and manual runs
  have a group of their own (`run_id`), so a release is never cancelled.
- **Tags** restore through the restore-keys below, which find main's newest entry, and save nothing.

## Keys

| Cache | Key | restore-keys |
|---|---|---|
| ccache, `test.yml` (x86, aarch64) | `test[-aarch64]-ccache-<hash PKGBUILD, helper/CMakeLists.txt>-<sha>` | same without `<sha>`, then `test[-aarch64]-ccache-` |
| ccache, `package.yml` (x86, aarch64) | `package[-aarch64]-ccache-<same hash>-<sha>` | the same two |
| ccache, CUDA helper aarch64 and tarballs | `helper-aarch64-ccache-` / `helper-tarball-<backend>-<hash helper/CMakeLists.txt, bin/package-helper>-<sha>` | the same two |
| ccache, `helper.yml` | `helper-vulkan-<hash helper/CMakeLists.txt, bin/build-helper>-<sha>` | the same two |
| ccache, `appimage.yml` | `appimage-ccache-<Qt version>-<sha>` | `...-<Qt version>-`, then `appimage-ccache-` |
| CMake, Qt (aqt), libvips | `cmake-<ver>-...`, `qt-<ver>-aqt-<ver>-...`, `libvips-<ver>-...` | none: saved once when missing |

ccache is content-addressed, so the hash segment only picks the best starting point; the bare-prefix fallback always hits once
main has saved anything. Each main run saves one new entry per key, and older ones age out by LRU.

## Sizes

Each job sets `CCACHE_MAXSIZE` (a ceiling, on-disk compressed): test 800 MB x86 and 800 MB aarch64, package 800 MB and 800 MB,
helper aarch64 1 GB, helper Vulkan 800 MB, tarballs CUDA 1 GB, Vulkan 500 MB, CPU 500 MB, AppImage 800 MB. That is about
7.8 GB of ccache plus about 1.2 GB for Qt, CMake and libvips, which is one generation under the 10 GB limit; real entries are
smaller. After the first main runs, read the "Cache saved" sizes in the logs (or `gh cache list`) and trim the ceilings so
two generations fit.

Checking it: a PR log shows `Cache restored from key: ...` and no `Cache saved`; a main run shows `Cache saved with key: ...`.
