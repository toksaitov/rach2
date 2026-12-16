#!/bin/sh
# Compare a full-screen reference on a private headless labwc with its capture.
# Usage: headless-session.sh RENDER-NODE CAPTURE-BIN-DIRECTORY NEW-LOG-DIRECTORY
# The capture directory is the bin directory of #6074's GNU archive.

set -eu
[ "$#" -eq 3 ] || exit 2
node=$1
bin=$(cd "$2" && pwd)
mkdir "$3"
out=$(cd "$3" && pwd)
work=
compositor=
pattern=
# clean: stop only this session's children and remove the private runtime.
clean()
{
    trap - EXIT HUP INT TERM
    for child in "$pattern" "$compositor"; do
        [ -n "$child" ] || continue
        kill "$child" 2>/dev/null || :
        wait "$child" 2>/dev/null || :
    done
    [ -z "$work" ] || rm -rf "$work"
}
trap clean EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-headless.XXXXXX")
mkdir "$work/config"
unset DISPLAY WAYLAND_DISPLAY
export PATH="$bin:$PATH" XDG_RUNTIME_DIR="$work"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_LIBINPUT_NO_DEVICES=1
export LABWC_UPDATE_ACTIVATION_ENV=0
if [ "$node" = software ]; then
    export WLR_RENDERER=pixman
else
    export WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE="$node"
fi
labwc --debug --config-dir "$work/config" > "$out/compositor.log" 2>&1 &
compositor=$!
until [ -S "$work/wayland-0" ]; do
    kill -0 "$compositor" 2>/dev/null || {
        cat "$out/compositor.log" >&2
        exit 1
    }
    sleep 1
done
export WAYLAND_DISPLAY=wayland-0
wlr-randr --output HEADLESS-1 --custom-mode 1366x768
"$bin/pattern" -f > "$out/pattern.log" 2>&1 &
pattern=$!
status=0
"$bin/desktop-case" wayland default > "$out/readback.log" 2>&1 || status=$?
cat "$out/readback.log"
[ "$status" -eq 0 ] || exit "$status"
grep -qx 'pattern: drawing 1366x768 fullscreen' "$out/pattern.log"
if [ "$node" != software ]; then
    grep -i 'GL renderer.*Intel' "$out/compositor.log"
fi
