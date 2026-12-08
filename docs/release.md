# How a release gets its SHA256SUMS

`install.sh` verifies the signature of the release's `SHA256SUMS` (`SHA256SUMS.sig`, below; `--allow-unsigned` for a release
before v0.1.0-test10, which has none) and every download against it (`sha256  name` lines, name without a path). Several
workflows add assets to one `v*` tag's release, so none of them edits that file: a download, edit and upload by two jobs at
once loses lines (found in review of #599).

- `package.yml` creates the release with the packages, each with a `<asset>.sha256` beside it.
- `appimage.yml` (the AppImage and its `.zsync`; it also commits the `.zsync` to the `appimage-zsync` branch, [appimage.md](appimage.md)) and `helper-tarballs.yml` (the three x86_64 helper tarballs, the aarch64 CUDA one and the x86_64 CUDA pacman package) wait for the release, then
  upload their assets and `<asset>.sha256` files. Nothing else.
- `release-sums.yml` is the one writer. It polls the release until every glob in `packaging/release-assets.txt` has an asset and
  its checksum file, builds `SHA256SUMS` with `packaging/release-sums.sh`, signs it (`SHA256SUMS.sig`, below), and uploads both
  once. After about five and a half hours (a hosted job dies at six) it fails and lists what is missing. When a job failed, fix it,
  and rerun `release-sums.yml` by hand on the tag (it signs again).

## The signature, and what Fugue checks

`fugue pair --from-release`, `--from-main` and the host updates (spec 8.7) trust a helper tarball only through a signed
`SHA256SUMS`: Fugue downloads `SHA256SUMS` and `SHA256SUMS.sig` itself, verifies the signature with the public key compiled into it
(`packaging/release-signing-public.pem`) as the set of the tag it expects, and only then gives the host the line of its asset to
check the download against. No ordering problem (the app needs no hash of a tarball of its own release).

What the signature proves, and what it does not: that the holder of the key (CI, through the secret) vouched for exactly these lines
as the files of exactly this tag. The signed message is `"<tag>\n"` and then the file, so a helper-main set served as a release, or
an older release's set under a newer tag, does not verify. An asset swapped on GitHub *after* signing is caught (its sha256 is not
its line). It does not by itself prove the files were CI's own builds: anything on the release when `release-sums.yml` ran would be
signed. So before signing, `release-sums.yml` checks each helper tarball's build provenance (`gh attestation verify`, made by
`helper-tarballs.yml` on that tag) and that its bytes are its line; a tarball swapped while the release was assembled fails there
and nothing is signed. The packages and the AppImage are signed as uploaded (their jobs attest nothing yet). For helper-main the
publishing job signs the files it built itself, in the same job.

- **The key.** Ed25519, made once by the owner with OpenSSL (`openssl genpkey -algorithm ed25519`). The private key is the repo
  secret `FUGUE_RELEASE_SIGNING_KEY` (the PEM) and the owner's backup; the public PEM is the file above. A new key means a new file
  and a Fugue release: builds that carry the old key refuse everything signed with the new one.
