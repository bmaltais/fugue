# Third-party code in the nodes library

- `stb_truetype.h` v1.28 (https://github.com/nothings/stb): public domain (or MIT, the file's choice), unchanged. It rasterizes
  text with no GUI and no system font, for Draw Text (`src/nodes/text_raster.*`). Compiled only in `text_raster.cpp`.
- `pocketfft_hdronly.h` (https://github.com/mreineck/pocketfft, branch `cpp`, commit 4d865cba24359b05b37da4e75aee24498c3b78e7
  of 2026-10-18, sha256 518a95c552aeaee352aa30122137cd9e135d23c91e2863d9272aaa758744c86d): BSD 3-clause, the license in the
  file's header, unchanged. The FFT of Align to Original's phase correlation (`src/nodes/align_to_original.cpp`, built with
  `POCKETFFT_NO_MULTITHREADING`). Compiled only there. Vendored rather than libvips' FFT: the AppImage's libvips is built
  without fftw (`-Dauto_features=disabled`, `.github/workflows/appimage.yml`), so `vips_fwfft` is not there.
