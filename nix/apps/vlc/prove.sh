#!/bin/sh
# Play a generated clip, then check VLC's audio at the session's sink and that
# its window keeps one size over five starts.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-vlc.XXXXXX")
# A track turned on in the middle of a caption shows from the next one.
python3 - > "$work/captions.srt" <<'PY'
for n, start in enumerate(range(2, 87, 5), 1):
    print("%d\n00:%02d:%02d,000 --> 00:%02d:%02d,800\nRach2 subtitle proof\n"
          % (n, start // 60, start % 60, (start + 4) // 60, (start + 4) % 60))
PY
ffmpeg -nostdin -loglevel error -f lavfi -i testsrc2=size=384x216:rate=24 \
    -f lavfi -i sine=frequency=440 -i "$work/captions.srt" -t 90 \
    -c:v libx264 -preset ultrafast -c:a aac -c:s srt "$work/proof.mkv"
ffmpeg -nostdin -loglevel error -i "$work/proof.mkv" -vf crop=288:216 \
    -map 0 -c:v libx264 -preset ultrafast -c:a copy -c:s copy "$work/proof-4x3.mkv"

printf 'Open VLC from Multimedia, then use Open File to open this clip.\n%s\n' "$work/proof.mkv"
printf 'Confirm the video moves, seek forward and enable the subtitle track.\n'
printf 'Check that the picture stays centered with black borders when resized or maximized.\n'
printf 'Check for Rach2 subtitle proof. Leave the video playing and press Return.\n'
read -r answer

sink=$(pactl get-default-sink)
ffmpeg -nostdin -loglevel error -f pulse -i "$sink.monitor" \
    -t 1 -ac 1 -ar 8000 "$work/playback.wav"
python3 - "$work/playback.wav" <<'PY'
import math
import struct
import sys
import wave

with wave.open(sys.argv[1], "rb") as audio:
    frames = audio.getnframes()
    rate = audio.getframerate()
    samples = struct.unpack("<%dh" % frames, audio.readframes(frames))
angle = 2 * math.pi * 440 / rate
real = sum(value * math.cos(angle * i) for i, value in enumerate(samples))
imag = sum(value * math.sin(angle * i) for i, value in enumerate(samples))
if not samples or 2 * math.hypot(real, imag) < 100 * len(samples):
    sys.exit("vlc-proof: 440 hz tone absent from the session's playback")
print("vlc-proof: playback tone reached the session's sink")
PY

printf 'Quit VLC, reopen it from Multimedia and play the same file again.\n'
printf 'Confirm that it plays, then open the 4:3 clip.\n%s\n' "$work/proof-4x3.mkv"
printf 'Check for a centered picture and black borders in its window, maximized and in full screen.\n'
printf 'Leave full screen with F, quit VLC and type yes here.\n'
read -r answer
[ "$answer" = yes ]
printf 'vlc-proof: video, seek, subtitles and restart observed\n'

# A window that keeps its size here once grew by 120 pixels at each start.
printf 'VLC now opens five times. Each time, move the pointer over the picture,\n'
printf 'check that the bar and its buttons are on the screen, and quit with Ctrl+Q\n'
printf 'without resizing the window.\n'
first=
n=0
while [ "$n" -lt 5 ]; do
    n=$((n + 1))
    vlc "$work/proof.mkv" > /dev/null 2>&1 &
    wait "$!" || :
    size=$(python3 -I "$here/geometry.py" --print) || {
        echo "vlc-proof: VLC saved no size of its window at start $n" >&2
        exit 1
    }
    window=${size% *}
    screen=${size#* }
    printf 'vlc-proof: start %d left the window at %s on a %s screen\n' "$n" "$window" "$screen"
    if [ "${window%x*}" -gt "${screen%x*}" ] || [ "${window#*x}" -gt "${screen#*x}" ]; then
        echo "vlc-proof: the window, $window, is larger than its screen, $screen" >&2
        exit 1
    fi
    [ -n "$first" ] || first=$window
    if [ "$window" != "$first" ]; then
        echo "vlc-proof: the window was $first after the first start and $window after start $n" >&2
        exit 1
    fi
done
printf 'Type yes if the bar and its buttons were on the screen each time.\n'
read -r answer
[ "$answer" = yes ]
printf 'vlc-proof: five starts kept the window at %s\n' "$first"
