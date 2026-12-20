#!/bin/sh
# target.sh: the machine's half of the install check, which installcheck.sh
# runs there as root over SSH. It reads and prints; it writes nothing.
#
#   sh target.sh list OWNER
#   sh target.sh facts LABEL PORT 'SYSCTL...' 'UNIT...'
#
# list prints a line for each name under the home of the account OWNER, a
# name or a number, under /var/lib/tailscale and under /var/lib/rdp, the
# starts and sizes of partitions 5 and 6 of the disk that holds /data, and
# where the remote desktop's session keeps its programs' settings. Names and
# sums only: it prints no file's contents, and of a link only the SHA-256 of
# its text.
#
#   root AREA PATH             the directory listed as AREA: home, tailscale
#                              or rdp
#   missing AREA PATH          no such directory, or no such account
#   odd AREA COUNT             names with a newline in them, left out
#   stat AREA ACCESS MODE UID GID SIZE MTIME NAME
#                              stat(1)'s %A %a %u %g %s %Y of NAME, which
#                              begins with ./
#   sum AREA SHA256  NAME      a file's sum, as sha256sum(1) prints it
#   link AREA SHA256 NAME      the sum of a link's text and a newline
#   data NAME                  the partition mounted at /data
#   part N NAME START SIZE     partition N of its disk, in 512-byte sectors,
#                              or `part N - - -` when the disk has none
#   remote LAUNCHER VALUE      the remote desktop's launcher, rdp-xfce, and
#                              the XDG_CONFIG_HOME its text gives the
#                              session's programs, such as $HOME/.config;
#                              VALUE is - when it sets none, and both are -
#                              when there is no launcher
#
# facts prints `fact WHAT ...` lines with what the installed system's checks
# read: the swap areas and the partition labelled LABEL; the kernel's lines
# `swap: on:` and `swap: crypt:`, the processor's aes flag and the boot
# line's words that turn encryption or AES-NI off; zswap's parameters; each
# SYSCTL, a name such as vm.swappiness; the main process of each systemd
# UNIT and its oom_score_adj; Tailscale's state, once it has left Starting or
# in 60 s, and its unit; a listener on
# TCP port PORT and whether it is rdpd's; /data's mount and what dumpe2fs
# reads in its superblock. installcheck.sh judges them.
#
# It needs a POSIX shell and find, stat, sha256sum, readlink and awk, as
# BusyBox or GNU gives them; facts also reads systemctl, tailscale and
# dumpe2fs where the system has them.

set -u
nl='
'

usage()
{
    sed -n '/^#   sh target.sh list/,/^#   sh target.sh facts/p' "$0" | sed 's/^#  *//' >&2
    exit 2
}

# home OWNER: the home directory of the account OWNER, a name or a number.
home()
{
    h=''
    if command -v getent > /dev/null; then
        h=$(getent passwd "$1" | awk -F: '{ print $6; exit }')
    fi
    [ -n "$h" ] || h=$(awk -F: -v o="$1" '$1 == o || $3 == o { print $6; exit }' /etc/passwd)
    echo "$h"
}

# list_area AREA PATH: the lines of each name under PATH, from PATH's own
# file system alone.
list_area()
{
    area=$1
    if [ -z "$2" ] || [ ! -d "$2" ]; then
        echo "missing $area ${2:--}"
        return 0
    fi
    root=$(cd "$2" && pwd -P) || {
        echo "missing $area $2"
        return 0
    }
    echo "root $area $root"
    (
        cd "$root" || exit 1
        odd=$(find . -xdev -path "*$nl*" -prune -exec printf x \; | wc -c)
        [ "$odd" -eq 0 ] || echo "odd $area $odd"
        find . -xdev -path "*$nl*" -prune -o -exec stat -c "stat $area %A %a %u %g %s %Y %n" {} +
        find . -xdev -path "*$nl*" -prune -o -type f -exec sha256sum {} + | sed "s/^/sum $area /"
        find . -xdev -path "*$nl*" -prune -o -type l -print | while IFS= read -r f; do
            printf 'link %s %s %s\n' "$area" "$(readlink "$f" | sha256sum | cut -c 1-64)" "$f"
        done
    )
}

