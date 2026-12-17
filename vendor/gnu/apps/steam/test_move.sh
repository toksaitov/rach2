#!/bin/sh
# test_move.sh: cases of rach2-steam's move of a Steam directory to the data
# partition, cut short or with a file changed while it goes on.
#
#   ended     a start after a cut before the source's rename ends the move
#   saved     it keeps both trees when a file of the source was changed to
#             another of the same size and time
#   renamed   a start after a cut behind the rename keeps both trees when such
#             a file of the copy was changed
#   rest      it removes what a removal that was cut left of the source
#   copying   a move whose source gets such a file before the copy is compared
#             is refused, and the next start moves it with that file
#   late      a source that is written to after the comparison stays
#
# Usage: sh vendor/gnu/apps/steam/test_move.sh [SCRIPT]
#
# SCRIPT is the rach2-steam to judge, by default the one beside this file. It
# runs as the caller in a user and a mount namespace, with a tmpfs for its data
# partition, its paths moved to a scratch directory and its checks of the
# mount's type and owner left out. Each case prints `test_move: CASE: pass` or
# its failure, and the status is 1 after any.

if [ -z "${MOVE_SCRATCH:-}" ]; then
    script=${1:-$(dirname "$0")/rach2-steam}
    mkdir -p "${TMPDIR:-build/tmp}" || exit 1
    w=$(mktemp -d "$(cd "${TMPDIR:-build/tmp}" && pwd)/steam-move.XXXXXX") || exit 1
    trap 'rm -rf "$w"' EXIT
    trap 'exit 1' HUP INT TERM
    mkdir "$w/data" "$w/bin" || exit 1
    sed -e "s|^VOLUME=.*|VOLUME=$w/data|" -e "s|/proc/mounts|$w/mounts|" \
        -e "s|/usr/bin/steam|$w/bin/steam|" -e 's/^protected$/:/' "$script" > "$w/rach2-steam" &&
        echo "data $w/data ext2 rw 0 0" > "$w/mounts" || exit 1
    # shellcheck disable=SC2016 # the shell in the namespace expands it
    MOVE_SCRATCH=$w unshare -rm sh -c 'mount -t tmpfs data "$MOVE_SCRATCH/data" &&
        exec unshare -U --map-user="$1" --map-group="$2" sh "$3"' sh "$(id -u)" "$(id -g)" "$0"
    exit
fi

w=$MOVE_SCRATCH
PATH=$w/bin:$PATH
HOME=$w/home
XDG_DATA_HOME=$HOME/share
RACH2_STEAM_RESERVE_MIB=0
export PATH HOME XDG_DATA_HOME RACH2_STEAM_RESERVE_MIB
lib=$w/data/steam/$(id -un)
from=$XDG_DATA_HOME/Steam
to=$lib/Steam
status=0

echo '#!/bin/sh' > "$w/bin/steam"
# The move calls sync five times: once the source is copied, once the copy is
# marked, before and after the source's rename, and after its removal. At the
# call whose number is in $w/cut the script is killed, and at the one in
# $w/change the source's save is written anew.
cat > "$w/bin/sync" <<EOF2
#!/bin/sh
n=\$((\$(cat $w/calls) + 1))
echo \$n > $w/calls
[ "\$n" != "\$(cat $w/change)" ] || sh $w/write
[ "\$n" != "\$(cat $w/cut)" ] || kill -9 \$PPID
EOF2
chmod +x "$w/bin/steam" "$w/bin/sync"

# save FILE TEXT: write TEXT to FILE, with the time every save here has.
save()
{
    echo "$2" > "$1" && touch -d '2026-12-01 12:00:00' "$1"
}

# start [CUT [CHANGE]]: run rach2-steam, its output to $w/log.
start()
{
    echo 0 > "$w/calls"
    echo "${1:-0}" > "$w/cut"
    echo "${2:-0}" > "$w/change"
    sh "$w/rach2-steam" > "$w/log" 2>&1
}

# begin: make the Steam directory in the home, with nothing on the partition.
begin()
{
    why=
    rm -rf "$HOME" "$w/data/steam"
    mkdir -p "$from/ubuntu12_32" "$from/userdata/a b" "$lib"
    echo client > "$from/ubuntu12_32/steamui.so"
    ln -s ubuntu12_32 "$from/bin"
    save "$from/userdata/a b/save" first
}

# holds FILE TEXT: note a failure unless FILE holds TEXT.
holds()
{
    [ "$(cat "$1" 2> /dev/null)" = "$2" ] || why="${why:+$why; }${1#"$w"/} does not hold '$2'"
}

# moved TEXT: note a failure unless the move has ended, with TEXT in the save.
moved()
{
    holds "$to/userdata/a b/save" "$1"
    holds "$to/bin/steamui.so" client
    [ -L "$from" ] || why="${why:+$why; }the home has no link"
    [ -z "$(find "$XDG_DATA_HOME" "$lib" -name '.Steam.*')" ] || why="${why:+$why; }the move left files"
}

# verdict CASE: print the case's outcome.
verdict()
{
    if [ -z "$why" ]; then
        echo "test_move: $1: pass"
    else
        echo "test_move: $1: failed: $why; $(tail -n 1 "$w/log")"
        status=1
    fi
}

# cut N: begin a move and kill it at its call N of sync.
cut()
{
    begin
    ! start "$1" 2> /dev/null || why='the move was not cut'
    holds "$to/userdata/a b/save" first
}

cut 3
start || why='the next start failed'
moved first
verdict ended

cut 3
save "$from/userdata/a b/save" other
! start || why='the next start did not refuse'
holds "$from/userdata/a b/save" other
holds "$to/userdata/a b/save" first
verdict saved

cut 4
save "$to/userdata/a b/save" other
! start || why='the next start did not refuse'
holds "$(echo "$XDG_DATA_HOME"/.Steam.moved.*)/userdata/a b/save" first
holds "$to/userdata/a b/save" other
verdict renamed

cut 4
rm -r "$XDG_DATA_HOME"/.Steam.moved.*/ubuntu12_32
start || why='the next start failed'
moved first
verdict rest

begin
echo "echo other > '$from/userdata/a b/save'; touch -d '2026-12-01 12:00:00' '$from/userdata/a b/save'" > "$w/write"
! start 0 1 || why='the move was not refused'
holds "$from/userdata/a b/save" other
[ ! -e "$to" ] || why="${why:+$why; }the copy stayed"
[ -n "$why" ] || start || why='the next start failed'
[ -n "$why" ] || moved other
verdict copying

begin
echo "echo other > '$from/userdata/a b/save'" > "$w/write"
! start 0 3 || why='the move was not refused'
holds "$from/userdata/a b/save" other
verdict late
exit "$status"
