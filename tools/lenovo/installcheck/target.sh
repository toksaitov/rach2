#!/bin/sh
# target.sh: the machine's half of the install check, which installcheck.sh
# runs there as root over SSH. It reads and prints; it writes nothing.
#
#   sh target.sh list OWNER 'COMMAND...'
#   sh target.sh facts LABEL PORT 'SYSCTL...' 'UNIT...'
#
# list prints a line for each name under the home of the account OWNER, a
# name or a number, under /var/lib/tailscale and under /var/lib/rdp, the
# starts and sizes of partitions 5 and 6 of the disk that holds /data, and
# where the remote desktop's session keeps its programs' settings. Names and
# sums only: it prints no file's contents, and of a link only the SHA-256 of
# its text. Then it prints the owner's programs as the owner's account sees
# them: each entry of the menu, the packages of the owner's Nix profile, and
# where each COMMAND is found. The account's PATH and XDG_DATA_DIRS are what
# /etc/set-environment gives a session of it, which NixOS's login shell and
# the remote desktop's launcher read; it is run in a shell of its own as
# root, with the account's HOME, USER, LOGNAME and XDG_STATE_HOME and nothing
# else, and nothing of the account's is started or written.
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
# The lines of the owner's programs have their fields apart by tabs, since
# a name has blanks in it, and - for a field with nothing in it:
#
#   path PATH                  the account's PATH, which finds a command
#   menudir DIR                a directory of the menu's entries, DIR's
#                              applications, in the order the menu reads them:
#                              XDG_DATA_HOME's, ~/.local/share, first, then
#                              XDG_DATA_DIRS'
#   entry ID STATE COMMAND FOUND DIR NAME
#                              an entry of the menu, by its desktop file ID,
#                              the first of that ID in the directories' order,
#                              of Type Application. STATE is shown, or why the
#                              menu leaves it out: hidden, nodisplay,
#                              elsewhere (not for Xfce) or tryexec (TryExec
#                              names nothing). COMMAND is the program its Exec
#                              runs, past env and its settings, FOUND the
#                              executable file COMMAND names in PATH, or -,
#                              and NAME its Name
#   profile LINK GENERATION STATE
#                              the account's Nix profile, ~/.nix-profile or
#                              the link nix-env makes in ~/.local/state, the
#                              generation that LINK leads to, and STATE:
#                              nix-env or nix-profile, by the manifest read,
#                              gone when the generation's store path is not
#                              there, unknown when it has no manifest, or
#                              none when the account has no profile
#   package NAME               a package of the profile, as `nix-env -q`
#                              names it: its name and version
#   command COMMAND FOUND      where the account's PATH finds COMMAND, or -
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
# It needs a POSIX shell and find, stat, sha256sum, readlink, sort, env and
# awk, as BusyBox or GNU gives them; facts also reads systemctl, tailscale
# and dumpe2fs where the system has them.

set -u
nl='
'
tab=$(printf '\t')

usage()
{
    sed -n '/^#   sh target.sh list/,/^#   sh target.sh facts/p' "$0" | sed 's/^#  *//' >&2
    exit 2
}

