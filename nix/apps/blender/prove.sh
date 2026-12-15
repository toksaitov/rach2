#!/bin/sh
# Compare the CPU renders before and after reopening the saved scene.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-blender.XXXXXX")
blender --background --factory-startup --threads 2 --python-exit-code 1 \
    --python "$here/scene.py" -- "$work" > "$work/blender.log" 2>&1 || {
    cat "$work/blender.log" >&2
    exit 1
}
printf 'blender-proof: save, reopen and cpu render passed\n'
