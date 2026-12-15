#!/bin/sh
#
# make.sh: make the files that the testers of a user test carry to the
# machine: the projects beside this script, the C one a git tree with one
# commit, and a short video with sound and subtitles.
#
# The video is FFmpeg's test picture, 1280x720 at 30 frames a second for two
# minutes, H.264 and AAC, with the seconds in large digits and a beep at each
# tenth of them, so that a seek that lands elsewhere shows and is heard. The
# subtitles beside this script, in Russian and in Kyrgyz, name every tenth
# second.
#
# It needs git and an ffmpeg with libx264, which `nix shell nixpkgs#git
# nixpkgs#ffmpeg-headless` gives.
#
# Usage: make.sh OUT
#
set -eu

[ $# -eq 1 ] || {
    echo "usage: make.sh OUT" >&2
    exit 2
}
here=$(cd "$(dirname "$0")" && pwd)
if [ -e "$1" ]; then
    echo "user-test: $1: exists; name a directory to make" >&2
    exit 1
fi
mkdir -p "$1"
out=$(cd "$1" && pwd)

for part in c cmake java-8 java-25 dotnet container system note.txt text.utf8 \
    clip.ru.srt clip.ky.srt; do
    cp -R "$here/$part" "$out/"
done

# The identity is the commit's alone, and no setting of the person who runs
# this is read or written.
(
    cd "$out/c"
    printf 'total\n' > .gitignore
    GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
    export GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM
    git init -q -b main .
    git config user.name "User Test"
    git config user.email test@example.org
    git add .
    git commit -q -m "Add up a bill"
)

ffmpeg -nostdin -loglevel error \
    -f lavfi -i "testsrc=size=1280x720:rate=30:duration=120" \
    -f lavfi -i "aevalsrc=0.4*sin(2*PI*660*t)*lt(mod(t\,10)\,0.5):s=48000:d=120" \
    -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 60 -c:a aac -b:a 96k \
    -movflags +faststart "$out/clip.mp4"
echo "user-test: $out: made"
