#!/bin/sh
# Install GOG Crysis 2.0.0.7 on the data partition and run it through Proton.
set -eu

# Report an error before changing the install or starting the game, in a
# window as well when run --dialog asked for one and a display is there.
die()
{
    echo "crysis: $*" >&2
    if [ -n "$dialog" ] && [ -n "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
        show "$*" || :
    fi
    exit 1
}

# Show an error in GTK's message dialog until the user closes it, for the
# menu's entry, which gives the script no terminal to print on. Debian's
# python3-gi is built for its Python 3.13.
show()
{
    /usr/bin/python3.13 - "$1" <<'EOF'
import sys
import gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk
detail = sys.argv[1][:1].upper() + sys.argv[1][1:] + "."
dialog = Gtk.MessageDialog(
    title="Crysis", message_type=Gtk.MessageType.ERROR,
    buttons=Gtk.ButtonsType.CLOSE, text="Crysis cannot start",
    secondary_text=detail + "\n\nIts manual page, man crysis.sh, says how.")
dialog.run()
EOF
}

# Print the commands and launch options.
usage()
{
    echo 'usage: crysis.sh install SETUP.exe | verify |' \
        'run [--dialog] [--user-state] [--umu] [--32] [--prefix DIR] [ARGUMENT...]'
}

# Make a directory and check that the player can create files in it.
writable_dir()
{
    if mkdir -p -- "$1" 2>/dev/null && [ -w "$1" ] && [ -x "$1" ]; then
        return
    fi
    path=$1
    while [ "$path" != / ] && ! owner=$(stat -Lc %u -- "$path" 2>/dev/null); do
        path=$(dirname -- "$path")
    done
    owner=${owner:-$(stat -Lc %u -- / 2>/dev/null || echo unknown)}
    die "uid $(id -u) cannot write $1 ($path is owned by uid $owner). $2"
}

# Publish a complete private game tree. Link only installed files so old
# game and benchmark logs stay on /data and new ones open in this tree.
prepare_game()
{
    python3 - "$assets/game.sha256" "$base/game" "$game" <<'EOF'
import errno
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

manifest, source, game = map(Path, sys.argv[1:])
try:
    with TemporaryDirectory(prefix=".game-", dir=game.parent) as work:
        tree = Path(work) / "game"
        for line in manifest.read_text().splitlines():
            name = line.split("  ", 1)[1]
            link = tree / name
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(source / name)
        try:
            tree.rename(game)
        except OSError as error:
            if error.errno not in (errno.EEXIST, errno.ENOTEMPTY) or not game.is_dir():
                raise
except OSError as error:
    sys.exit(f"crysis: {error}")
EOF
}

dialog=
action=${1:-}
case "$action" in
    install) [ "$#" -eq 2 ] || { usage >&2; exit 2; } ;;
    verify) [ "$#" -eq 1 ] || { usage >&2; exit 2; } ;;
    run) ;;
    --help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac
shift

