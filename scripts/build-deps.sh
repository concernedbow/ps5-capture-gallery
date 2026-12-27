#!/usr/bin/env bash
# Downloads and builds the static libraries the payload links against.
#   scripts/build-deps.sh ps5    needs PS5_PAYLOAD_SDK
#   scripts/build-deps.sh host   for running the server on a Linux PC
set -euo pipefail

TARGET="${1:-ps5}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$ROOT/build/$TARGET"
SRC="$WORK/src"
OUT="$WORK/deps"
DL="$ROOT/build/downloads"
JOBS="$(nproc)"

FFMPEG_VER=7.1.6
X264_REV=b35605ace3ddf7c1a5d67a2eb553f034aef41d55
MBEDTLS_VER=3.6.8
ZLIB_VER=1.3.1
JXRLIB_REV=1ef17dd8b7b6e958241914c8911d942a43837233

mkdir -p "$SRC" "$OUT" "$DL"

fetch() { # url file sha256
    [ -f "$DL/$2" ] || { curl -fL --retry 3 -o "$DL/$2.part" "$1"; mv "$DL/$2.part" "$DL/$2"; }
    echo "$3  $DL/$2" | sha256sum -c --quiet
}

unpack() { # file dir
    [ -d "$SRC/$2" ] && return
    mkdir -p "$SRC/$2.tmp"
    tar -xf "$DL/$1" -C "$SRC/$2.tmp" --strip-components=1
    mv "$SRC/$2.tmp" "$SRC/$2"
}

fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz" ffmpeg.tar.xz d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f
fetch "https://code.videolan.org/videolan/x264/-/archive/$X264_REV/x264-$X264_REV.tar.gz" x264.tar.gz cd71a7515b0e9a012e1ac9b1f8415bebcaf6fc97d4db32286642ac4c0fbe24f9
fetch "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS_VER/mbedtls-$MBEDTLS_VER.tar.bz2" mbedtls.tar.bz2 bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
fetch "https://github.com/4creators/jxrlib/archive/$JXRLIB_REV.tar.gz" jxrlib.tar.gz 92f57ad64dd44efc558017384240baadaadcbc7d274dcfc5f4f06629c3dfb1da
fetch "https://github.com/madler/zlib/releases/download/v$ZLIB_VER/zlib-$ZLIB_VER.tar.gz" zlib.tar.gz 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
unpack ffmpeg.tar.xz ffmpeg
unpack x264.tar.gz x264
unpack mbedtls.tar.bz2 mbedtls
unpack jxrlib.tar.gz jxrlib
unpack zlib.tar.gz zlib

X264_CROSS=() ; FF_CROSS=()
if [ "$TARGET" = ps5 ]; then
    : "${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the ps5-payload-sdk directory}"
    # shellcheck disable=SC1091
    . "$PS5_PAYLOAD_SDK/toolchain/prospero.sh"
    unset DESTDIR PREFIX AS LD STRINGS
    X264_CROSS=(--host=x86_64-freebsd)
    FF_CROSS=(--enable-cross-compile --target-os=freebsd --arch=x86_64
              --cc="$CC" --cxx="$CXX" --ar="$AR" --nm="$NM" --ranlib="$RANLIB" --strip="$STRIP")
    export STRIP
    # The SDK keeps the maths functions in libc, but configure scripts want -lm.
    mkdir -p "$OUT/lib"
    [ -f "$OUT/lib/libm.a" ] || "$AR" rcs "$OUT/lib/libm.a"
    X264_CROSS+=(--extra-ldflags="-L$OUT/lib")
else
    export CC="${CC:-cc}" AR="${AR:-ar}" RANLIB="${RANLIB:-ranlib}"
fi

