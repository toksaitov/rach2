#!/bin/sh
#
# try.sh: try rdp-measure on servers whose delay is known to be small.
#
# `sample` measures FreeRDP's sample server, which draws a picture beside
# the pointer, four times: directly; behind a line of 60 ms, which must add
# 60 ms to the median; and while the server is stopped for 700 ms, which
# must show as one answer that late. `desktop` runs each of the other
# workloads on a small desktop, a terminal, a browser and a video player on
# a virtual screen, that FreeRDP's shadow server shows.
#
# Both run in network and mount namespaces of their own, with no port open to
# anyone else, and need Linux, Nix and user namespaces. The figures go to
# standard output, and the values and pictures to OUT.
#
# Usage: try.sh sample|desktop OUT [WORKLOAD ...]
#
set -eu

case ${1-} in
sample | desktop) ;;
*)
    echo "usage: try.sh sample|desktop OUT [WORKLOAD ...]" >&2
    exit 2
    ;;
esac
[ $# -ge 2 ] || {
    echo "usage: try.sh sample|desktop OUT [WORKLOAD ...]" >&2
    exit 2
}
HERE=$(cd "$(dirname "$0")" && pwd)

if [ -z "${RDP_TRY-}" ]; then
    mkdir -p "$2"
    OUT=$(cd "$2" && pwd)
    nix-build "$HERE" -o "$OUT/client" > /dev/null
    nix-build "$HERE" -A desktop -o "$OUT/desktop" > /dev/null
    mode=$1
    shift 2
    RDP_TRY=1 exec unshare -cnm --keep-caps --kill-child -pf --mount-proc \
        sh "$HERE/try.sh" "$mode" "$OUT" "$@"
fi

MODE=$1
OUT=$2
shift 2
PATH=$OUT/client/bin:$OUT/desktop/bin:$PATH
WORK=$OUT/work
SERVER=
WINDOW=
FRAMES=
export WLOG_LEVEL=OFF

# This shell is process 1 of its own process namespace, so every process it
# started ends with it.
trap 'rm -rf "$WORK"' EXIT
trap 'exit 130' HUP INT TERM
rm -rf "$WORK"
mkdir -p "$WORK/home"
ip link set lo up
winpr-makecert -rdp -silent -y 1 -path "$WORK" -n try > /dev/null

# listening PORT: wait until a server listens there.
listening() {
    i=0
    until ss -ltn "sport = :$1" | grep -q LISTEN; do
        i=$((i + 1))
        [ $i -lt 200 ] || {
            echo "try: server: not listening after 20 s" >&2
            exit 1
        }
        sleep 0.1
    done
}

# measure HOST OPTION... : run rdp-measure on the server at HOST.
measure() {
    host=$1
    shift
    rdp-measure -o "$OUT" "$@" -- "/v:$host:3389" /u:try /p:try /cert:ignore \
        /sec:tls /size:1366x768 -multitransport $FRAMES
}

try_sample() {
    sfreerdp-server "--cert=$WORK/try.crt" "--key=$WORK/try.key" --port=3389 \
        > "$OUT/server.log" 2>&1 &
    SERVER=$!
    listening 3389
    # The picture must fit right of and below the pointer.
    echo "try: sample: direct"
    measure 127.0.0.1 -n 100 -q 100 -r 0,0,700,500 point
    echo "try: sample: behind 60 ms"
    sh "$HERE/line.sh" -d 60 rdp-measure -n 100 -q 200 -r 0,0,700,500 point -- \
        /v:10.92.0.1:3389 /u:try /p:try /cert:ignore /sec:tls -multitransport
    echo "try: sample: behind 60 ms, relayed"
    TMPDIR=$WORK sh "$HERE/line.sh" -d 60 -t 127.0.0.1:3389 \
        rdp-measure -n 100 -q 200 -r 0,0,700,500 point -- \
        /v:10.92.0.1:3389 /u:try /p:try /cert:ignore /sec:tls -multitransport
    echo "try: sample: stopped for 700 ms"
    (
        sleep 2
        kill -STOP "$SERVER"
        sleep 0.7
        kill -CONT "$SERVER"
    ) &
    measure 127.0.0.1 -n 40 -q 100 -r 0,0,700,500 point
}

# window COMMAND...: show one program on the virtual screen in place of the
# last one, and give it time to draw.
window() {
    [ -z "$WINDOW" ] || kill "$WINDOW" 2> /dev/null || true
    "$@" > "$OUT/window.log" 2>&1 &
    WINDOW=$!
    sleep 4
}

# browser FRAGMENT X,Y W,H: show page.html in a window of its own.
browser() {
    window chromium --no-sandbox --disable-gpu --no-first-run --user-data-dir="$WORK/home/web" \
        --window-position="$2" --window-size="$3" "--app=file://$HERE/page.html#$1"
}

try_desktop() {
    HOME=$WORK/home
    DISPLAY=:7
    export HOME DISPLAY
    mount -t tmpfs tmpfs /tmp
    mkdir -m 1777 /tmp/.X11-unix
    Xvfb :7 -screen 0 1366x768x24 -nolisten tcp > "$OUT/screen.log" 2>&1 &
    until [ -S /tmp/.X11-unix/X7 ]; do sleep 0.1; done
    openbox > "$OUT/openbox.log" 2>&1 &
    freerdp-shadow-cli /port:3389 /codec:h264:rate-control:cqp -auth -sec-nla > "$OUT/server.log" 2>&1 &
    listening 3389
    # FreeRDP 3.34.0's shadow server ends every frame as number 0, so that an
    # acknowledgement never matches and it stops after 8 frames. Without them
    # it sends on.
    FRAMES=/gfx:AVC444,frame-ack:off
    for work in "$@"; do
        echo "try: desktop: $work"
        case $work in
        type)
            # The cursor is hidden, since its blinking is no answer.
            window xterm -geometry 100x30+40+40 -fa monospace -fs 11 \
                -e sh -c "printf '\\033[?25l'; cat > /dev/null"
            measure 127.0.0.1 -n 100 -q 200 type
            ;;
        scroll)
            browser scroll 0,0 1366,768
            measure 127.0.0.1 -n 10 scroll
            ;;
        drag)
            browser drag 40,200 460,260
            measure 127.0.0.1 -n 10 -g 240,199 drag
            ;;
        video)
            [ -f "$OUT/clip.mp4" ] || rdp-clip 60 | ffmpeg -v error -i - -c:v libx264 \
                -pix_fmt yuv420p -b:v 4M "$OUT/clip.mp4"
            # First at a fifth of its speed, 6 frames a second, which this
            # server can send: every one of them must be counted.
            for speed in 0.2 1; do
                echo "try: desktop: video: $speed of its speed"
                window mpv --no-config --vo=x11 --no-border --loop --no-osc "--speed=$speed" \
                    --geometry=1280x720+43+24 "$OUT/clip.mp4"
                measure 127.0.0.1 -t 20 video
            done
            ;;
        *)
            echo "try: desktop: no such workload: $work" >&2
            exit 2
            ;;
        esac
    done
}

if [ "$MODE" = sample ]; then
    try_sample
else
    [ $# -gt 0 ] || set -- type scroll drag video
    try_desktop "$@"
fi