# account OWNER: the name and the home directory of the account OWNER, a name
# or a number, as NAME:HOME, or nothing when there is no such account.
account()
{
    a=''
    if command -v getent > /dev/null; then
        a=$(getent passwd "$1" | awk -F: '{ print $1 ":" $6; exit }')
    fi
    [ -n "$a" ] || a=$(awk -F: -v o="$1" '$1 == o || $3 == o { print $1 ":" $6; exit }' /etc/passwd)
    echo "$a"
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

# session_env NAME HOME: the PATH, XDG_DATA_HOME and XDG_DATA_DIRS of a
# session of the account NAME, a line each, as /etc/set-environment gives
# them, or a login's defaults on a system without it.
session_env()
{
    # shellcheck disable=SC2016 # the shell that runs the file expands them
    env -i HOME="$2" USER="$1" LOGNAME="$1" XDG_STATE_HOME="$2/.local/state" \
        PATH=/usr/local/bin:/usr/bin:/bin /bin/sh -c '
        [ ! -r /etc/set-environment ] || . /etc/set-environment > /dev/null 2>&1
        printf "%s\n%s\n%s\n" "$PATH" "${XDG_DATA_HOME:-$HOME/.local/share}" \
            "${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"'
}

# find_command PATH WORD: the executable file that WORD names, by itself
# when it holds a slash and in the directories of PATH when not, or nothing.
find_command()
{
    case $2 in
        */*)
            [ -f "$2" ] && [ -x "$2" ] && echo "$2"
            return 0
            ;;
    esac
    rest=$1:
    while [ -n "$rest" ]; do
        d=${rest%%:*}
        rest=${rest#*:}
        if [ -n "$d" ] && [ -f "$d/$2" ] && [ -x "$d/$2" ]; then
            echo "$d/$2"
            return 0
        fi
    done
}

# The fields of each desktop file of the directory it runs in, a line each
# apart by tabs: its ID, its directory DIR, and from its group Desktop Entry
# Type, Hidden, NoDisplay, OnlyShowIn, NotShowIn, TryExec, the program of
# Exec and Name, each - when not set.
# shellcheck disable=SC2016 # an awk program
ENTRY='
function v(k) { return (k in key) && key[k] != "" ? key[k] : "-" }
# command(E): the program that the Exec value E runs, its first word past env,
# the options of env and the settings before it, with the escapes and the
# quotes of the Desktop Entry Specification undone; - for none.
function command(e,   s, i, n, c, w, have, inq, skip) {
    s = ""
    n = length(e)
    for (i = 1; i <= n; i++) {
        c = substr(e, i, 1)
        if (c == "\\" && i < n) {
            c = substr(e, ++i, 1)
            if (c == "s" || c == "t" || c == "n" || c == "r")
                c = " "
            else if (c != "\\")
                c = "\\" c
        }
        s = s c
    }
    w = ""
    have = inq = skip = 0
    n = length(s)
    for (i = 1; i <= n + 1; i++) {
        c = i <= n ? substr(s, i, 1) : " "
        if (inq) {
            if (c == "\\" && i < n)
                w = w substr(s, ++i, 1)
            else if (c == "\"")
                inq = 0
            else
                w = w c
            continue
        }
        if (c == "\"") {
            inq = have = 1
            continue
        }
        if (c != " ") {
            w = w c
            have = 1
            continue
        }
        if (!have)
            continue
        if (skip)
            skip = 0
        else if (w == "-u")
            skip = 1
        else if (w != "env" && w !~ /^-/ && w !~ /^[A-Za-z_][A-Za-z0-9_]*=/)
            return w
        w = ""
        have = 0
    }
    return "-"
}
function flush(   id) {
    if (file == "")
        return
    id = substr(file, 3)
    gsub("/", "-", id)
    print id, dir, v("Type"), v("Hidden"), v("NoDisplay"), v("OnlyShowIn"), v("NotShowIn"),
        v("TryExec"), command(key["Exec"]), v("Name")
    split("", key)
}
FNR == 1 {
    flush()
    file = FILENAME
    group = ""
}
{
    sub(/\r$/, "")
    gsub(/\t/, " ")
}
/^[ ]*\[/ {
    group = $0
    sub(/[ ]*$/, "", group)
    next
}
group == "[Desktop Entry]" && /=/ {
    k = $0
    sub(/[ ]*=.*/, "", k)
    sub(/^[ ]*/, "", k)
    if (!(k in key)) {
        val = $0
        sub(/^[^=]*=[ ]*/, "", val)
        sub(/[ ]*$/, "", val)
        key[k] = val
    }
}
END { flush() }'

# shows ONLYSHOWIN NOTSHOWIN: whether an entry with these keys, - when not
# set, is shown in Xfce, the desktop of both sessions of the system.
shows()
{
    case ";$1;" in
        ";-;" | *";XFCE;"*) ;;
        *) return 1 ;;
    esac
    case ";$2;" in
        *";XFCE;"*) return 1 ;;
    esac
    return 0
}

# menu PATH DATA DATADIRS: the menu's lines, from the directory DATA, then
# those of DATADIRS, a list apart by colons; PATH finds the commands. Of the
# files of one ID, the first in the directories' order is the entry.
menu()
{
    dirs=''
    rest=$2:$3:
    while [ -n "$rest" ]; do
        d=${rest%%:*}
        rest=${rest#*:}
        [ -n "$d" ] && [ -d "$d/applications" ] || continue
        case $nl$dirs in *"$nl$d$nl"*) continue ;; esac
        dirs=$dirs$d$nl
        printf 'menudir\t%s\n' "$d"
    done
    printf %s "$dirs" | while IFS= read -r d; do
        (cd "$d/applications" && find -L . -name '*.desktop' ! -path "*$nl*" ! -path "*$tab*" -type f \
            -exec awk -v OFS="$tab" -v dir="$d" "$ENTRY" {} + 2> /dev/null)
    done | awk -F "$tab" '!seen[$1]++' |
        while IFS="$tab" read -r id d type hidden nodisplay only not tryexec cmd name; do
            [ "$type" = Application ] || continue
            state=shown
            if [ "$hidden" = true ]; then
                state=hidden
            elif [ "$nodisplay" = true ]; then
                state=nodisplay
            elif ! shows "$only" "$not"; then
                state=elsewhere
            elif [ "$tryexec" != - ] && [ -z "$(find_command "$1" "$tryexec")" ]; then
                state=tryexec
            fi
            found=''
            [ "$cmd" = - ] || found=$(find_command "$1" "$cmd")
            printf 'entry\t%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$state" "$cmd" "${found:--}" "$d" "$name"
        done
}