- **Signing** is `packaging/sign-sums.sh <SHA256SUMS> <tag>`: the key from the environment into a 0600 file in a 0700 folder,
  removed at once and never printed; `openssl pkeyutl -sign -rawin` over `"<tag>\n"` and the file; the 64-byte signature checked against the committed public key (a secret
  that is not the trusted key fails here, not on every host); `SHA256SUMS.sig` is its base64. Only a signing step has the secret in
  its environment; a pull request never runs one (and a fork's gets no secrets). `tests/sign_sums.sh` (CTest `sign_sums`) runs the
  script with test keys; `test_release_signing` signs with the script and verifies with Fugue's code, so the two formats cannot drift.
- **Recommended hardening (the owner's setting, not done):** put `FUGUE_RELEASE_SIGNING_KEY` in a GitHub Environment limited to
  `main` and `v*` tags (Settings > Environments, deployment branches and tags), and give the two signing jobs `environment:` that
  name, so no other ref's workflow can read the secret even if a workflow file is changed on a branch.
- **By hand** (a rerun of a release's sums): rerun `release-sums.yml` on the tag, which signs again. Never upload a
  `SHA256SUMS` or `.sig` made elsewhere.

## The rolling build: `helper-main`

On a push to main that changes the helper (the paths of `helper-tarballs.yml`) and on a manual run on main, `helper-tarballs.yml`
builds the four helper tarballs, starts the Vulkan and CPU ones in a clean Ubuntu, and its `helper-main` job (one at a time,
concurrency group `helper-main-publish`) replaces the files of the pre-release `helper-main`: the tarballs,
`helper-main.json` (`{"commit", "fork", "ggml", "date"}`: the commit and the fork and ggml pins of its `helper/CMakeLists.txt`) and a
`SHA256SUMS` of all five, signed as above with the tag `helper-main`. The tag `helper-main` is moved to the commit (a push by the job's token starts no
workflow). The tarballs and the manifest go up first and the signed `SHA256SUMS` last: a download between the two finds a tarball the
old `SHA256SUMS` does not list, and Fugue refuses it (try again a minute later). The weekly run does not publish. `fugue pair
<host> --from-main` installs from it (a warning when its pins are not the running Fugue's), and a development build's host updates
take it only when its pins are the build's. What cannot be checked before a real push to main: the `gh release` and tag calls
themselves (actionlint checks the workflow's shape).

A new asset kind: add its glob to `packaging/release-assets.txt` and have its job upload `<asset>.sha256`.

Caches: [ci.md](ci.md). **Before tagging**, wait for main's warm runs on the release commit to finish, so the tag's build starts
from caches that include it: `gh run list --branch main --commit <sha>` shows them (Test, Package, Helper, Helper tarballs,
AppImage; a workflow whose paths the commit did not touch has no run). Then tag.

`tests/release_sums.sh` (CTest `release_sums`) runs the script against a fake asset folder: complete, missing, upload not
finished, disagreeing and malformed parts. The workflows themselves can only be exercised by a tag.

## What the packages are built against

The `fugue` packages (x86_64 and aarch64, `package.yml`) are built in containers whose mirror list is Omarchy's stable one
(`stable-mirror.omarchy.org`, `arm-stable-mirror.omarchy.org`), after `pacman -Syyuu`. Omarchy's stable and rc mirrors trail
Arch, and a program built against a newer libvips does not load against an older one: v0.1.0-test16, built on the newest Arch
(libvips 8.19), failed at start with `undefined symbol` on the mirrors' 8.18 (#931). The other direction works: libvips 8.19
removed old calls (the `vips7` `im_*` set and some deprecated `vips_*`), none of which Fugue imports.

Three things guard it:

- `packaging/PKGBUILD` records the major.minor of libvips, `qt6-base` and `qt6-declarative` it built against, so pacman refuses
  to install over older ones.
- `install.sh` starts the downloaded program before `sudo` and the installed one afterwards, and suggests `--appimage` when the
  loader refuses it.
- `package.yml` fails if the x86_64 package names no libvips version.

Limits: Fugue uses Qt's private API, which Qt does not keep between minor versions, so when Arch or Omarchy edge moves to a new
Qt minor before stable does, the package may not start there until stable follows and a release is made. `install.sh` says so
before installing. If Fugue ever needs a library newer than stable offers, the build fails at configure time. `test.yml`, the
AppImage and the helper tarballs are not built from these mirrors.

## The x86_64 CUDA pacman package

`fugue-helper-cuda-<ver>-x86_64.pkg.tar.zst` is made by the `cuda-package` job of `helper-tarballs.yml`: it repackages the CUDA
tarball the same workflow built (no second CUDA compile, no GPU machine) with `packaging/fugue-helper-cuda/PKGBUILD` in an Arch
container, and on a tag uploads it and its `.sha256` to the release. It is in `packaging/release-assets.txt`, so `release-sums.yml`
waits for it and signs its line. `<ver>` is the tag without its `v` and with `-` as `_`, `pkgrel` is 1: the same version as the `fugue`
package, so `pacman -Syu` upgrades both.

It installs the binary as `/usr/lib/fugue/cuda/fugue-helper-cuda`, linked from `/usr/lib/fugue/fugue-helper-cuda` (where the app
looks, `<app>/../lib/fugue`), and the tarball's `lib/` (libcudart, libcublas, libcublasLt, libgomp, ONNX Runtime's GPU build with
cuDNN, unmodified: the CUDA licence forbids stripping them) next to it in `/usr/lib/fugue/cuda/lib/`, where the binary's RUNPATH
`$ORIGIN/lib` finds them. Not `/usr/lib/fugue/lib/`: the `fugue` package's Vulkan helper looks for ONNX Runtime in its own `lib/` first
and would take this GPU build in place of Arch's `onnxruntime`; the CUDA EULA notes and libgomp's copyright are in `/usr/share/licenses/fugue-helper-cuda/`.
It depends on `fugue`, `nvidia-utils` (libcuda.so.1), `gcc-libs` and `ca-certificates`, not on Arch's `cuda` or OpenSSL (linked
into the binary). Its binary is built on Ubuntu 22.04 and nothing of it links to the build mirror's libraries. The source `packaging/PKGBUILD`
still builds a `fugue-helper-cuda` from source against Arch's `cuda` for people who build themselves.

By hand (a lost job, or a check on a changed PKGBUILD), from a release's tarball:

```sh
gh release download <tag> -p fugue-helper-cuda-x86_64-linux.tar.zst -D /tmp/tb
cd packaging/fugue-helper-cuda
SRCDEST=/tmp/tb FUGUE_VERSION=<ver> FUGUE_TARBALL_SHA256=$(sha256sum /tmp/tb/*.tar.zst | cut -d' ' -f1) makepkg -f --nodeps
```

To redo the job for a tag, rerun `helper-tarballs.yml` on it; `gh release upload ... --clobber` replaces the files, and then rerun
`release-sums.yml`.
