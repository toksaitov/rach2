#!/bin/sh
#
# build_freerdp.sh: build the pinned FreeRDP, with OpenH264 for its software
# H.264, for the Linux host that runs the RDP server of rdp/.
#
# Both tarballs are pinned in vendor/gnu/sources-extra.txt, and
# vendor/gnu/fetch.sh downloads each once into vendor/gnu/downloads/ and
# checks its digest. FreeRDP takes the patches beside this script,
# which the Readme describes. The build has the server and its channels, the
# client library that the tests' client links, the UDP transport of both,
# WinPR's tools, OpenSSL for TLS, and OpenH264; no client with a window, no
# sound system and no library the server does not use, so that the host needs
# only a compiler, CMake, Ninja, and OpenSSL's and zlib's headers. WinPR
# converts Unicode with its own tables, which spares ICU.
#
# The result is staged under build/vendor/freerdp/: bin/, include/, lib/ and
# lib/pkgconfig/, with OpenH264's library and headers beside FreeRDP's, and
# each library finds the others through its run path there. The work trees
# are under build/vendor-work/freerdp/.
#
# Usage: vendor/freerdp/build_freerdp.sh [FREERDP_TAR OPENH264_TAR]
# The Nix build supplies both verified archives, FREERDP_STAGE and FREERDP_JOBS.
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"
WORK="$REPO/build/vendor-work/freerdp"
STAGE="${FREERDP_STAGE:-$REPO/build/vendor/freerdp}"
FREERDP_VERSION=3.34.2
OPENH264_VERSION=2.7.0
JOBS="${FREERDP_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

for tool in cmake ninja make cc c++ pkg-config patch; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "freerdp: $tool not found; the build needs it" >&2
        exit 1
    fi
done
case $# in
    0)
        FREERDP_TAR="$(sh "$REPO/vendor/gnu/fetch.sh" --path freerdp)"
        OPENH264_TAR="$(sh "$REPO/vendor/gnu/fetch.sh" --path openh264)"
        ;;
    2) FREERDP_TAR=$1; OPENH264_TAR=$2 ;;
    *) echo "freerdp: supply both archives or neither" >&2; exit 2 ;;
esac
case "$FREERDP_TAR:$OPENH264_TAR" in
*"freerdp-$FREERDP_VERSION.tar.gz:"*"openh264-$OPENH264_VERSION.tar.gz") ;;
*)
    echo "freerdp: sources-extra.txt pins $(basename "$FREERDP_TAR") and" \
        "$(basename "$OPENH264_TAR"); change the versions here to match" >&2
    exit 1
    ;;
esac

rm -rf "$WORK"
if [ -z "${FREERDP_STAGE:-}" ]; then
    rm -rf "$STAGE"
fi
mkdir -p "$WORK" "$STAGE"

echo "freerdp: building OpenH264 $OPENH264_VERSION"
tar xzf "$OPENH264_TAR" -C "$WORK"
# No assembly: the host need not have NASM, and the C coder is fast enough
# for the frames of one desktop.
make -s -C "$WORK/openh264-$OPENH264_VERSION" -j"$JOBS" USE_ASM=No BUILDTYPE=Release \
    PREFIX="$STAGE" install-shared >"$WORK/openh264.log" 2>&1 || {
    tail -20 "$WORK/openh264.log" >&2
    echo "freerdp: OpenH264's build failed; see $WORK/openh264.log" >&2
    exit 1
}

echo "freerdp: building FreeRDP $FREERDP_VERSION"
tar xzf "$FREERDP_TAR" -C "$WORK"
SRC="$WORK/freerdp-$FREERDP_VERSION"
for change in ntlm-session-key ntlm-negotiate-flags openh264-skip channel-length avc444v2-width \
    udp-offer; do
    (cd "$SRC" && patch -s -p1 <"$SCRIPT_DIR/$change.patch")
done
PKG_CONFIG_PATH="$STAGE/lib/pkgconfig" cmake -S "$SRC" -B "$WORK/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX="$STAGE" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_RPATH="$STAGE/lib" -DCMAKE_PREFIX_PATH="$STAGE" \
    -DWITH_SERVER=ON -DWITH_SERVER_CHANNELS=ON -DWITH_SHADOW=OFF -DWITH_PROXY=OFF \
    -DWITH_PLATFORM_SERVER=OFF -DWITH_SAMPLE=OFF \
    -DWITH_CLIENT=ON -DWITH_CLIENT_COMMON=ON -DWITH_CLIENT_SDL=OFF -DWITH_X11=OFF \
    -DWITH_WAYLAND=OFF -DWITH_CLIENT_INTERFACE=OFF \
    -DWITH_RDPEUDP=ON -DWITH_RDPEUDP_SERVER=ON \
    -DWITH_OPENH264=ON -DWITH_FFMPEG=OFF -DWITH_SWSCALE=OFF -DWITH_DSP_FFMPEG=OFF \
    -DWITH_VIDEO_FFMPEG=OFF -DWITH_UNICODE_BUILTIN=ON -DWITH_JSON_DISABLED=ON \
    -DWITH_FUSE=OFF -DWITH_PCSC=OFF -DWITH_SMARTCARD_PCSC=OFF -DWITH_SMARTCARD_EMULATE=OFF \
    -DWITH_PKCS11=OFF -DWITH_KRB5=OFF -DWITH_CUPS=OFF -DWITH_PULSE=OFF -DWITH_ALSA=OFF \
    -DWITH_OSS=OFF -DWITH_SNDIO=OFF -DWITH_JPEG=OFF -DWITH_URIPARSER=OFF -DWITH_SOXR=OFF \
    -DWITH_FAAD2=OFF -DWITH_FAAC=OFF -DWITH_OPUS=OFF -DWITH_LAME=OFF -DWITH_CAIRO=OFF \
    -DWITH_WEBVIEW=OFF -DWITH_AAD=OFF -DWITH_LIBSYSTEMD=OFF -DWITH_MANPAGES=OFF \
    -DWITH_CCACHE=OFF -DWITH_CLANG_FORMAT=OFF -DCHANNEL_URBDRC=OFF -DBUILD_TESTING=OFF \
    >"$WORK/configure.log" 2>&1 || {
    tail -20 "$WORK/configure.log" >&2
    echo "freerdp: configure failed; see $WORK/configure.log" >&2
    exit 1
}
ninja -C "$WORK/build" -j"$JOBS" install >"$WORK/build.log" 2>&1 || {
    grep -n -A5 'error' "$WORK/build.log" | head -40 >&2
    echo "freerdp: the build failed; see $WORK/build.log" >&2
    exit 1
}
echo "freerdp: staged in $STAGE"
