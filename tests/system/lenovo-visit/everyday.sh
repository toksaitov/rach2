#!/usr/bin/env bash
# Run the five ordinary application proofs from a terminal in test's desktop.
# Usage: everyday.sh NEW-LOG-DIRECTORY
# The operator follows each program's prompts. Keep separate results even
# when a program fails. Take the pictures and sound readings in the runbook.

set -uo pipefail
[ "$#" -eq 1 ] || { echo 'usage: everyday.sh NEW-LOG-DIRECTORY' >&2; exit 2; }
[ "$(id -un)" = test ] && [ -n "${WAYLAND_DISPLAY:-}" ] || {
    echo 'visit: start everyday.sh in the development desktop' >&2
    exit 2
}
tree=$(cd "$(dirname "$0")/../../.." && pwd) || exit 1
mkdir "$1" || exit 1
out=$(cd "$1" && pwd) || exit 1
result=0

# proof NAME FILE ARG...: run one original proof and keep its transcript.
proof()
{
    local name=$1 file=$2 status
    shift 2
    printf 'visit: %s: begin\n' "$name"
    sh "$tree/nix/apps/$file" "$@" 2>&1 | tee "$out/$name.log"
    status=$?
    printf '%s\n' "$status" > "$out/$name.status" || status=1
    printf 'visit: %s: status %d\n' "$name" "$status"
    if [ "$status" -ne 0 ]; then result=1; fi
}

proof code vscode/prove.sh
proof vlc vlc/prove.sh
proof office libreoffice/prove.sh
proof slack slack/prove.sh slack
proof telegram slack/prove.sh telegram-desktop
exit "$result"
