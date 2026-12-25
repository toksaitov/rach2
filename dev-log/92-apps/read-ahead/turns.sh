#!/bin/sh
# turns.sh: time the first starts after a restart with the reading ahead and
# without it, in one guest in turn, so that both ways have the same host.
#
# Usage: turns.sh GUEST ROUNDS PROGRAM...
#
# GUEST is a guest of guest.sh, which runs, and in which each PROGRAM, the name
# of a menu entry, has been started once. A round restarts it twice, once with
# the entry of the account test's session and once with it hidden; the way that
# goes first and the order of the programs change with the round. It prints the
# lines of the service's journal after `#`, and first.sh's line for each start.
# READAHEAD_GNU and READAHEAD_WORK are guest.sh's.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
[ $# -ge 3 ] || { sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2; }
guest=$1 rounds=$2
shift 2
entry=/home/test/.config/autostart/rach2-read-ahead.desktop
root()
{
    sh "$here/guest.sh" "$guest" root "$1"
}
round=0
while [ $round -lt "$rounds" ]; do
    round=$((round + 1))
    ways="ahead without"
    [ $((round % 2)) = 1 ] || ways="without ahead"
    for way in $ways; do
        case $way in
            ahead) root "rm -f $entry; sync" ;;
            without)
                root "install -d -o test -g users /home/test/.config/autostart
                    printf '[Desktop Entry]\nType=Application\nName=Reading Ahead\nHidden=true\n' > $entry
                    sync"
                ;;
        esac
        sh "$here/guest.sh" "$guest" stop
        sh "$here/guest.sh" "$guest" up rach2 > /dev/null 2>&1
        sh "$here/guest.sh" "$guest" put "$here/start.py" "$here/first.sh" \
            "$here/../menu-starts/spawn.py" "$here/../install-proof/wl.py" "$repo/tests/graphics/zoom.py"
        # IDEA's lock names a process number that this boot may have given out.
        root 'ln -sf "$(ls -d /nix/store/*-python3-3*/bin/python3 | head -1)" /tmp/study/python3
            find /home/test/.cache/JetBrains /home/test/.config/JetBrains -name .lock -delete 2> /dev/null || :'
        echo "# round $round, $way: $*"
        root "sh /tmp/study/first.sh $*
            journalctl -b -q -o cat _SYSTEMD_USER_UNIT=rach2-read-ahead.service | sed 's/^/# /'"
    done
    first=$1
    shift
    set -- "$@" "$first"
done
