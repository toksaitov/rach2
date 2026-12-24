#!/bin/sh
#
# run.sh: the starts of six programs, in an order that is always the same, so
# that two kernels compare.
#
# Usage: run.sh first|cold|cold-stacks|warm [PROGRAM...]
#        run.sh counting|unwatched|counters|stacks|own [PROGRAM...]
#        run.sh install
#        run.sh copies
#        run.sh memory
#        run.sh profiles [PROGRAM...]
#        run.sh same [PROGRAM...]
#        run.sh arm [KERNEL]
#        run.sh disarm
#        run.sh clean
#
# `first` starts each PROGRAM, or all of PROGRAMS below, once in the account's
# home, which it makes when it is missing; what it sets up there is the state
# the others start from. `cold` starts each once and is run right after a
# restart, before anything else has read their files. `cold-stacks` does the
# same with the kernel's stacks sampled, as `stacks` below. `warm` starts each
# once without a count and then three times. `counting` starts each eight
# times, with and without the profile and the samples of the waits in turn, to
# show what these cost. `unwatched` starts each four times, once without a count,
# then with the profile alone, with the samples too, and with the profile
# alone, to show what the samples add to each part of the kernel's time, also
# on Linux. `counters` starts each once without a count, then four times with
# the processors' own count of cycles and instructions and twice each with
# those of the page walks and of the cache misses (start.py -p), without the
# profile and the samples, whose work they would count; `table.py -m run
# -m walk -m miss` prints them. `stacks` starts each once without a count and
# then three times with the kernel's stacks sampled by a counter's interrupt
# (start.py -i). `own` starts each once and then three times with the counts of
# the processors' own counters alone (cycles.c), which own.py prints; Linux's
# lockup detector gives its counter up meanwhile. `install` has Steam's updater
# install its last update once more, from the packages that it keeps
# (install.py).
# `copies` starts Steam three times as it is and three times with the copies
# of its container's files, which a start removes and makes anew, removed
# before it, in turn.
# `memory` starts it three times as it is and three times with the container's
# runtime, the old copy in it, on a tmpfs bound over it, in turn; it says what
# the tmpfs holds, and unmounts it after each start and when it is stopped.
# `profiles` starts Firefox and Chromium, or the one named, once without a
# count and then four times as they are and four times with the account's
# profile and cache of it on a tmpfs bound over them, in turn, since what a
# start writes and syncs goes to the disk on Rach2 and to a tmpfs on the Linux
# of linux.sh.
# `same` starts Firefox and Chromium, or the one named, once without a count
# and then four times, each time from the same copy of the account's profile
# and cache of it, so that a profile's use between two kernels does not count.
# The first run makes the copy, in the directory profiles beside this script,
# and the later ones, under another kernel too, take that one.
# `arm` has the next start of Rach2, and that one alone, carry
# `rach2.cycleaccount`, with which the kernel counts each call's time, and
# leaves the restart to the caller; with KERNEL, a file of this directory,
# that start is of KERNEL and both kernels of the boot partition stay. GRUB
# reads it from the data partition, for which linux/ holds bootpart.sh and
# p1runs.py of tools/lenovo/debian-ref and GRUB's linux.mod, ext2.mod and
# fshelp.mod. `disarm` puts the menu back, and the whole boot partition after
# a KERNEL. `clean` removes the account, its home and this directory. ahead.sh
# gives it modes of its own, each one start of a PROGRAM.
#
# The records are out/PROGRAM-MODE*.json, which table.py reads. A run ends
# before its next program when somebody is signed in. Nobody signs in to a
# program, and each but Steam has no network. Runs as root.
set -u
cd "$(dirname "$0")" || exit 1
PROGRAMS='firefox chromium code steam idea blender'
lock=/proc/sys/kernel/lock_stat

# alone: whether no person's account is signed in.
alone()
{
    ! loginctl list-sessions --no-legend | awk '$2 >= 1000 && $3 != "startbench" { someone = 1 } END { exit !someone }'
}

# one TAG PROGRAM [OPTION...]: one start.
one()
{
    tag=$1 program=$2
    shift 2
    case $program in
    firefox) python3 start.py "$@" -n -t 'Firefox' "$tag" firefox ;;
    chromium) python3 start.py "$@" -n -t 'chromium$' "$tag" chromium ;;
    code) python3 start.py "$@" -n -s 8 "$tag" code ;;
    steam)
        # The follow-up reads the counts each 0.1 s, so it goes with the samples.
        case " $* " in *" -x "*) set -- "$@" -u ;; esac
        python3 start.py "$@" -w 600 -s 8 -t 'Sign in' "$tag" steam
        ;;
    idea) python3 start.py "$@" -n -w 120 "$tag" idea ;;
    blender) python3 start.py "$@" -n -s 8 "$tag" blender ;;
    *) echo "start: no program $program" >&2; exit 2 ;;
    esac
}

