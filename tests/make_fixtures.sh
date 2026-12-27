#!/usr/bin/env bash
# Builds a fake /user/av_contents. Needs ffmpeg with libvpx, libopus and libx264.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT="${1:-test-media}"
A="$OUT/photo/NPXS40087/PPSA01325/011"; B="$OUT/photo/NPXS40087/CUSA00001/002"
V="$OUT/video/NPXS40087/PPSA01325/011"; W="$OUT/video/NPXS40087/PPSA09999/001"
mkdir -p "$A" "$B" "$V" "$W" build
F=(ffmpeg -nostdin -loglevel error -y)
TONE=(-f lavfi -i "sine=440:sample_rate=48000")

cc -O1 -w -D__ANSI__ -isystem build/host/deps/include/jxr -o build/make_jxr tests/make_jxr.c \
    build/host/deps/lib/libjxr.a -lm

"${F[@]}" -f lavfi -i "mandelbrot=s=1920x1080" -frames:v 1 -update 1 "$A/shot1.jpg" &
"${F[@]}" -f lavfi -i "testsrc2=s=3840x2160" -frames:v 1 -update 1 "$B/shot2.png" &
build/make_jxr half 1920 1080 "$A/hdr_half.jxr" &
build/make_jxr pq 1280 720 "$A/hdr_pq.jxr" &
"${F[@]}" -f lavfi -i "testsrc2=s=1920x1080:r=60" "${TONE[@]}" -t 4 -c:v libvpx-vp9 -deadline realtime \
    -cpu-used 8 -row-mt 1 -b:v 8M -pix_fmt yuv420p -colorspace bt709 -color_primaries bt709 -color_trc bt709 \
    -c:a libopus -ac 2 "$V/clip.webm" &
# Flat 100 nit grey, then flat 1000 nits: values the tone mapper can be checked against.
"${F[@]}" -f lavfi -i "color=black:s=1280x720:r=30,format=yuv420p10le,geq=lum='if(lt(X,640),509,723)':cb=512:cr=512" \
    "${TONE[@]}" -t 2 -c:v libvpx-vp9 -profile:v 2 -deadline realtime -cpu-used 8 -b:v 4M \
    -colorspace bt2020nc -color_primaries bt2020 -color_trc smpte2084 -color_range tv -c:a libopus "$V/hdr.webm" &
"${F[@]}" -f lavfi -i "smptehdbars=s=1280x720:r=30" "${TONE[@]}" -t 3 -c:v libx264 -preset veryfast \
    -pix_fmt yuv420p -c:a aac -movflags +faststart "$W/clip.mp4" &
wait
head -c 5000 "$V/clip.webm" > "$V/broken.webm"

python3 - "$A" "$B" "$V" "$W" <<'PY'
import calendar, os, pathlib, sys, time
names = ["ASTRO's PLAYROOM", 'Quote "Test" \u2122', "ASTRO's PLAYROOM", "Another_Game"]
when = calendar.timegm((2026, 12, 20, 18, 30, 0))
for folder, name in zip(sys.argv[1:], names):
    for i, f in enumerate(sorted(pathlib.Path(folder).iterdir())):
        if f.suffix == ".dat":
            continue
        t = when - i * 90000
        stamp = time.strftime("%Y%m%d%H%M%S", time.gmtime(t))
        f.with_suffix(".dat").write_bytes(b"\0" * 0x44 + f"{name}_{stamp}".encode() + b"\0" * 64)
        os.utime(f, (t, t))
PY
