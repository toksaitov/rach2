#!/bin/sh
# Start the demo with fresh data, or run Prism from the AppImage's FUSE mount.
set -eu
work=
launcher=
cleanup()
{
    if [ -n "$launcher" ]; then
        kill "$launcher" 2>/dev/null || :
        wait "$launcher" 2>/dev/null || :
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-prism.XXXXXX")
case ${1:-demo} in
    demo)
        prismlauncher --dir "$work" &
        launcher=$!
        printf '%s\n' 'Finish Quick Setup with the account list empty and accept the temporary-folder notice.' \
            'Add a vanilla 26.1.2 instance and select the Temurin 25 java executable.' \
            'Launch with no account, choose the demo and enter a player name.' \
            'Enter the world, move, change a block, and save and quit.' \
            'Launch the same instance in demo mode with the same name and verify the block.' \
            'Close Minecraft, then close Prism Launcher.'
        wait "$launcher"
        launcher=
        test -n "$(find "$work/instances" -name level.dat -type f -size +0c -print -quit)"
        printf 'prism-proof: found the saved demo world\n'
        ;;
    appimage)
        export TMPDIR=$work
        : > "$work/mount"
        prism-appimage --appimage-mount > "$work/mount" &
        launcher=$!
        until read -r mount < "$work/mount" && [ -n "$mount" ]; do
            kill -0 "$launcher" 2>/dev/null || exit 1
            sleep 1
        done
        mountpoint -q "$mount"
        test -x "$mount/AppRun"
        kill "$launcher"
        wait "$launcher" || :
        launcher=
        ! mountpoint -q "$mount"
        prism-appimage --dir "$work/data"
        printf 'prism-proof: mounted, unmounted and started the appimage\n'
        ;;
    *) printf 'usage: %s [demo|appimage]\n' "$0" >&2; exit 2 ;;
esac
