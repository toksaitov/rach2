#!/bin/sh
# lenovo.sh [CAMERA]: the holds of the big lock by the screen and by the camera on
# a trial start of the LENOVO, by bkl/calls. Run it as root while the desktop is
# up and a window draws. CAMERA is a part of the camera's name, EasyCamera unless
# given. It needs v4l2-ctl. It plays nothing and draws nothing; the camera's light
# is on for some 15 s. Its last line is `lenovo: result: pass`, or `fail` with why.
calls=/sys/kernel/debug/bkl/calls
name=${1:-EasyCamera} bad= node=
t=$(mktemp -d "${TMPDIR:-/tmp}/lenovo.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
[ -d /run/rach2-checks/bin ] && PATH=/run/rach2-checks/bin:$PATH

# The sums of one kind of call in $t/calls: the ioctls whose type is $1, two hex
# digits, as `calls_n` and `holds_n`, with a line for each that took the lock.
of_type()
{
    calls_n=0 holds_n=0
    while read -r kind number made wall holds rest; do
        case "$kind $number" in
        ioctl\ 0x????"$1"??) calls_n=$((calls_n + made)) holds_n=$((holds_n + holds))
            [ "$holds" -eq 0 ] || echo "lenovo: held: $number: $made calls, $holds holds" ;;
        esac
    done <"$t/calls"
}

[ -w "$calls" ] || { echo "lenovo: result: fail: no $calls"; exit 1; }
dmesg >"$t/before"

echo 0 >"$calls"
sleep 10
cat "$calls" >"$t/calls"
of_type 64
echo "lenovo: screen: 10 s: $calls_n calls on the card, $holds_n holds"
grep '^kthread' "$t/calls" | sed 's/^/lenovo: screen: /'
[ "$calls_n" -gt 0 ] || bad="$bad nothing drew;"
[ "$holds_n" -eq 0 ] || bad="$bad the card's calls took the lock;"

for d in /sys/class/video4linux/*; do
    case "$(cat "$d/name" 2>/dev/null) $(cat "$d/index" 2>/dev/null)" in
    *"$name"*" 0") node=/dev/${d##*/} ;;
    esac
done
if [ -z "$node" ]; then
    bad="$bad no camera named $name;"
else
    # The driver takes the big lock once for a camera, to add its file to /sys.
    v4l2-ctl -d "$node" --stream-mmap=4 --stream-count=5 --stream-to=/dev/null >/dev/null 2>&1
    echo 0 >"$calls"
    v4l2-ctl -d "$node" --stream-mmap=4 --stream-count=300 --stream-to=/dev/null >"$t/stream" 2>&1 &
    stream=$!
    n=0
    while kill -0 $stream 2>/dev/null && [ $n -lt 200 ]; do
        v4l2-ctl -d "$node" --all >/dev/null 2>&1
        n=$((n + 1))
        sleep 0.05
    done
    wait $stream || bad="$bad the stream ended with an error;"
    cat "$calls" >"$t/calls"
    of_type 56
    echo "lenovo: camera: $node: $calls_n calls, $holds_n holds, asked $n times beside the stream"
    tail -c 300 "$t/stream" | tr '\r' '\n' | tail -2 | sed 's/^/lenovo: camera: /'
    [ "$holds_n" -eq 0 ] || bad="$bad the camera's calls took the lock;"
    grep -q dropped "$t/stream" && bad="$bad frames dropped;"
fi

dmesg | grep -v -x -F -f "$t/before" |
    grep -i -e 'BUG\|panic\|lockup\|GPU HANG\|refused\|i915.*error\|uvc.*error\|v4l2.*error' \
        -e 'i915.*\(hangcheck\|wedged\|underrun\|crossed\|no vblank\|timeout\|timed out\)' \
        >"$t/log"
sed 's/^/lenovo: log: /' "$t/log"
[ -s "$t/log" ] && bad="$bad the kernel's log has the lines above;"
[ -z "$bad" ] && echo "lenovo: result: pass" || echo "lenovo: result: fail:$bad"
[ -z "$bad" ]