mode=${1:-}
[ $# -eq 0 ] || shift
case $mode in
first | cold | cold-stacks | warm | counting | unwatched | counters | stacks | own | install | copies | memory | profiles | same | without-* | ahead-*) ;;
arm)
    set -e
    slot=$(rach2-bootctl status | sed -n 's/^bootctl: boot.cfg: first sector \([0-9]*\), \([0-9]*\) sectors.*/skip=\1 count=\2/p')
    # shellcheck disable=SC2086 # two words
    [ -e menu.before ] || dd if=/dev/bootpart bs=512 status=none $slot | tr -d '\000' > menu.before
    line=
    for word in $(cat /proc/cmdline); do
        case $word in rach2.generation=* | rach2.cycleaccount) ;; *) line="$line $word" ;; esac
    done
    from='search --no-floppy --fs-uuid --set=root 1ACE-F00D' kernel=/boot/kernel
    if [ $# -gt 0 ]; then
        [ -f "$1" ] && [ "${PWD#/data/}" != "$PWD" ] || { echo "start: no $1 on /data" >&2; exit 1; }
        from="insmod ext2
    search --no-floppy --fs-uuid --set=root $(blkid -o value -s UUID "${DATA:-/dev/disk0p6}")" kernel=${PWD#/data}/$1
    fi
    cat > menu.counted <<X
# One start of a kernel that counts each call's time.
if [ "\${next_entry}" = "recovery" ]; then
    set next_entry=
    save_env next_entry
    $from
    multiboot2 $kernel$line rach2.cycleaccount
    boot
fi
X
    if [ $# -gt 0 ] && [ ! -e /data/trial/debian-ref ]; then
        rach2-bootctl config menu.before
        cp menu.counted linux/boot.cfg
        sh linux/bootpart.sh arm "$PWD/linux"
        exit
    fi
    rach2-bootctl config menu.counted
    rach2-bootctl trial recovery
    exit
    ;;
disarm)
    set -e
    if [ -e /data/trial/debian-ref ]; then
        sh linux/bootpart.sh restore
    else
        rach2-bootctl config menu.before
    fi
    rm -f menu.before menu.counted
    exit
    ;;
clean)
    sh desk.sh down
    if pgrep -u startbench > /dev/null; then
        echo "start: processes of the account still run" >&2
        exit 1
    fi
    userdel -r startbench
    rm -rf /tmp/.org.chromium.Chromium.* "$PWD"
    exit
    ;;
*)
    sed -n 's/^# Usage: /usage: /p; s/^#        run/       run/p' "$0" >&2
    exit 2
    ;;
esac
[ -x waits ] || gcc -O2 -o waits waits.c || exit 1
[ -x cycles ] || gcc -O2 -o cycles cycles.c || exit 1
if [ "$(uname -s)" = Linux ] && [ ! -e /sys/kernel/debug/bkl ] && [ ! -e /sys/kernel/debug/profile ] && [ ! -x kprof ]; then
    gcc -dM -E -include sys/syscall.h -x c /dev/null |
        sed -n 's/^#define __NR_\([a-z0-9_]*\) \([0-9]*\)$/[\2] = "\1",/p' > calls.h
    gcc -O2 -o kprof kprof.c || exit 1
fi
alone || { echo "start: somebody is signed in" >&2; exit 1; }
systemctl is-system-running --wait > /dev/null
# On Linux the counters' device is a module.
[ "$mode" != counters ] || [ -e /dev/cpu/0/msr ] || modprobe msr || exit 1
# let_go: unmount what a start had in memory, the paths `bound`, the tmpfs's
# last, once the program's processes have ended.
bound=
let_go()
{
    for at in $bound; do
        tries=0
        while mountpoint -q "$at" && ! umount "$at" 2> /dev/null; do
            tries=$((tries + 1))
            [ $tries -lt 60 ] || { echo "start: $at stays mounted" >&2; return 1; }
            sleep 0.5
        done
    done
    [ -z "$bound" ] || [ ! -d "$at" ] || rmdir "$at"
}

# in_memory SIZE: mount a tmpfs of SIZE at $store.
in_memory()
{
    mkdir -p "$store"
    mount -t tmpfs -o "size=$1,mode=0700" tmpfs "$store" || return 1
    chown startbench:users "$store"
}

trap 'sh desk.sh down; let_go; [ ! -e $lock ] || echo 0 > $lock' EXIT
trap 'exit 130' INT TERM HUP
sh desk.sh up || exit 1
[ ! -e $lock ] || echo 1 > $lock
echo "start: $mode: up $(cut -d ' ' -f 1 /proc/uptime) s, $(cut -c 1-100 /proc/version)"
if [ "$mode" = install ]; then
    python3 install.py steam-install
    exit
