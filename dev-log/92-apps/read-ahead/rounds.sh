#!/bin/sh
# rounds.sh: compare the starts of a program with a cold cache, with one that
# rach2-read-ahead filled, and beside its reading. Runs as root in the guest,
# in /tmp/study, with start.py, cached.py and their files there.
#
# Usage: rounds.sh ROUNDS WAY[,WAY...] PROGRAM...
#
# The WAYs of a round, in the order given, each from a cache without the files
# of the system's lists:
#
#   cold    the start alone
#   ahead   once the program's own list has been read
#   beside  while the service's program reads the lists of the others, which
#           has begun to read when the start does
#   greedy  the same beside dd, which reads those files and gives way to nobody
#
# Each start is a line of start.py's fields after the way's name. A desktop
# without input switches its screen off a quarter of an hour after the login,
# and no start can be seen then, so a longer comparison takes more boots.
set -eu
cd /tmp/study
rounds=$1 ways=$2
shift 2
unit=/etc/systemd/user/rach2-read-ahead.service
line=$(sed -n 's/^ExecStart=//p' $unit)
reader=${line%% *}
lists=${line#* }

# reader NAME ARG...: run the service's program as the service does.
reader()
{
    name=$1
    shift
    systemd-run -q --user -M test@ --unit="$name" --collect -p CPUSchedulingPolicy=idle \
        -p IOSchedulingClass=idle -- "$reader" "$@"
}

# ended: wait until the reader has ended. A question to the account's manager
# opens a session, whose record is written to the disk, and the reader rests.
ended()
{
    while pgrep -x rach2-read-ahea > /dev/null; do sleep 0.2; done
}

drop()
{
    # shellcheck disable=SC2086
    ./python3 cached.py drop $lists
}

round=0
while [ $round -lt "$rounds" ]; do
    round=$((round + 1))
    for program; do
        own= others=
        for list in $lists; do
            case $list in
                */"$program") own=$list ;;
                *) others="$others $list" ;;
            esac
        done
        for way in $(echo "$ways" | tr , ' '); do
            drop
            case $way in
                ahead)
                    reader study-reader "$own"
                    ended
                    ;;
                beside)
                    # shellcheck disable=SC2086
                    reader study-reader $others
                    sleep 1.5
                    ;;
                greedy)
                    # shellcheck disable=SC2086
                    cat $others | sed '/^#/d' | cut -d ' ' -f 3- > others
                    systemd-run -q --unit=study-greedy --collect -- /bin/sh -c \
                        'while read -r f; do /run/current-system/sw/bin/dd if="$f" of=/dev/null bs=1M; done < /tmp/study/others'
                    sleep 1
                    ;;
            esac
            printf '%s\t' "$way"
            ./python3 start.py "$program" "$program.desktop" 4 || echo "$program failed"
            systemctl --user -M test@ stop study-reader 2> /dev/null || :
            systemctl stop study-greedy 2> /dev/null || :
        done
    done
done