if [ ! -f "$OUT/lib/libx264.a" ]; then
    (cd "$SRC/x264" && AS=nasm ./configure --prefix="$OUT" "${X264_CROSS[@]}" \
        --enable-static --enable-pic --disable-cli --disable-opencl --bit-depth=8 \
        --chroma-format=420 --disable-avs --disable-swscale --disable-lavf \
        --disable-ffms --disable-gpac --disable-lsmash
     make -j"$JOBS" && make install)
fi

if [ ! -f "$OUT/lib/libz.a" ]; then
    (cd "$SRC/zlib"
     mkdir -p obj "$OUT/lib" "$OUT/include"
     for f in adler32 crc32 deflate inffast inflate inftrees trees zutil compress uncompr; do
         "$CC" -O2 -fPIC -w -DHAVE_UNISTD_H -c "$f.c" -o "obj/$f.o"
     done
     "$AR" rcs "$OUT/lib/libz.a" obj/*.o
     cp zlib.h zconf.h "$OUT/include/")
fi

if [ ! -f "$OUT/lib/libavcodec.a" ]; then
    (cd "$SRC/ffmpeg" && PKG_CONFIG_PATH="$OUT/lib/pkgconfig" PKG_CONFIG_LIBDIR="$OUT/lib/pkgconfig" \
     ./configure --prefix="$OUT" "${FF_CROSS[@]}" \
        --pkg-config=pkg-config --pkg-config-flags=--static \
        --extra-cflags="-I$OUT/include" --extra-ldflags="-L$OUT/lib" \
        --enable-gpl --enable-libx264 --enable-zlib --enable-pic --enable-static --disable-shared \
        --disable-everything --disable-autodetect --disable-programs --disable-doc \
        --disable-network --disable-debug --disable-avdevice --disable-avfilter --disable-postproc \
        --enable-protocol=file \
        --enable-demuxer=matroska,mov \
        --enable-muxer=mp4 \
        --enable-decoder=vp8,vp9,h264,hevc,opus,vorbis,aac,mjpeg,png \
        --enable-encoder=libx264,aac,mjpeg \
        --enable-parser=vp8,vp9,h264,hevc,opus,vorbis,aac \
        --enable-bsf=vp9_superframe,vp9_superframe_split,extract_extradata,aac_adtstoasc
     make -j"$JOBS" && make install)
fi

if [ ! -f "$OUT/lib/libmbedtls.a" ]; then
    cp "$ROOT/third_party/mbedtls_user_config.h" "$SRC/mbedtls/include/mbedtls_user_config.h"
    (cd "$SRC/mbedtls" && make -j"$JOBS" lib CC="$CC" AR="$AR" RL="$RANLIB" \
        CFLAGS="-O2 -fPIC -w -DMBEDTLS_USER_CONFIG_FILE='<mbedtls_user_config.h>'"
     cp library/libmbed{tls,x509,crypto}.a "$OUT/lib/"
     cp -R include/mbedtls include/psa include/mbedtls_user_config.h "$OUT/include/")
fi

if [ ! -f "$OUT/lib/libjxr.a" ]; then
    (cd "$SRC/jxrlib"
     mkdir -p obj
     # jxrlib was written for Windows and leaves these two undeclared elsewhere.
     printf '#include <wchar.h>\nunsigned int _byteswap_ulong(unsigned int);\n' > jxr_compat.h
     ls image/sys/*.c image/decode/*.c image/encode/*.c jxrgluelib/*.c | xargs -P "$JOBS" -I{} sh -c \
        '"$CC" -O2 -fPIC -w -D__ANSI__ -DDISABLE_PERF_MEASUREMENT -include jxr_compat.h \
            -I. -Icommon/include -Iimage/sys -Ijxrgluelib -c "$1" -o "obj/$(echo "$1" | tr / _).o"' _ {}
     "$AR" rcs "$OUT/lib/libjxr.a" obj/*.o
     mkdir -p "$OUT/include/jxr"
     cp common/include/*.h image/sys/*.h jxrgluelib/*.h "$OUT/include/jxr/")
fi
echo "deps ready in $OUT"