# block_of MOUNTPOINT: the kernel's name of the block device mounted there,
# by its numbers in mountinfo, or by its node in /proc/mounts.
block_of()
{
    mm=$(awk -v m="$1" '$5 == m { print $3; exit }' /proc/self/mountinfo 2> /dev/null)
    if [ -n "$mm" ]; then
        for d in /sys/class/block/*; do
            if [ "$(cat "$d/dev" 2> /dev/null)" = "$mm" ]; then
                echo "${d##*/}"
                return 0
            fi
        done
    fi
    n=$(awk -v m="$1" '$2 == m { print $1; exit }' /proc/mounts)
    n=${n##*/}
    [ -n "$n" ] && [ -e "/sys/class/block/$n" ] && echo "$n"
}

# table: the partition at /data, and the starts and sizes of partitions 5
# and 6 of its disk: diskN gives diskNpM, as sda gives sdaM.
table()
{
    p=$(block_of /data)
    echo "data ${p:--}"
    disk=$(echo "$p" | sed 's/[0-9]*$//; s/\([0-9]\)p$/\1/')
    for n in 5 6; do
        q=''
        for c in "${disk}p$n" "$disk$n"; do
            [ -n "$disk" ] && [ -f "/sys/class/block/$c/start" ] && q=$c && break
        done
        if [ -n "$q" ]; then
            echo "part $n $q $(cat "/sys/class/block/$q/start") $(cat "/sys/class/block/$q/size")"
        else
            echo "part $n - - -"
        fi
    done
}

# kernel_lines: the kernel's lines of swap's areas and cipher from this boot,
# from its ring, or from the journal once the ring has dropped them.
kernel_lines()
{
    l=$(dmesg 2> /dev/null | grep -E 'swap: (on|crypt): ')
    if [ -z "$l" ] && command -v journalctl > /dev/null; then
        l=$(journalctl -k -b -o cat --no-pager 2> /dev/null | grep -E 'swap: (on|crypt): ')
    fi
    [ -z "$l" ] || echo "$l"
}

# real PATH: PATH with its links resolved, or PATH when it names nothing.
real()
{
    readlink -f "$1" 2> /dev/null || echo "$1"
}

# main_pid UNIT: the main process of the systemd unit UNIT, or nothing.
main_pid()
{
    command -v systemctl > /dev/null || return 0
    m=$(systemctl show -p MainPID --value "$1" 2> /dev/null)
    [ "${m:-0}" = 0 ] || echo "$m"
}

