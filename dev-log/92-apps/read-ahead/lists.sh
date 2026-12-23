#!/bin/sh
# lists.sh: make the lists of nix/read-ahead/lists anew, in guest.sh's guests.
#
# Usage: lists.sh record GUEST PROGRAM...
#        lists.sh desk GUEST
#        lists.sh cold GUEST PROGRAM...
#        lists.sh join SYSTEM PROGRAM...
#
# GUEST is a stopped guest of guest.sh with the account test, in which each
# PROGRAM, the name of a menu entry, has been started once, so that no first
# start's own work is recorded; its disk is copied and stays as it is.
#
# `record` boots a copy on Linux, whose trace gives the files that a cold start
# reads and their order. `desk` boots one on Rach2 and takes the pages of those
# files that a login alone leaves in memory. `cold` boots one on Rach2 for each
# PROGRAM, starts it once and takes the pages that the cache then has. `join`
# writes each list: the pages of `cold` without those of `desk`, of the files
# that are the GNU root's or in the closure of SYSTEM, a built system.
#
# READAHEAD_GNU and READAHEAD_WORK are guest.sh's. The parts are kept in
# READAHEAD_WORK/parts.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
work=${READAHEAD_WORK:-$repo/build/readahead}
parts=$work/parts
[ $# -ge 2 ] || { sed -n 's/^# Usage: /usage: /p; s/^#        lists/       lists/p' "$0" >&2; exit 2; }
what=$1 from=$2
shift 2
mkdir -p "$parts/files" "$parts/pages"

# boot KERNEL: start the copy, `guest`, with the study's programs in it.
boot()
{
    guest=lists-$what-$$
    mkdir "$work/$guest"
    trap 'sh "$here/guest.sh" "$guest" stop > /dev/null 2>&1 || :
        rm -rf "$work/$guest" "$work/run-$guest.sh" "$work/$guest.hide"' EXIT
    cp --sparse=always "$work/$from/disk.qcow2" "$work/$from/backing" "$work/$guest/"
    sh "$here/guest.sh" "$guest" up "$1" > "$parts/$what.up" 2>&1
    sh "$here/guest.sh" "$guest" put "$here/start.py" "$here/record.py" "$here/cached.py" \
        "$here/../menu-starts/spawn.py" "$here/../install-proof/wl.py" "$repo/tests/graphics/zoom.py"
    root 'ln -sf $(ls -d /nix/store/*-python3-3*/bin/python3 | head -1) python3'
}

# root COMMAND: run COMMAND in the guest's /tmp/study.
root()
{
    sh "$here/guest.sh" "$guest" root "cd /tmp/study; $1"
}

case $what in
    record)
        boot linux
        for program; do
            root "./python3 record.py $program $program.desktop" > "$parts/files/$program"
        done
        ;;
    desk)
        cat "$parts/files/"* | awk '{ file = $1 $3; for (i = 4; i <= NF; i++) file = file " " $i }
            !seen[file]++' > "$parts/all"
        boot rach2
        sh "$here/guest.sh" "$guest" put "$parts/all"
        # The files of start.py itself are the desktop's, too.
        root './python3 -c "import start"; ./python3 cached.py list all' > "$parts/desk"
        ;;
    cold)
        for program; do
            (
                boot rach2
                sh "$here/guest.sh" "$guest" put "$parts/files/$program"
                root "./python3 start.py $program $program.desktop" >&2
                root "./python3 cached.py list $program" > "$parts/pages/$program"
            )
        done
        ;;
    join)
        nix-store -qR "$from" | cut -d / -f 4 | cut -c 34- > "$parts/closure"
        for program; do
            python3 "$here/cached.py" less "$parts/pages/$program" "$parts/desk" |
                awk -v closure="$parts/closure" '
                    BEGIN { while ((getline name < closure) > 0) have[name] = 1 }
                    { file = $0; sub(/^[^ ]* [^ ]* /, "", file); split(file, top, "/") }
                    file ~ /^\/run\// || (top[1] in have && top[1] !~ /^python3-3/)
                ' > "$repo/nix/read-ahead/lists/$program"
        done
        ;;
    *) exec sh "$0" ;;
esac
