# Layout font

`FugueTestSans-Regular.ttf` is a subset of Noto Sans Regular 2.015 (SIL Open Font License 1.1, no Reserved Font
Name; the licence text is `LICENSE.notosans`), renamed so that a system Noto Sans cannot be taken in its place.
It is what a layout is measured with (`src/canvas/layout_font.h`): node widths follow the font, and a font that
ships with Fugue makes `fugue layout check` and `test_template_overlap` answer the same on every machine. The window
never draws with it. It holds Basic Latin and the symbols the nodes
draw (no-break space, degree, middle dot, multiplication sign, dashes, quotes, ellipsis, minus, midline
ellipsis; Noto Sans has no arrows, so ← and → draw as the font's own box), without hinting.

Made with (fonttools, outside the repo; the output is 12 KB):

    uvx --from fonttools pyftsubset /usr/share/fonts/noto/NotoSans-Regular.ttf \
      --unicodes="U+0020-007E,U+00A0,U+00B0,U+00B7,U+00D7,U+2013,U+2014,U+2018,U+2019,U+201C,U+201D,U+2026,U+2190,U+2192,U+2212,U+22EF" \
      --layout-features='kern,liga,calt' --no-hinting --desubroutinize --output-file=subset.ttf
    uvx --from fonttools python -c "
    from fontTools.ttLib import TTFont
    f = TTFont('subset.ttf')
    for n in f['name'].names:
        if n.nameID in (1, 4, 16): n.string = 'Fugue Test Sans' + (' Regular' if n.nameID == 4 else '')
        if n.nameID == 6: n.string = 'FugueTestSans-Regular'
        if n.nameID == 3: n.string = 'FugueTestSans-Regular'
    f.save('FugueTestSans-Regular.ttf')"