# remote_settings: the launcher of the remote desktop's session, rdp-xfce
# beside the program of rdpd's main process, or of the program that rdpd's
# unit starts when it has none, and the XDG_CONFIG_HOME that its text exports.
remote_settings()
{
    prog=''
    pid=$(main_pid rdpd)
    [ -z "$pid" ] || prog=$(readlink "/proc/$pid/exe" 2> /dev/null)
    if [ -z "$prog" ] && command -v systemctl > /dev/null; then
        start=$(systemctl show -p ExecStart --value rdpd 2> /dev/null |
            sed -n 's/^{ path=\([^ ;]*\).*/\1/p')
        [ -z "$start" ] || prog=$(sed -n 's,^exec \(/[^ ]*/rdpd\) .*,\1,p' "$start" 2> /dev/null | head -n 1)
        [ -z "$prog" ] || prog=$(real "$prog")
    fi
    launcher=${prog%/*}/rdp-xfce
    if [ -z "$prog" ] || [ ! -f "$launcher" ]; then
        echo "remote - -"
        return 0
    fi
    value=$(sed -n 's/^[[:space:]]*export XDG_CONFIG_HOME="\([^"]*\)"[[:space:]]*$/\1/p' "$launcher" | head -n 1)
    echo "remote $(real "$launcher") ${value:--}"
}

facts()
{
    label=$1 port=$2 sysctls=$3 units=$4
    echo "fact label $(real "/dev/disk/by-label/$label")"
    tail -n +2 /proc/swaps | while read -r name type size _ prio; do
        echo "fact swaps $(real "$name") $type $prio $size"
    done
    kernel_lines | while IFS= read -r line; do
        case $line in
            *'swap: crypt: '*) echo "fact crypt ${line#*swap: crypt: }" ;;
            *'swap: on: '*', priority '*' runs, '*)
                path=${line#*swap: on: }
                path=${path%%, *}
                prio=${line#*, priority }
                prio=${prio%%,*}
                echo "fact swapon $(real "$path") $prio ${line##*, }"
                ;;
            *'swap: on: the key comes from boot timing'*) echo "fact swapkey timing" ;;
        esac
    done
    if grep -m 1 '^flags' /proc/cpuinfo | grep -qw aes; then
        echo "fact cpuaes yes"
    else
        echo "fact cpuaes no"
    fi
    for w in rach2.noswapcrypt rach2.noaesni; do
        case " $(cat /proc/cmdline) " in
            *" $w "*) echo "fact cmdline $w" ;;
        esac
    done
    for p in enabled compressor max_pool_percent; do
        echo "fact zswap $p $(cat "/sys/module/zswap/parameters/$p" 2> /dev/null || echo -)"
    done
    for s in $sysctls; do
        echo "fact sysctl $s $(cat "/proc/sys/$(echo "$s" | tr . /)" 2> /dev/null || echo -)"
    done
    for u in $units; do
        pid=$(main_pid "$u")
        if [ -n "$pid" ]; then
            echo "fact oom $u $pid $(cat "/proc/$pid/oom_score_adj" 2> /dev/null || echo -)"
        else
            echo "fact oom $u - -"
        fi
    done
    state=-
    if command -v tailscale > /dev/null; then
        # A backend says Starting, or NoState, for some seconds after a
        # boot before it runs; it has 60 s to settle.
        i=0
        while :; do
            state=$(tailscale status --json 2> /dev/null |
                sed -n 's/^ *"BackendState": *"\([A-Za-z]*\)".*/\1/p' | head -n 1)
            case $state in Starting | NoState) ;; *) break ;; esac
            i=$((i + 1))
            [ $i -lt 60 ] || break
            sleep 1
        done
    fi
    active=-
    command -v systemctl > /dev/null && active=$(systemctl is-active tailscaled 2> /dev/null)
    echo "fact tailscale ${state:--} ${active:--}"
    # A listening socket's state is 0A, its port the hexadecimal after the
    # colon of the local address, its inode the tenth field.
    inode=$(awk -v p=":$(printf '%04X' "$port")" \
        'FNR > 1 && $4 == "0A" && substr($2, length($2) - 4) == p { print $10; exit }' \
        /proc/net/tcp /proc/net/tcp6 2> /dev/null)
    pid=$(main_pid rdpd)
    whose=-
    if [ -n "$inode" ] && [ -n "$pid" ]; then
        whose=other
        for fd in "/proc/$pid/fd"/*; do
            [ "$(readlink "$fd" 2> /dev/null)" != "socket:[$inode]" ] || whose=rdpd
        done
    fi
    echo "fact rdp $port ${inode:--} $whose ${pid:--}"
    mount=$(awk '$2 == "/data" { print $1, $4; exit }' /proc/mounts)
    echo "fact datamount ${mount:--}"
    p=$(block_of /data)
    if [ -n "$p" ] && [ -e "/dev/$p" ] && command -v dumpe2fs > /dev/null; then
        dumpe2fs -h "/dev/$p" 2> /dev/null | sed -n \
            -e 's/^Filesystem state: *\(.*\)/fact datastate \1/p' \
            -e 's/^FS Error count: *\(.*\)/fact dataerrors \1/p' \
            -e 's/^First error function: *\(.*\)/fact dataerror \1/p'
    else
        echo "fact datastate -"
    fi
}

[ $# -ge 1 ] || usage
case $1 in
    list)
        [ $# -eq 2 ] || usage
        list_area home "$(home "$2")"
        list_area tailscale /var/lib/tailscale
        list_area rdp /var/lib/rdp
        table
        remote_settings
        ;;
    facts)
        [ $# -eq 5 ] || usage
        facts "$2" "$3" "$4" "$5"
        ;;
    *) usage ;;
esac
