#!/bin/sh
# Hang the GPU's video ring while an encoder codes the desktop, and check
# that the driver resets the ring and the encoder codes on after it.
set -eu

if [ "$#" -lt 3 ] || [ "$#" -gt 7 ]; then
    echo 'usage: reset.sh rdp-build-directory pattern-program results-directory [encoder [420|444v2 [fps [frames]]]]' >&2
    exit 2
fi
bin=$1
pattern=$2
out=$3
encoder=${4:-vaapi-egl}
codec=${5:-420}
fps=${6:-30}
frames=${7:-300}
pattern_pid=
bench_pid=

# Stop the encoder and the pattern that are still running.
stop()
{
    for child in $bench_pid $pattern_pid; do
        kill "$child" 2>/dev/null || :
        wait "$child" 2>/dev/null || :
    done
}
trap stop EXIT
trap 'exit 1' HUP INT TERM

export EGL_LOG_LEVEL=debug LIBVA_MESSAGING_LEVEL=2 MESA_DEBUG=1

# The engines' reset counts and requests; debugfs may need root.
gpu()
{
    for path in /sys/kernel/debug/dri/*/i915_engine_info; do
        if [ -r "$path" ]; then
            printf '%s\n' "$path"
            cat "$path"
        fi
    done
}

# vcs0's reset count in a snapshot, or "unread".
resets()
{
    awk '/^vcs0$/ { v = 1; next } /^[a-z]+[0-9]+$/ { v = 0 } v && /Reset count:/ { print $3; n = 1; exit }
         END { if (!n) print "unread" }' "$1"
}

# Set count to the pictures coded so far, the CSV's lines after its header,
# and end the test when they cannot be counted.
coded()
{
    count=0
    if [ -f "$out/reset.csv" ]; then
        count=$(awk 'END { print (NR > 0 ? NR - 1 : 0) }' "$out/reset.csv") || count=
    fi
    case $count in
    '' | *[!0-9]*)
        echo "rdp-graphics: reset: fail: $out/reset.csv: no count of pictures: '$count'" >&2
        exit 1
        ;;
    esac
}

mkdir "$out"
"$pattern" -f -m >"$out/pattern.log" 2>&1 &
pattern_pid=$!
gpu >"$out/reset.gpu-before"
if [ "$encoder" = software ]; then
    set -- "$bin/rdp-encodebench" wayland default
else
    set -- "$bin/rdp-portal" y-tiled "$bin/rdp-encodebench"
fi
"$@" "$encoder" "$codec" "$fps" "$frames" "$out/reset.h264" >"$out/reset.csv" 2>"$out/reset.log" &
bench_pid=$!

# Hang the ring once a second of pictures is coded, at most 30 s from now,
# and only while the encoder still runs: a hang with no encoder proves nothing.
i=0
while coded && [ "$count" -lt "$fps" ] && [ "$i" -lt 150 ] && kill -0 "$bench_pid" 2>/dev/null; do
    sleep 0.2
    i=$((i + 1))
done
coded
before=$count
hang=skipped
if [ "$before" -ge "$fps" ] && kill -0 "$bench_pid" 2>/dev/null; then
    hang=0
    "$bin/ring-hang" -e bsd >"$out/hang.log" 2>&1 || hang=$?
    cat "$out/hang.log"
fi
coded
reset_end=$count
bench=0
wait "$bench_pid" || bench=$?
bench_pid=
gpu >"$out/reset.gpu-after"

coded
total=$count
idr=$(awk -F, -v from="$before" 'NR > 1 && NR - 1 > from && $13 == 1 { print $1; exit }' "$out/reset.csv")
slowest=$(awk -F, 'NR > 1 && $8 > m { m = $8 } END { printf "%.1f", m / 1000 }' "$out/reset.csv")
failed=$(grep ': frame [0-9]*: ' "$out/reset.log" | grep -vc ': recovered, ' || :)
# The last line about a failed picture says that the encoder recovered.
recovered=yes
last=$(grep ': frame [0-9]*: ' "$out/reset.log" | tail -n 1 || :)
case $last in
'' | *': recovered, '*) ;;
*) recovered=no ;;
esac
# A picture that failed is made good by an IDR; with none failed none is due.
result=pass
if [ "$hang" != 0 ] || [ "$bench" != 0 ] || [ "$total" -le "$reset_end" ] ||
    [ "$recovered" != yes ] || { [ "$failed" != 0 ] && [ -z "$idr" ]; }; then
    result=fail
fi
printf 'rdp-graphics: reset: %s: ring-hang status %s, %s status %s, pictures %s before the hang and %s after the reset, of %s; first IDR after the hang: %s; slowest picture %s ms; failed pictures %s, the last recovered: %s; vcs0 resets %s, then %s\n' \
    "$result" "$hang" "$encoder" "$bench" "$before" "$((total - reset_end))" "$total" \
    "${idr:-none}" "$slowest" "$failed" "$recovered" "$(resets "$out/reset.gpu-before")" "$(resets "$out/reset.gpu-after")"
[ "$result" = pass ]
