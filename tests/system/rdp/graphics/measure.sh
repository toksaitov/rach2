#!/bin/sh
# Run the 1366x768 desktop capture and encoder comparisons inside the session.
set -eu

if [ "$#" != 3 ]; then
    echo 'usage: measure.sh rdp-build-directory pattern-program results-directory' >&2
    exit 2
fi
bin=$1
pattern=$2
out=$3
frames=${RDP_MEASURE_FRAMES:-120}
pid=
trap '
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" 2>/dev/null || :
    fi
' EXIT
trap 'exit 1' HUP INT TERM

# The encoders say only that a path is refused; each row's log has the cause.
export EGL_LOG_LEVEL=debug LIBVA_MESSAGING_LEVEL=2 MESA_DEBUG=1

mkdir "$out"
"$pattern" -f -m >"$out/pattern.log" 2>&1 &
pid=$!

# Capture both sources against the whole moving reference before timing.
"$bin/desktop-case" wayland default >"$out/direct.log" 2>&1
"$bin/rdp-portal" memory "$bin/desktop-case" >"$out/pipewire.log" 2>&1

# Record counters before and after each row; debugfs reads require permission.
gpu()
{
    for path in /sys/class/drm/card*/power/rc6_residency_ms /sys/kernel/debug/dri/*/i915_engine_info; do
        if [ -r "$path" ]; then
            printf '%s\n' "$path"
            cat "$path"
        fi
    done
}

row()
{
    name=$1
    shift
    printf 'rdp-graphics: measure: %s\n' "$name"
    gpu >"$out/$name.gpu-before"
    if "$@" "$out/$name.h264" >"$out/$name.csv" 2>"$out/$name.log"; then
        printf 'rdp-graphics: %s: complete\n' "$name"
    else
        rc=$?
        printf 'rdp-graphics: %s: failed (status %s)\n' "$name" "$rc" >&2
        cat "$out/$name.log" >&2
        failed=1
    fi
    gpu >"$out/$name.gpu-after"
}

failed=0
for fps in 30 60; do
    row "prime-420-$fps" "$bin/rdp-portal" y-tiled "$bin/rdp-encodebench" vaapi-prime 420 "$fps" "$frames"
    for codec in 420 444v2; do
        row "egl-$codec-$fps" "$bin/rdp-portal" y-tiled "$bin/rdp-encodebench" vaapi-egl "$codec" "$fps" "$frames"
        row "upload-$codec-$fps" "$bin/rdp-portal" y-tiled "$bin/rdp-encodebench" vaapi-upload "$codec" "$fps" "$frames"
        row "software-$codec-$fps" "$bin/rdp-encodebench" wayland default software "$codec" "$fps" "$frames"
    done
done
row fallback-420-30 env RDP_RENDER_NODE=/dev/null/rdp-unavailable \
    "$bin/rdp-encodebench" wayland default auto 420 30 "$frames"
grep -q ',software,memory,' "$out/fallback-420-30.csv" || failed=1
exit "$failed"
