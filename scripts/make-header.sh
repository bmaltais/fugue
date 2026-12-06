#!/usr/bin/env bash
# Rebuilds the README's animated header (docs/images/header.webp, and header.webm) from the real window.
# Frames come from `test_canvas_run savesHeaderFrames` (Qt offscreen, a scratch home, the bundled
# text-to-image template and the fake provider's picture: nothing of yours). Needs ImageMagick and ffmpeg.
#   bin/build test_canvas_run && scripts/make-header.sh
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "${work:?}"' EXIT
mkdir "$work/shots" "$work/out"
(cd build && FUGUE_HEADER_DIR=$work/shots QT_QPA_PLATFORM=offscreen ./test_canvas_run savesHeaderFrames >/dev/null)

W=1280 H=360 FPS=12 BG='#0e0e10'
# The graph part of each frame (no run bar, zoom badge or toast), fitted to the banner's height.
GW=624 GH=346
for f in "$work"/shots/frame-*.png; do
    magick "$f" -crop 975x540+330+122 +repage -resize ${GW}x${GH}! "$work/g-$(basename "$f")"
done
magick -size ${GW}x${GH} "xc:$BG" "$work/g-frame-0.png"
# Left: the wordmark and one line.
magick -background none -density 192 share/brand/fugue-wordmark-white.svg -trim +repage -resize 330x "$work/mark.png"
magick -background none -fill '#9a9aa3' -font "$(fc-match -f '%{file}' sans-serif)" -pointsize 19 label:'Node-based AI workflows for Linux' "$work/tag.png"
magick -size ${W}x${H} "xc:$BG" "$work/mark.png" -gravity northwest -geometry +80+95 -composite \
    "$work/tag.png" -geometry +84+243 -composite "$work/base.png"
# Timeline in seconds: when each state is fully shown, with a 0.3 s fade from the one before.
times=(0 0.6 1.3 2.0 2.7 3.4 4.1 4.8 6.0)
names=(0 1 2 3 4 5 6 7 result)
total=8.8 fadeout=0.7
n=$(awk -v t=$total -v f=$FPS 'BEGIN{print int(t*f)}')
for ((i = 0; i < n; i++)); do
    t=$(awk -v i=$i -v f=$FPS 'BEGIN{print i/f}')
    read -r a b mix op < <(awk -v t="$t" -v total=$total -v fo=$fadeout -v ts="${times[*]}" 'BEGIN{
        k=split(ts,T," "); s=1; for(j=1;j<=k;j++) if (t>=T[j]) s=j;   # state s is the latest started
        m=(t-T[s])/0.3; if(m>1)m=1; if(s==1)m=1
        prev=(s>1)?s-2:0; op=1; if(t>total-fo) op=(total-t)/fo
        if(op<0)op=0
        printf "%d %d %d %.3f\n", prev, s-1, m*100, op }')
    na=${names[$a]} nb=${names[$b]}
    magick "$work/g-frame-$na.png" "$work/g-frame-$nb.png" -define compose:args=$mix -compose blend -composite \
        "$work/cur.png"
    # the whole graph fades out at the end of the loop, to the background it began on
    magick "$work/base.png" \( "$work/cur.png" -fill "$BG" -colorize "$(awk -v o=$op 'BEGIN{print int((1-o)*100)}')" \) \
        -geometry +$((W - GW - 50))+7 -compose over -composite "$work/out/f$(printf %04d $i).png"
done
ffmpeg -loglevel error -y -framerate $FPS -i "$work/out/f%04d.png" -c:v libwebp_anim -lossless 0 -q:v 70 -compression_level 6 -loop 0 docs/images/header.webp
ffmpeg -loglevel error -y -framerate $FPS -i "$work/out/f%04d.png" -c:v libvpx-vp9 -crf 33 -b:v 0 -pix_fmt yuv420p docs/images/header.webm
ls -l docs/images/header.webp docs/images/header.webm
