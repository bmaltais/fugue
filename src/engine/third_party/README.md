# Third-party code in the engine library

- `monocypher/` Monocypher 4.0.3 (https://monocypher.org, https://github.com/LoupVaillant/Monocypher): `monocypher.c`/`.h` from
  `src/` and `monocypher-ed25519.c`/`.h` from `src/optional/` of the release tarball, unchanged, with its `LICENCE.md`. Dual-licensed
  CC0-1.0 or BSD-2-Clause; Fugue takes it under CC0-1.0. It checks the Ed25519 signature (RFC 8032, SHA-512) of a helper download's
  SHA256SUMS (`crypto_ed25519_check`, `src/engine/release_signing.cpp`), so the app links no OpenSSL: a host's libcrypto soname
  (`libcrypto.so.3`, `.so.4`) is then never a reason Fugue does not start. Built as its own C target (`fugue_monocypher` in
  CMakeLists.txt), compiled with `-Wall -Wextra -pedantic` and no warning.
  - Tarball `monocypher-4.0.3.tar.gz`, the same bytes from https://monocypher.org/download/ and the GitHub release 4.0.3:
    sha256 `8cc9bc341a66249016db9bd70e9142d8d0aef9945973744b1ac05dbc55d8ee66` (GitHub's asset digest), sha512
    `40904ada5c7ee4f7741733e38b69a30a4b0561cbffba5ffe7c2dce16136d540251ec0d9056ff606510d3b5b708fb8a40db7e0870d4a0b2dc17ba2bfb880f8965`
    (the site's `.sha512`). The release publishes no signature.
  - To update: replace the four files from a new release's tarball, check its hash the same way, and change the version and hashes here.
