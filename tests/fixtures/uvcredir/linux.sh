#!/bin/sh
# linux.sh: prove the emulated camera under Linux's uvcvideo, in the Debian
# reference guest of tests/graphics/debian-ref.
#
#   linux.sh [-b] OUT
#
# It starts uvcredir.py with the error bit on the frame of counter 10 (and
# with -b, the camera's bulk endpoint), boots the guest with the camera
# attached by `debian-ref.sh run -u`, runs linux-guest.sh there and stops
# the server. OUT receives server.log, the server's events; guest.log, the
# guest's output with frames.py's judgement of each stream; and record, the
# guest machine's record. It exits 0 when every stream passes.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
bad=10

die()
{
    echo "uvcredir: $*" >&2
    exit 1
}

mode=
if [ "${1:-}" = -b ]; then
    mode=-b
    shift
fi
[ $# -eq 1 ] || {
    echo "usage: linux.sh [-b] OUT" >&2
    exit 2
}
out=$1
mkdir -p "$out"

work='' server=''
trap 'if [ -n "$server" ]; then kill "$server" 2>/dev/null || true; wait "$server" 2>/dev/null || true; fi; [ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "${TMPDIR:-$tree/build/tmp}"
work=$(mktemp -d "${TMPDIR:-$tree/build/tmp}/rach2-uvcredir.XXXXXX")

# shellcheck disable=SC2086 # mode is a word or none
python3 "$here/uvcredir.py" $mode -e "$bad" "$work/camera.sock" < /dev/null > "$out/server.log" 2>&1 &
server=$!
tries=0
until [ -S "$work/camera.sock" ]; do
    kill -0 "$server" 2>/dev/null || die "the server ended: $(cat "$out/server.log")"
    tries=$((tries + 1))
    [ "$tries" -lt 100 ] || die "the server did not listen in 10 s"
    sleep 0.1
done

status=0
sh "$tree/tests/graphics/debian-ref/debian-ref.sh" run -l -c 2 -m 2048 -u "$work/camera.sock" \
    -r "$out/record" -i "$here/frames.py" -i "$here/linux-guest.sh" \
    "sh /tmp/linux-guest.sh $bad" > "$out/guest.log" 2>&1 || status=$?
kill "$server" 2>/dev/null || true
wait "$server" 2>/dev/null || true
server=
grep -a -E '^uvc: (.*: stream: (result|bad frame|failed)|failed|result)' "$out/guest.log" || true
echo "uvcredir: result: $([ "$status" -eq 0 ] && echo pass || echo "fail ($status)"); see $out"
exit "$status"
