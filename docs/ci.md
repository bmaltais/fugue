# CI caches

Policy (owner, 2026-11-28): caches are **built on main, never on a branch**. GitHub lets a run read the caches of its own
ref and of the default branch, and a tag reads main's. The repo has 10 GB for all caches, evicted least-recently-used across
every scope, so a cache saved by a pull request is read by that branch alone and can push main's out.

- **Save** (`actions/cache/save`, `if: always() && github.ref == 'refs/heads/main'`, so a failed or cancelled build keeps what it
  compiled): only a push to main, the weekly schedule and a manual run on main. A pull request (a fork's included), a tag and a manual run on another branch **restore only**
  (`actions/cache/restore`). `github.ref` is `refs/heads/main` for push, schedule and dispatch there, never for the others.
- **Warm runs.** A push to main that changes what a cache holds runs the workflow in a build-only form: the build and the
  cache save, with no tests, smoke checks or uploads (`github.event_name == 'push' && github.ref_type != 'tag'` is the warm test).
  The paths, per workflow (each also lists its own workflow file; `helper/**` excludes `*.md`, `smoke-http.sh` and
  `fugue-helper.service` where noted):
  - `test.yml`: `helper/**` (the stable-diffusion.cpp pin is in `helper/CMakeLists.txt`), `CMakeLists.txt`, `bin/build*`, `packaging/PKGBUILD`.
  - `package.yml`: `helper/**` (minus `.md`, `smoke-http.sh`, `fugue-helper.service`), `CMakeLists.txt`, `bin/build*`,
    `packaging/PKGBUILD`. A `changes` job reads the push's files and skips the packages when none of those changed (the
    workflow's own file alone, say).
  - `helper.yml`: `helper/**` (minus `.md`), `bin/build-helper`, `packaging/PKGBUILD`.
  - `helper-tarballs.yml`: `helper/**` (minus `.md`, `smoke-http.sh`, `fugue-helper.service`), `bin/package-helper`. It builds the
    x86_64 tarballs and the aarch64 CUDA one (`build-aarch64`, an arm runner; it was `package.yml`'s `helper-aarch64` until
    2026-11-29). **The one warm run that uploads:** its `helper-main` job publishes the build to the `helper-main` pre-release
    (docs/release.md), so the artifacts are kept on a push to main too, and the Vulkan and CPU tarballs' start check runs before it
    publishes (a few minutes). The publish job has its own concurrency group (`helper-main-publish`, never cancelled), so a manual
    run and a push run never interleave their uploads.
  - `appimage.yml`: `packaging/appimage/**` (minus `.md`), `CMakeLists.txt`, `bin/build*`.

  A change under `src/**` or `tests/**` starts no warm run: ccache is content-addressed, so a tag may start from a cache up to a
  week old (the weekly runs) and compile the changed files itself.
  The weekly Monday runs stay, to keep entries from expiring (7 days unused) and to catch drift.
- **Cancelled warm runs.** Cancelling a container job kills only the docker client, so the compile would go on and write
  `.ccache` while the save tars it (tar exits 1, the save is lost). Before each save an `if: always()` step kills the build
  user's processes in the container (`pkill -u tester` or `-u builder`; the root-run builds in `helper.yml` and `appimage.yml`
  kill the compiler processes by name; `helper-tarballs.yml` runs `docker stop` on the build container).
- **Reading the cache stats.** ccache's counters are kept in the restored `.ccache` folder, so they add up across runs. Each job zeroes
  them after the restore (`ccache -z`; `bin/package-helper` does it before its build), so the "Compiler cache use" step reports the
  hits and misses of that run only.
- **Eviction.** Each main run saves a new `<prefix>-<sha>` entry. A `prune-caches` job in each of those workflows (for Test: the separate `prune-test-caches.yml`, run after a Test run on main, because ci.yml calls test.yml with `contents: read` only) (`actions: write`,
  main only, after the build jobs succeeded) lists main's entries of each ccache prefix with `gh cache list --key <prefix>` and
  deletes all but the newest, so the entries of one workflow do not push the Qt, CMake and libvips caches out by LRU.
- **Concurrency.** A newer push to main cancels the older warm run (group `<workflow>-main`). Tag, schedule and manual runs
  have a group of their own (`run_id`), so a release is never cancelled.