fi
if [ "$mode" = copies ]; then
    one steam-again steam
    for i in 1 2 3; do
        for way in kept gone; do
            alone || exit 1
            [ $way = kept ] || rm -rf /home/startbench/.local/share/Steam/steamrt64/pv-runtime/*/var/tmp-*
            sync
            sleep 2
            one "steam-$way$i" steam -k -x
        done
    done
    exit
fi
if [ "$mode" = memory ]; then
    runtime=/home/startbench/.local/share/Steam/steamrt64/pv-runtime/steam-runtime-steamrt
    store=/home/startbench/.cache/start-memory
    bound="$runtime $store"
    one steam-again steam
    for i in 1 2 3; do
        for way in disk memory; do
            alone || exit 1
            if [ $way = memory ]; then
                in_memory 2G || exit 1
                mkdir "$store/runtime"
                cp -a "$runtime/." "$store/runtime/" || exit 1
                mount --bind "$store/runtime" "$runtime" || exit 1
            fi
            sync
            sleep 2
            one "steam-$way$i" steam -k -x
            if [ $way = memory ]; then
                df -k "$store" | awk 'NR == 2 { printf "start: the tmpfs holds %d MiB\n", $3 / 1024 }'
                let_go || exit 1
            fi
        done
    done
    exit
fi

# name_of PROGRAM: the directory of its profile and of its cache, in `name`.
name_of()
{
    case $1 in
    firefox) name=mozilla ;;
    chromium) name=chromium ;;
    *) echo "start: the profile of $1 has no name here" >&2; return 1 ;;
    esac
}
if [ "$mode" = profiles ]; then
    home=/home/startbench store=/home/startbench/.start-memory
    for program in ${*:-firefox chromium}; do
        name_of "$program" || exit 2
        bound="$home/.config/$name $home/.cache/$name $store"
        one "$program-again" "$program"
        for i in 1 2 3 4; do
            for way in disk memory; do
                alone || { echo "start: somebody signed in" >&2; exit 1; }
                if [ $way = memory ]; then
                    in_memory 2G || exit 1
                    for at in .config .cache; do
                        mkdir "$store/$at"
                        cp -a "$home/$at/$name" "$store/$at/" || exit 1
                        mount --bind "$store/$at/$name" "$home/$at/$name" || exit 1
                    done
                fi
                sync
                sleep 2
                one "$program-$way$i" "$program"
                [ $way = disk ] || let_go || exit 1
            done
        done
    done
    exit
fi
if [ "$mode" = same ]; then
    home=/home/startbench

    # put_back NAME: give the account NAME's profile and cache as kept.
    put_back()
    {
        for at in .config .cache; do
            rm -rf "${home:?}/$at/$1"
            cp -a "profiles/$at/$1" "$home/$at/$1" || return 1
        done
        sync
        sleep 2
    }
    for program in ${*:-firefox chromium}; do
        name_of "$program" || exit 2
        if [ ! -e "profiles/$name.whole" ]; then
            for at in .config .cache; do
                rm -rf "profiles/$at/$name"
                mkdir -p "profiles/$at"
                cp -a "$home/$at/$name" "profiles/$at/$name" || exit 1
            done
            : > "profiles/$name.whole"
        fi
        for i in 0 1 2 3 4; do
            alone || { echo "start: somebody signed in" >&2; exit 1; }
            put_back $name || exit 1
            if [ $i = 0 ]; then
                one "$program-again" "$program"
            else
                one "$program-same$i" "$program" -k -x
            fi
        done
    done
    exit
fi
for program in ${*:-$PROGRAMS}; do
    alone || { echo "start: somebody signed in" >&2; exit 1; }
    case $mode in
    first | cold | without-* | ahead-*) one "$program-$mode" "$program" -k -x ;;
    cold-stacks) one "$program-$mode" "$program" -i ;;
    warm)
        one "$program-again" "$program"
        for i in 1 2 3; do one "$program-warm$i" "$program" -k -x; done
        ;;
    unwatched)
        one "$program-again" "$program"
        one "$program-unwatched1" "$program" -k
        one "$program-watched1" "$program" -k -x
        one "$program-unwatched2" "$program" -k
        ;;
    counters)
        one "$program-again" "$program"
        for i in 1 2 3 4; do one "$program-run$i" "$program" -p run; done
        for i in 1 2; do
            one "$program-walk$i" "$program" -p walk
            one "$program-miss$i" "$program" -p miss
        done
        ;;
    stacks)
        one "$program-again" "$program"
        for i in 1 2 3; do one "$program-stacks$i" "$program" -i; done
        ;;
    own)
        for f in /proc/sys/kernel/nmi_watchdog /sys/module/msr/parameters/allow_writes; do
            case $f in
            *watchdog) [ -e /sys/kernel/debug/bkl ] || [ -e /sys/kernel/debug/profile ] || echo 0 > $f ;;
            *) [ ! -e $f ] || echo on > $f ;;
            esac
        done
        one "$program-again" "$program"
        for i in 1 2 3; do one "$program-own$i" "$program" -c; done
        ;;
    counting)
        one "$program-again" "$program"
        for i in 1 2 3 4; do
            one "$program-plain$i" "$program"
            one "$program-count$i" "$program" -k -x
        done
        ;;
    esac
done