base=/data/crysis
route=
user_state=
bin=Bin64
compat=
while [ "$action" = run ] && [ "$#" -gt 0 ]; do
    case "$1" in
        --dialog) dialog=1; shift ;;
        --user-state) user_state=1; shift ;;
        --umu) route=--umu; shift ;;
        --32) bin=Bin32; shift ;;
        --prefix)
            [ "$#" -ge 2 ] || { usage >&2; exit 2; }
            case "$2" in /data/*) compat=$2 ;; *) die "the prefix must be under /data: $2" ;; esac
            shift 2
            ;;
        *) break ;;
    esac
done
if [ "$action" != install ] && [ ! -d "$base/game" ]; then
    die "the game is not installed: its copy goes in $base/game," \
        "which crysis.sh install makes from GOG's installer"
fi
if [ -n "$user_state" ]; then
    awk '$2 == "/data" && $3 ~ /^ext[234]$/ { ok = 1 }
         END { exit !ok }' /proc/mounts || die '/data must be a mount of ext2, ext3 or ext4'
else
    awk '$2 == "/data" && $3 ~ /^ext[234]$/ && $4 ~ /(^|,)rw(,|$)/ { ok = 1 }
         END { exit !ok }' /proc/mounts || die '/data must be a writable mount of ext2, ext3 or ext4'
fi
assets=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
[ -r "$assets/game.sha256" ] || assets=/usr/share/rach2/crysis
[ -r "$assets/game.sha256" ] || die 'missing game.sha256'

if [ "$action" = install ]; then
    setup=$(CDPATH='' cd -- "$(dirname -- "$1")" && pwd)/$(basename -- "$1")
    [ "$(basename -- "$setup")" = 'setup_crysis_2.0.0.7_(84418).exe' ] ||
        die 'use the GOG 2.0.0.7 installer'
    echo 'crysis: checking the three installer files'
    (cd -- "$(dirname -- "$setup")" && sha256sum -c "$assets/crysis-installers.sha256")
    (umask 022 && mkdir -p "$base")
    [ "$(CDPATH='' cd -- "$base" && pwd -P)" = "$base" ] || die 'the install directory is a symbolic link'
    [ ! -e "$base/game" ] && [ ! -L "$base/game" ] || die 'game already exists; use verify'
    work=
    locked=
    trap '[ -z "$work" ] || rm -rf -- "$work"; [ -z "$locked" ] || rmdir "$base/.install-lock"' EXIT
    trap 'exit 1' HUP INT TERM
    mkdir "$base/.install-lock" || die 'another installation holds .install-lock'
    locked=1
    work=$(mktemp -d "$base/.install.XXXXXX")
    echo 'crysis: unpacking the installer'
    innoextract --silent --exclude-temp --output-dir "$work/unpacked" "$setup"
    mkdir "$work/game"
    while IFS= read -r line; do
        file=${line#*  }
        file=${file#./}
        source=$work/unpacked/$file
        if [ "$file" = Game/Localized/Default.lng ]; then
            source=$work/unpacked/__support/app/$file
        fi
        mkdir -p -- "$work/game/$(dirname -- "$file")"
        mv -- "$source" "$work/game/$file"
    done < "$assets/game.sha256"
    echo 'crysis: checking the unpacked game'
    (cd "$work/game" && sha256sum --quiet -c "$assets/game.sha256")
    chmod -R a+rX,go-w "$work/game"
    [ ! -e "$base/game" ] && [ ! -L "$base/game" ] || die 'game appeared during installation'
    mv -T -- "$work/game" "$base/game"
    sync
    echo 'crysis: result: installed, all 2358 files match'
    exit 0
fi

if [ "$action" = verify ]; then
    (cd "$base/game" && sha256sum --quiet -c "$assets/game.sha256")
    echo 'crysis: result: all 2358 files match'
    exit 0
fi

game=$base/game
program=$bin/Crysis.exe
[ -r "$game/$program" ] || die "cannot read $game/$program. Check the installation and its permissions"
state=$base
cache=$base/cache
help='Run crysis.sh run --user-state to use directories in your account'
if [ -n "$user_state" ]; then
    case "${HOME:-}" in /*) ;; *) die 'set HOME to your home directory' ;; esac
    case "${XDG_DATA_HOME:-}" in /*) ;; *) XDG_DATA_HOME=$HOME/.local/share ;; esac
    case "${XDG_CACHE_HOME:-}" in /*) ;; *) XDG_CACHE_HOME=$HOME/.cache ;; esac
    export XDG_DATA_HOME XDG_CACHE_HOME
    umask 077
    state=$XDG_DATA_HOME/rach2/crysis
    cache=$XDG_CACHE_HOME/rach2/crysis
    game=$state/game
    help='Fix the permissions or set XDG_DATA_HOME and XDG_CACHE_HOME to writable directories'
fi
saves=$state/saves
compat=${compat:-$state/compat}
MESA_SHADER_CACHE_DIR=$cache/mesa
MESA_SHADER_CACHE_DISABLE=false
PROTON_LOG_DIR=$state/logs
STEAM_COMPAT_CLIENT_INSTALL_PATH=$state/steam
export MESA_SHADER_CACHE_DIR MESA_SHADER_CACHE_DISABLE PROTON_LOG_DIR
export STEAM_COMPAT_CLIENT_INSTALL_PATH
for dir in "$saves" "$MESA_SHADER_CACHE_DIR" "$PROTON_LOG_DIR" "$compat" \
    "$STEAM_COMPAT_CLIENT_INSTALL_PATH"; do
    writable_dir "$dir" "$help"
done
if [ -e "$compat/pfx" ] || [ -L "$compat/pfx" ]; then
    writable_dir "$compat/pfx" "$help"
fi
if [ -n "$user_state" ]; then
    writable_dir "$state" "$help"
    [ ! -L "$game" ] || die "$game is a symbolic link. Choose another XDG_DATA_HOME"
    [ -d "$game" ] || prepare_game || die "cannot prepare $game. $help"
fi
writable_dir "$game" "$help"
writable_dir "$game/$bin" "$help"
[ -r "$game/$program" ] || die "cannot read $game/$program. Check the installation and its permissions"
if [ -n "$route" ]; then
    # umu maps drive S: to the directory above the install path, which is
    # the program's own by default; from S:\ the game finds no language.
    STEAM_COMPAT_INSTALL_PATH=$game
    if [ -n "$user_state" ]; then
        PRESSURE_VESSEL_FILESYSTEMS_RO=$base/game${PRESSURE_VESSEL_FILESYSTEMS_RO:+:$PRESSURE_VESSEL_FILESYSTEMS_RO}
        shares=$state:$cache:$compat
        export PRESSURE_VESSEL_FILESYSTEMS_RO
    else
        shares=/data
    fi
    PRESSURE_VESSEL_FILESYSTEMS_RW=$shares${PRESSURE_VESSEL_FILESYSTEMS_RW:+:$PRESSURE_VESSEL_FILESYSTEMS_RW}
    export STEAM_COMPAT_INSTALL_PATH PRESSURE_VESSEL_FILESYSTEMS_RW
fi
cd "$game/$bin" || die "cannot enter $game/$bin. Check its permissions"
saves_win=$(printf '%s' "$saves" | tr '/' '\134')
set -- --id 17300 --prefix "$compat" "$PWD/Crysis.exe" -dx9 -userpath "Z:$saves_win" "$@"
[ -z "$dialog" ] || set -- --prefix-progress Crysis "$@"
exec rach2-game ${route:+"$route"} "$@"