- **Tags** restore through the restore-keys below, which find main's newest entry, and save nothing.

## Keys

| Cache | Key | restore-keys |
|---|---|---|
| ccache, `test.yml` (x86, aarch64) | `test[-aarch64]-ccache-<hash PKGBUILD, helper/CMakeLists.txt>-<sha>` | same without `<sha>`, then `test[-aarch64]-ccache-` |
| ccache, `package.yml` (x86, aarch64) | `package[-aarch64]-ccache-<same hash>-<sha>` | the same two |
| ccache, CUDA helper aarch64 (`helper-tarballs.yml`, `build-aarch64`) | `helper-aarch64-ccache-<hash helper/CMakeLists.txt, bin/package-helper>-<sha>` | the same two |
| ccache, `helper-tarballs.yml` (cuda, vulkan, cpu) | `helper-tarball-<backend>-<hash helper/CMakeLists.txt, bin/package-helper>-<sha>` | the same two |
| tool downloads (CMake, Vulkan SDK, ONNX Runtime's NuGet package), `helper-tarballs.yml` | `helper-tools-<backend>-<hash of the pinned versions and checksums in bin/package-helper>` | none: saved once when missing |
| `helper-image.yml`, a manual run from main | restores the two `helper-tarball-cuda-` and `helper-tools-cuda-` rows above with the same keys and never saves them (only `helper-tarballs.yml` does) | the same |
| ccache, `helper.yml` | `helper-vulkan-<hash helper/CMakeLists.txt, bin/build-helper>-<sha>` | the same two |
| ccache, `appimage.yml` | `appimage-ccache-<Qt version>-<sha>` | `...-<Qt version>-`, then `appimage-ccache-` |
| CMake, Qt (aqt), libvips | `cmake-<ver>-...`, `qt-<ver>-aqt-<ver>-...`, `libvips-<ver>-...` | none: saved once when missing |

ccache is content-addressed, so the hash segment only picks the best starting point; the bare-prefix fallback always hits once
main has saved anything. Each main run saves one new entry per key, and older ones age out by LRU.

## Sizes

Each job sets `CCACHE_MAXSIZE` (a ceiling, on-disk compressed): test 400 MB x86 and 400 MB aarch64 (run 46182480696 used 0.2 and 0.1 GB), package 1.5 GB and 1.5 GB (the x86 one was at 100.4% of 0.8 GB with 2947 cleanups),
helper aarch64 1.5 GB, helper Vulkan 800 MB, tarballs CUDA 1.5 GB, Vulkan 500 MB, CPU 500 MB, AppImage 400 MB (run 46182480822 used 0.17 GB). That is about
9 GB of ccache, about 1.2 GB for Qt, CMake and libvips, and about 0.9 GB for the tool downloads (CMake about 50 MB and ONNX Runtime's NuGet package about 130 MB each for
cuda, vulkan and cpu, plus the Vulkan SDK for vulkan), which is one generation at the ceilings and fits the 10 GB limit only
because real entries are smaller and the prune keeps one entry per prefix. The CUDA ceilings are provisional (1.5 GB until
measured). After the first main runs, read the "Cache saved" sizes in the logs (or `gh cache list`) and trim the ceilings.
The tool downloads sit in their own folder (`FUGUE_TOOLS_DIR`, default `~/.cache/fugue-package-helper/tools`; `/tools` in the
build container), not in `.ccache`, so a ccache entry carries no download and the downloads are saved once per version.

Checking it: a PR log shows `Cache restored from key: ...` and no `Cache saved`; a main run shows `Cache saved with key: ...`.

## The CUDA caches (2026-11-28)

The CUDA builds (the x86 helper tarball, the aarch64 CUDA helper, both in helper-tarballs.yml) take over an hour cold, so their caches are kept
first:
- On main, `helper-tarballs.yml` and `package.yml` do not cancel a running build when a newer merge arrives: the new run queues
  (GitHub keeps only the newest pending one), so the build finishes and saves a whole cache. Other workflows still cancel.
- `keep-cuda-caches.yml` restores the newest `helper-tarball-cuda-`, `helper-tools-cuda-` and `helper-aarch64-ccache-` entries
  every day, so least-recently-used eviction takes every other cache first. It saves and builds nothing.
- If one is still evicted, the next step is keeping it as an artifact in GHCR, which is never evicted.
