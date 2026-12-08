# Inter (the PhotoCraft panel's face)

`inter-regular-latin.ttf` and `inter-semibold-latin.ttf` are Latin subsets of Inter 4.1 (Regular and SemiBold), by The Inter
Project Authors, SIL Open Font License 1.1 with no Reserved Font Name; the licence text is `LICENSE.inter`. PhotoCraft draws its
interface in Inter, so Fugue's PhotoCraft panel (`src/photocraft/`, docs/photocraft-panel.md) does too. Only that window uses
them: they are loaded when it opens (`PhotoCraftTheme`), and every other window keeps the system's face.

Source: the upstream release, not a copy from an installed application.

    https://github.com/rsms/inter/releases/download/v4.1/Inter-4.1.zip
    sha256 9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e  Inter-4.1.zip
    sha256 40d692fce188e4471e2b3cba937be967878f631ad3ebbbdcd587687c7ebe0c82  extras/ttf/Inter-Regular.ttf
    sha256 78a843fade9d4612a5567302fb595b56976eb5fcebf4fea5a5912d638bafcde3  extras/ttf/Inter-SemiBold.ttf

Made with (fonttools, outside the repo; about 52 KB each). Latin-1, Latin Extended-A, dashes, quotes, the ellipsis, arrows and
the minus; kerning, ligatures, tabular figures (the panel's counts and times):

    for w in Regular SemiBold; do
      uvx --from fonttools pyftsubset extras/ttf/Inter-$w.ttf \
        --unicodes="U+0020-007E,U+00A0-017F,U+2010-2027,U+2030,U+2039,U+203A,U+2190-2193,U+2212,U+2215,U+22EF" \
        --layout-features='kern,liga,calt,tnum,case,ccmp,locl,mark,mkmk' --no-hinting --desubroutinize \
        --output-file=inter-$(echo $w | tr A-Z a-z)-latin.ttf
    done

    sha256 ca8406174d4891f8b3d4ac88c11050b2507e0eaef30721150c7695ed3ae290b7  inter-regular-latin.ttf
    sha256 dbfa3408720b5f3c4020e096d2ceef378704fd364263bb3844a457ef0a6cc86b  inter-semibold-latin.ttf
