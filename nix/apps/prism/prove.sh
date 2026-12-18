#!/bin/sh
# Start the demo with fresh data, or run Prism from the AppImage's FUSE mount.
set -eu
work=
launcher=
mount=
cleanup()
{
    if [ -n "$launcher" ]; then
        kill "$launcher" 2>/dev/null || :
        wait "$launcher" 2>/dev/null || :
    fi
    if [ -z "$mount" ] && [ -n "$work" ] && [ -s "$work/mount" ]; then
        read -r mount < "$work/mount" || mount=
    fi
    if [ -n "$mount" ] && mountpoint -q "$mount"; then
        fusermount3 -uz "$mount" 2>/dev/null || fusermount -uz "$mount" 2>/dev/null || :
        if mountpoint -q "$mount"; then
            printf 'prism-proof: cannot unmount %s; keeping %s\n' "$mount" "$work" >&2
            exit 1
        fi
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
            'Add a vanilla 26.1.2 instance. In Edit, Settings, Java, select the Temurin 25 executable.' \
            'Choose Launch Demo beside Launch. Decline the offer to add an account and enter a player name.' \
            'Enter the world, move, change a block, and save and quit.' \
            'Reopen the demo world with the same name, verify the block, then save and quit again.' \
            'Close Minecraft, then close Prism Launcher.'
        wait "$launcher"
        launcher=
        test -n "$(find "$work/instances" -name level.dat -type f -size +0c -print -quit)"
        stats=$(find "$work/instances" -path '*/saves/Demo_World/players/stats/*.json' -type f -print -quit)
        grep -Eq '"minecraft:walk_one_cm":[[:space:]]*[1-9]' "$stats"
        grep -q '"minecraft:mined"' "$stats"
        grep -Eq '"minecraft:leave_game":[[:space:]]*([2-9]|[1-9][0-9]+)[[:space:],}]' "$stats"
        printf 'prism-proof: moved, mined and saved the demo world twice\n'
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
        case $(findmnt -n -o FSTYPE --mountpoint "$mount") in
            fuse.*) test -x "$mount/AppRun" ;;
            *) exit 1 ;;
        esac
        # The runtime serves the mount from a process of its own that runs the
        # launcher's image. It unmounts only once it finds the launcher gone,
        # after the launcher's wait has returned, and then ends.
        image=$(readlink "/proc/$launcher/exe")
        servers=
        for p in /proc/[0-9]*; do
            pid=${p#/proc/}
            if [ "$pid" != "$launcher" ] && [ "$(readlink "$p/exe" 2>/dev/null)" = "$image" ]; then
                servers="$servers $pid"
            fi
        done
        if [ -z "$servers" ]; then
            printf 'prism-proof: no process of %s serves the mount at %s\n' "$image" "$mount" >&2
            exit 1
        fi
        kill "$launcher"
        wait "$launcher" || :
        launcher=
        for pid in $servers; do
            while kill -0 "$pid" 2>/dev/null; do
                sleep 1
            done
        done
        if mountpoint -q "$mount"; then
            printf 'prism-proof: appimage mount remained at %s\n' "$mount" >&2
            exit 1
        fi
        prism-appimage --version
        printf 'prism-proof: mounted, unmounted and ran the appimage\n'
        ;;
    *) printf 'usage: %s [demo|appimage]\n' "$0" >&2; exit 2 ;;
esac
