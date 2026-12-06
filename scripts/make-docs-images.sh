#!/usr/bin/env bash
# Re-makes the README's pictures that come from tests (docs/recording-screenshots.md), trimmed by the
# code: hero*, templates, node-library, group, results*, inpaint-graph, outpaint-graph, mask-editor,
# mask-paint-node, mask-group, and the animated header (scripts/make-header.sh). Qt offscreen, scratch
# homes: nothing of yours is read. Not here: inpaint-result.png (a real GPU run) and the tour clips (devkit).
#   scripts/make-docs-images.sh [--install] [--no-build] [outdir]
# The pictures go to outdir (default: a new scratch folder, printed), or with --install into docs/images/.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
install=0 build=1 out=
for a in "$@"; do
    case $a in
    --install) install=1 ;;
    --no-build) build=0 ;;
    -h | --help) sed -n 2,8p "$0" | cut -c3-; exit 0 ;;
    *) out=$a ;;
    esac
done
if ((install)); then out=$root/docs/images; else out=${out:-$(mktemp -d "${TMPDIR:-/tmp}/fugue-docs-images.XXXXXX")}; fi
mkdir -p "$out"
out=$(cd "$out" && pwd)

if ((build)); then nice bin/build test_readme_shots test_canvas_run test_canvas_mask_node; fi

# The shot tests find templates/ from the build folder, so they run from there. A scratch home keeps
# the settings and recent files of the person running this out of the pictures.
home=$(mktemp -d)
trap 'rm -rf "${home:?}"' EXIT
export FUGUE_SHOT_DIR=$out QT_QPA_PLATFORM=offscreen HOME=$home XDG_CONFIG_HOME=$home/config XDG_DATA_HOME=$home/data FUGUE_HOME=$home/fugue
cd build
run() { echo "== $*" >&2; "$@" >/dev/null; }
run ./test_readme_shots hero
run ./test_readme_shots templatesDialog
run ./test_readme_shots nodeLibrary
run ./test_readme_shots group
run ./test_readme_shots maskTemplates
run ./test_readme_shots paintMaskNode
run ./test_readme_shots maskGroup
run ./test_canvas_run savesFinishedWorkflowsWhenAsked
run ./test_canvas_mask_node saveTheEditorOnTheTemplatesPicture
cd "$root"

# The header writes into docs/images/ itself, so it runs last and its two files move to outdir.
if command -v magick >/dev/null && command -v ffmpeg >/dev/null; then
    echo "== scripts/make-header.sh" >&2
    scripts/make-header.sh >/dev/null
    if ((!install)); then
        mv docs/images/header.webp docs/images/header.webm "$out"/
        git checkout -- docs/images/header.webp docs/images/header.webm
    fi
else
    echo "skipped header.webp: ImageMagick (magick) and ffmpeg are needed" >&2
fi

printf '\n%-24s %10s  %s\n' file bytes WxH
for f in hero hero-light templates node-library group results results-light inpaint-graph outpaint-graph \
    mask-editor mask-paint-node mask-group; do
    p=$out/$f.png
    if [[ -f $p ]]; then printf '%-24s %10d  %s\n' "$f.png" "$(stat -c %s "$p")" "$(magick identify -format '%wx%h' "$p")"
    else printf '%-24s %10s  %s\n' "$f.png" MISSING -; fi
done
for f in header.webp header.webm; do
    [[ -f $out/$f ]] && printf '%-24s %10d  %s\n' "$f" "$(stat -c %s "$out/$f")" "$(magick identify -format '%wx%h' "$out/$f[0]" 2>/dev/null || echo -)"
done
echo "outdir: $out"
