#!/bin/sh
# Compare direct and portal captures of the same full-screen Wayland pattern.
# Run within a desktop session, with the portal set to select the test output.
set -eu

if [ "$#" != 2 ]; then
    echo 'usage: desktop.sh rdp-build-directory pattern-program' >&2
    exit 2
fi
bin=$1
pattern=$2
work=
pid=
trap '
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" 2>/dev/null || :
    fi
    [ -z "$work" ] || rm -rf "$work"
' EXIT
trap 'exit 1' HUP INT TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-rdp-scene.XXXXXX")
"$pattern" -f > "$work/pattern.log" 2>&1 &
pid=$!
"$bin/desktop-case" wayland default
"$bin/rdp-portal" memory "$bin/desktop-case"