# manifest_nix FILE: the name of each package of the manifest that nix-env
# writes in a generation, as `nix-env -q` prints them: the `name` of each set
# of the top list, read with the strings kept apart from the code, so that a
# `name` in a package's meta, a maintainer's among them, is not taken.
manifest_nix()
{
    LC_ALL=C awk '
    { s = s $0 "\n" }
    END {
        gsub(/\\\\/, "\001", s)
        gsub(/\\"/, "\002", s)
        n = split(s, part, "\"")
        depth = 0
        for (i = 1; i < n; i += 2) {
            p = part[i]
            depth += gsub(/[[{]/, "&", p) - gsub(/[]}]/, "&", p)
            if (depth == 2 && p ~ /(^|[^A-Za-z0-9_-])name[ \t\n]*=[ \t\n]*$/)
                print part[i + 1]
        }
    }' "$1"
}

# profile HOME: the lines of the Nix profile of the account whose home is
# HOME and of its packages. The profile is the first link of ~/.nix-profile,
# XDG_STATE_HOME's nix/profile and nix-env's own in ~/.local/state, and its
# generation the last link before the store. A manifest of `nix profile`
# names each package by its first store path, as nix-env names it.
profile()
{
    link=''
    for l in "$1/.nix-profile" "$1/.local/state/nix/profile" "$1/.local/state/nix/profiles/profile"; do
        if [ -L "$l" ]; then
            link=$l
            break
        fi
    done
    if [ -z "$link" ]; then
        printf 'profile\t-\t-\tnone\n'
        return 0
    fi
    gen=$link store=''
    i=0
    while [ $i -lt 20 ] && to=$(readlink "$gen"); do
        case $to in
            /nix/store/*)
                store=$to
                break
                ;;
            /*) gen=$to ;;
            *) gen=${gen%/*}/$to ;;
        esac
        i=$((i + 1))
    done
    if [ -z "$store" ]; then
        state=unknown
    elif [ ! -d "$store" ]; then
        state=gone
    elif [ -f "$store/manifest.nix" ]; then
        state=nix-env
    elif [ -f "$store/manifest.json" ]; then
        state=nix-profile
    else
        state=unknown
    fi
    printf 'profile\t%s\t%s\t%s\n' "$link" "$gen" "$state"
    case $state in
        nix-env) manifest_nix "$store/manifest.nix" ;;
        nix-profile)
            tr -d '\n' < "$store/manifest.json" | grep -o '"storePaths": *\[ *"/nix/store/[^"]*"' |
                sed 's|.*"/nix/store/[^-]*-||; s|"$||'
            ;;
    esac | sort -u | sed "s/^/package$tab/"
}

# programs NAME:HOME 'COMMAND...': the lines of the owner's programs, of the
# account given as account prints it, nothing when there is none.
programs()
{
    if [ -z "$1" ]; then
        printf 'path\t-\nprofile\t-\t-\tnone\n'
        for c in $2; do
            printf 'command\t%s\t-\n' "$c"
        done
        return 0
    fi
    se=$(session_env "${1%%:*}" "${1#*:}")
    path=${se%%"$nl"*}
    data=${se#*"$nl"}
    datadirs=${data#*"$nl"}
    data=${data%%"$nl"*}
    printf 'path\t%s\n' "$path"
    menu "$path" "$data" "$datadirs"
    profile "${1#*:}"
    for c in $2; do
        f=$(find_command "$path" "$c")
        printf 'command\t%s\t%s\n' "$c" "${f:--}"
    done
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
        [ $# -eq 3 ] || usage
        a=$(account "$2")
        list_area home "${a#*:}"
        list_area tailscale /var/lib/tailscale
        list_area rdp /var/lib/rdp
        table
        remote_settings
        programs "$a" "$3"
        ;;
    facts)
        [ $# -eq 5 ] || usage
        facts "$2" "$3" "$4" "$5"
        ;;
    *) usage ;;
esac
