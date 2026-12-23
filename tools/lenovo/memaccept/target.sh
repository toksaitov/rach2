#!/bin/sh
# shellcheck disable=SC2153 # OWNER, BOOT, DATA and the rest come from DIR/state
# target.sh: the machine's half of the memory list's acceptance, which
# accept.sh copies to the machine and runs there as root, one case a call.
#
#   sh target.sh DIR setup OWNER [NODE]
#   sh target.sh DIR workload SECONDS UNITY RIDER CLION [TMPFS CYCLER]
#   sh target.sh DIR stall [SHARE]
#   sh target.sh DIR exhaust ROUNDS
#   sh target.sh DIR data
#   sh target.sh DIR lock
#   sh target.sh DIR client SECONDS
#   sh target.sh DIR enrol ACCOUNT PORT < PASSWORD
#   sh target.sh DIR clock ACCOUNT
#   sh target.sh DIR clean
#   sh target.sh after BOOT DEVICE BLOCKS INODES
#
# DIR is the run's directory, which must be under /data/trial, or on a
# machine with no such volume a path whose last part begins `memaccept-`, and
# which setup makes; it holds this script, view.sh, memload.c, and the runners
# desktop.sh, xtest.py and editor.sh. setup builds memload with the machine's
# compiler and records NODE, what the programs' desktops draw on,
# /dev/dri/renderD128 unless given or `pixman`, and the machine: its kernel,
# Rach2's or Linux's, its owner's account OWNER (`-` for none), its boot,
# memory, swap areas and their priorities, zswap, the kernel's settings, the
# protection of its services and the volume that holds DIR.
#
# Each case prints `memaccept: case N NAME: PASS: FIGURES`, `FAIL: WHY;
# FIGURES` or `INCONCLUSIVE: WHY; FIGURES` as its last line, judged by what
# the kernel counts and logs, never by the clock: kills from the kernel's
# log, which the case copies from
# /dev/kmsg while it runs, deaths from wait(2), swap from /proc/meminfo and
# /proc/swaps, pages from their contents, the lock from debugfs. FIGURES end
# with what the kernel counted over the case: memory's stall time from
# /proc/pressure/memory and /proc/vmstat's counts of reclaim, swap and kills.
# accept.sh adds the probes from outside.
#
#   workload  1: the owner's programs on headless desktops drawn on the GPU,
#             each by its runner, for SECONDS; from the half on, TMPFS MiB
#             in a tmpfs and a cycler of CYCLER MiB beside them, 2048 and 4096
#             unless given. UNITY is the Unity project, RIDER and CLION a
#             solution and a project, or `-` for what each opens by itself.
#             Every program must last to the end, no process be killed, swap
#             be used and the tmpfs read back whole. After 120 s each must
#             have used its minimum processor time, or the run is inconclusive.
#             The programs run in a
#             throwaway view of the owner's home (view.sh), with the loopback
#             interface alone, and no file of the real home may be newer than
#             the case's start at its end. With no owner's account,
#             the tmpfs and the cycler run alone for SECONDS from the start, no
#             process may be killed and the tmpfs must read back whole.
#   stall     2: four disposable workers at oom_score_adj 500 touch a working
#             set of 1.5 times memory, SHARE percent of it, 50 unless given,
#             files each maps from DIR and the rest anonymous, with swap to
#             spare; the kernel must end one, alone, with the reason stall,
#             20 to 40 s after the stall began by the kernel's own line.
#             The load ends at sustained counted pressure or a touch budget
#             when no worker dies. Then four workers write 1.25 times memory
#             once at a pace of 60 s, reading none back, with no death.
#   exhaust   3: a runaway takes memory until the kernel ends it, ROUNDS
#             times; each time it alone dies, by a kill the kernel logs, and
#             the protected services keep their processes.
#   data      4: pages of five kinds (anonymous, shared, memfd, tmpfs, System
#             V) go to swap and come back intact twice; then swapoff takes
#             every area away with every page back intact, and swapon puts
#             the areas back with their priorities, as the case's exit does
#             when it is stopped between the two.
#   lock      5: the longest hold of the big lock that included reclaim or
#             swap since the boot, from /sys/kernel/debug/mem_lock, at most
#             16 ms. Its kernel's counts are those since the boot.
#   client    6: Steam's client, started once on an empty home with the
#             machine's network, for at most SECONDS: the client must reach
#             its sign-in window and then hold a TCP connection over the
#             network. The program that downloads it is 32-bit and the client
#             may be 64-bit, so the two are counted apart. Only the counts
#             are written, and nobody signs in.
#   after     the boot after the run: DIR's volume, whose superblock counts
#             are BLOCKS and INODES on DEVICE, mounted by Rach2's ext2 with
#             no fault found.
#
# enrol starts the run's own remote desktop listener, a second rdpd with the
# installed one's program, options and environment, on 127.0.0.1:PORT, and
# enrols ACCOUNT there alone with the password on standard input, in a file of
# credentials under DIR, so that the installed listener's credentials in
# /var/lib/rdp are never written; accept.sh reaches it through SSH. clock
# waits for ACCOUNT's remote desktop and shows a clock of seconds there, whose
# shell's errors DIR/clock.err keeps, and starts it again when called again;
# clean stops what the run started, the listener and the desktop it made
# among them, unmounts and removes DIR. A case that finds a new session of
# the owner, at the machine or remote, or an event from the machine's own
# keyboard or pointer, stops at once and exits 3; with no owner's account,
# every new session at a seat and every new remote one of an account other
# than root counts as the owner's. Case 1 stops at a window
# that asks for a sign-in, a password or a licence and exits 4; every other
# end exits 0, the verdict being in the last line. A case whose SSH session
# ends, as when the connection is lost, stops within 5 s, and clean stops a
# case that still runs. Each case removes its own scratch on every exit path.
# A case that finds DIR's file system read-only fails, and one that finds it
# so at the start runs nothing.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:/bin:/sbin:/usr/bin:/usr/sbin:$PATH
export PATH
LIMIT_US=16000 # case 5's bound on a hold of the big lock
TITLES='licen[cs]e|activat|sign.?in|log.?in|password|agreement|terms of|subscription|purchase'

say() { echo "memaccept: $*"; }
fail()
{
    echo "memaccept: $*" >&2
    exit 1
}

# meminfo NAME: the field NAME of /proc/meminfo in KiB, 0 when absent.
meminfo() { awk -v n="$1:" '$1 == n { print $2; f = 1 } END { if (!f) print 0 }' /proc/meminfo; }
# vmstat NAME: the count NAME of /proc/vmstat, 0 when absent.
vmstat() { awk -v n="$1" '$1 == n { print $2; f = 1 } END { if (!f) print 0 }' /proc/vmstat; }

# counters: the kernel's counts of memory's stalls, reclaim and swap, as
# NAME=VALUE words: the seconds since the boot, /proc/pressure/memory's some
# and full totals in microseconds, and /proc/vmstat's scans and steals by
# kswapd and by direct reclaim, direct reclaim's stalls, refaults, pages
# swapped in and out, zswap's, and OOM kills. A count the kernel lacks is
# left out.
counters()
{
    {
        echo "up=$(cut -d' ' -f1 /proc/uptime)"
        awk '{ for (i = 2; i <= NF; i++) if ($i ~ /^total=/) print "psi_" $1 "=" substr($i, 7) }' \
            /proc/pressure/memory 2> /dev/null
        awk '$1 ~ /^(pgscan_kswapd|pgscan_direct|pgsteal_kswapd|pgsteal_direct|allocstall_[a-z0-9]+)$/ ||
            $1 ~ /^(workingset_refault_anon|workingset_refault_file|pswpin|pswpout|zswpin|zswpout|oom_kill)$/ {
                print $1 "=" $2 }' /proc/vmstat
    } | tr '\n' ' '
}

# counted BEFORE AFTER: what moved between two readings of counters, as one
# figure; with BEFORE empty, the counts since the boot. allocstall sums
# Linux's counts of each zone.
counted()
{
    awk -v a="$1" -v b="$2" 'BEGIN {
        n = split(a, w, " ")
        for (i = 1; i <= n; i++) { split(w[i], kv, "="); was[kv[1]] = kv[2] }
        n = split(b, w, " ")
        for (i = 1; i <= n; i++) {
            split(w[i], kv, "="); k = kv[1]
            if (k ~ /^allocstall_/) k = "allocstall"
            if (!(k in v)) order[++m] = k
            v[k] += kv[2] - was[kv[1]]
        }
        s = a == "" ? "since the boot, " : ""
        s = s sprintf("over %.0f s", v["up"])
        for (i = 1; i <= m; i++) {
            k = order[i]
            if (k == "up") continue
            if (k ~ /^psi_/) s = s sprintf(", PSI %s %.1f s", substr(k, 5), v[k] / 1000000)
            else s = s sprintf(", %s %.0f", k, v[k])
        }
        print s
    }'
}
# home_of ACCOUNT: ACCOUNT's home, from the system's database or the file.
home_of()
{
    { getent passwd "$1" 2> /dev/null || awk -F: -v a="$1" '$1 == a' /etc/passwd; } | head -n 1 | cut -d: -f6
}

if [ "${1-}" = after ]; then
    [ $# -eq 5 ] || fail "usage: target.sh after BOOT DEVICE BLOCKS INODES"
    boot=$(cat /proc/sys/kernel/random/boot_id)
    if command -v journalctl > /dev/null && journalctl -k -b 0 -q -o cat > /tmp/memaccept-after.$$ 2> /dev/null &&
        [ -s /tmp/memaccept-after.$$ ]; then
        source=journal
    else
        dmesg > /tmp/memaccept-after.$$
        source=dmesg
    fi
    # The ext2 driver logs its check of a volume that was not left valid, then
    # `mounted: BLOCKS blocks of SIZE, INODES inodes`; init logs e2fsck's
    # status for each node it checked.
    awk -v blocks="$4" -v inodes="$5" -v node="$3" '
        /ext2: check: / { check = check (check ? "; " : "") substr($0, index($0, "check: ") + 7) }
        /ext2: .*read-only/ { ro = ro (ro ? "; " : "") substr($0, index($0, "ext2: ") + 6) }
        /ext2: mounted: / {
            if ($0 ~ (" " blocks " blocks of [0-9]+, " inodes " inodes")) {
                found++
                saw = check
                if ($0 ~ /read-only/) ro = ro (ro ? "; " : "") "mounted read-only"
                rofound = ro
            }
            check = ""; ro = ""
        }
        index($0, "e2fsck: " node ": status ") { fsck = $NF }
        END {
            if (!found) { print "FAIL: no mount of " blocks " blocks and " inodes " inodes in the boot'"'"'s log"; exit }
            why = ""
            if (saw != "" && saw != "clean") why = "the check found: " saw
            if (rofound != "") why = why (why ? "; " : "") rofound
            if (fsck != "" && fsck != 0) why = why (why ? "; " : "") "e2fsck status " fsck
            what = (saw == "" ? "valid at the mount, so no check ran" : "check: " saw)
            if (fsck != "") what = what ", e2fsck status " fsck
            print (why ? "FAIL: " why : "PASS: " what)
        }' /tmp/memaccept-after.$$ > /tmp/memaccept-verdict.$$
    verdict=$(cat /tmp/memaccept-verdict.$$)
    rm -f /tmp/memaccept-after.$$ /tmp/memaccept-verdict.$$
    if [ "$boot" = "$2" ]; then
        verdict="FAIL: this is the run's own boot, $boot; read it after the next boot"
    fi
    say "case 4 data, the next boot: $verdict; boot $boot, log from $source"
    exit 0
fi

[ $# -ge 2 ] || fail "usage: target.sh DIR CASE [ARG...]"
DIR=$1 CASE=$2
shift 2
case $DIR:${DIR##*/} in
    /data/trial/?*:* | /?*:memaccept-?*) ;;
    *) fail "the run's directory must be under /data/trial or be named memaccept-NAME: $DIR" ;;
esac
case $DIR in *..* | *' '* | *:*) fail "a plain path, please: $DIR" ;; esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
ML=$DIR/memload
STATE=$DIR/state
# The view's scratch holds copies of sign-ins, so it is beside DIR, which
# accept.sh fetches, and not in it.
VIEW=$DIR.view

# Every program the run starts is as killable as one a person starts from
# the desktop: sshd's protection, which this shell inherits, is not theirs.
echo 0 > /proc/self/oom_score_adj

# kids: what this case started in the background, stopped on every exit.
kids=''
mounts=''
# swapback: the areas case 4 has turned off, as PATH:PRIORITY words.
swapback=''
case_n=''
case_name=''
# viewed: a view of the owner's home is up, or was begun; view_why: what it
# left wrong at its end.
viewed=''
view_why=''
view_figures=''

# swap_on PATH:PRIORITY: turn an area on again at its priority. An area of a
# negative priority had the kernel's own, which swapon without -p gives again.
swap_on()
{
    case ${1#*:} in
        -*) swapon "${1%:*}" ;;
        *) swapon -p "${1#*:}" "${1%:*}" ;;
    esac
}

# shellcheck disable=SC2329 # the traps run it
finish()
{
    rc=$?
    # A second signal, as from clean, does not cut the cleanup short.
    trap - EXIT
    trap '' HUP INT PIPE TERM
    for p in $kids; do kill -TERM "$p" 2> /dev/null; done
    for p in $kids; do wait "$p" 2> /dev/null; done
    view_end
    for m in $mounts; do umount "$m" 2> /dev/null || umount -l "$m" 2> /dev/null; done
    for a in $swapback; do swap_on "$a"; done
    [ "$(cat "$DIR/case.pid" 2> /dev/null)" != $$ ] || rm -f "$DIR/case.pid"
    rm -f "$DIR"/input.*
    [ ! -f "$DIR/owner" ] || rc=3
    exit "$rc"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 141' PIPE
trap 'exit 143' TERM

# view_begin [-e]: make the view of the owner's home, view.sh's `start`, and
# the stamp that `view_end` compares the real home with. The stamp is two
# seconds older than the programs, since a file system may keep whole seconds.
view_begin()
{
    : > "$DIR/stamp-$case_n"
    sleep 2
    viewed=1
    _said=$(sh "$DIR/view.sh" start "$@" "$VIEW" "$OWNER" "$DIR" 2>&1) || {
        view_why=$_said
        return 1
    }
    say "case $case_n: $_said"
}

# view_end: end the view, remove its scratch and compare the real home with
# the case's start: view_figures, and view_why when something is wrong. The
# names of the files written are in DIR/written-N, their count in the output.
view_end()
{
    [ -n "$viewed" ] || return 0
    _said=$(sh "$DIR/view.sh" stop "$VIEW" 2>&1) || view_why="${view_why:+$view_why; }$_said"
    viewed=''
    view_figures=$_said
    if _said=$(sh "$DIR/view.sh" written "$OWNER" "$DIR/stamp-$case_n" "$DIR/written-$case_n" 2>&1); then
        :
    else
        [ ! -f "$DIR/owner" ] || _said="$_said, which the owner's own session may have written"
        view_why="${view_why:+$view_why; }$_said"
    fi
    say "case $case_n: $view_figures"
    say "case $case_n: $_said"
    view_figures="$view_figures; $_said"
}

# bg COMMAND...: start COMMAND in the background and keep its pid in kids;
# the pid is left in BG.
bg()
{
    "$@" &
    BG=$!
    kids="$kids $BG"
}

# unkid PID: PID has ended or been stopped; leave it out of kids. Its
# variables are its own, since the callers keep a pid in p.
unkid()
{
    _left=''
    for _kid in $kids; do [ "$_kid" = "$1" ] || _left="$_left $_kid"; done
    kids=$_left
}

# owner_sessions: the sessions of the owner's account that are remote or at
# a seat; runuser's sessions are neither. With no owner's account, as on a
# Linux the owner keeps beside Rach2, every session at a seat, and every
# remote one of an account other than root, whose remote sessions are the
# run's own.
owner_sessions()
{
    command -v loginctl > /dev/null || return 0
    loginctl list-sessions --no-legend 2> /dev/null | awk '{ print $1, $2 }' |
        while read -r s u; do
            [ -z "${OWNER_UID-}" ] || [ "$u" = "$OWNER_UID" ] || continue
            r=$(loginctl show-session "$s" -p Remote --value 2> /dev/null)
            seat=$(loginctl show-session "$s" -p Seat --value 2> /dev/null)
            if [ -n "$seat" ] || { [ "$r" = yes ] && { [ -n "${OWNER_UID-}" ] || [ "$u" != 0 ]; }; }; then
                echo "$s"
            fi
        done
}

# watch: every 5 s, look for a session of the owner that setup did not see,
# or an event from a keyboard or pointer of the machine's own, and see that
# the case's parent, the SSH session that started it, is still there. On a
# session of the owner or an event, write DIR/owner and end this case; on a
# lost parent, end the run's memload processes and this case, so that no case
# goes on after its connection ends. When the case itself was killed, end its
# view, its memload processes and the rest of its process group, which would
# keep its connection open; clean then removes what is left. A reader of each
# input device keeps its first event in DIR/input.N; a device another program
# grabs gives none.
watch()
{
    main=$$ parent=$PPID
    _i=0
    for _d in /dev/input/by-path/*-event-kbd /dev/input/by-path/*-event-mouse; do
        [ -c "$_d" ] || continue
        _i=$((_i + 1))
        rm -f "$DIR/input.$_i"
        dd if="$_d" of="$DIR/input.$_i" bs=4096 count=1 2> /dev/null &
        kids="$kids $!"
    done
    (
        while :; do
            sleep 5
            if ! kill -0 "$main" 2> /dev/null; then
                pkill -TERM -f "^$ML " 2> /dev/null
                echo "memaccept: the case at pid $main was killed" >&2
                [ ! -d "$VIEW" ] || sh "$DIR/view.sh" stop "$VIEW" > "$DIR/killed.log" 2>&1
                pkill -TERM -g 0
                exit 0
            fi
            if ! kill -0 "$parent" 2> /dev/null; then
                pkill -TERM -f "^$ML " 2> /dev/null
                kill -TERM "$main"
                exit 0
            fi
            for s in $(owner_sessions); do
                case " $OWNER_SESSIONS " in *" $s "*) continue ;; esac
                echo "$s" > "$DIR/owner"
                echo "memaccept: the owner connected, in session $s; the run stops and leaves the machine to them" >&2
                kill -TERM "$main"
                exit 0
            done
            for f in "$DIR"/input.*; do
                [ -s "$f" ] || continue
                echo console > "$DIR/owner"
                echo "memaccept: the machine's keyboard or pointer was used; the run stops and leaves the machine to the owner" >&2
                kill -TERM "$main"
                exit 0
            done
        done
    ) &
    kids="$kids $!"
}

# rofs: the mount point of DIR's file system when it is mounted read-only,
# as ext2 makes itself after a failed write; nothing while it takes writes.
rofs()
{
    awk -v d="$DIR/" '{ m = $2 == "/" ? "/" : $2 "/" }
        index(d, m) == 1 && length(m) > best { best = length(m); o = "," $4 ","; mp = $2 }
        END { if (index(o, ",ro,")) print mp }' /proc/mounts
}

# begin N NAME: start case N: its kernel log, its marker and the watch. A
# file system gone read-only ends the case at once, since it keeps no record.
begin()
{
    case_n=$1 case_name=$2
    ro=$(rofs)
    if [ -n "$ro" ]; then
        verdict "$ro is read-only, so the case can keep no record" "nothing was started"
        exit 1
    fi
    # shellcheck disable=SC1090 # the run's own record
    . "$STATE"
    KMSG=$DIR/kmsg-$case_n.log
    : > "$KMSG"
    bg "$ML" kmsg "$KMSG"
    sleep 1
    echo "memaccept: case $case_n: begin" > /dev/kmsg
    echo $$ > "$DIR/case.pid"
    watch
    COUNTS0=$(counters)
    say "case $case_n $case_name: begin at $(date '+%Y-%m-%d %H:%M:%S %z')"
}

# klog: the kernel's records since this case began, as `SECONDS TEXT`, the
# seconds those of the kernel's clock.
klog()
{
    awk -v mark="memaccept: case $case_n: begin" '
        { i = index($0, ";"); if (!i) next; split(substr($0, 1, i - 1), h, ","); text = substr($0, i + 1) }
        text == mark { on = 1; n = 0 }
        on { line[++n] = sprintf("%.6f %s", h[3] / 1000000, text) }
        END { for (i = 1; i <= n; i++) print line[i] }' "$KMSG"
}

# settle TEXT: write the marker TEXT to the kernel's log and wait, up to
# 30 s, until the case's copy of the log holds it, and so every record the
# kernel logged before it.
settle()
{
    echo "$1" > /dev/kmsg
    _n=0
    until klog | tail -n 50 | grep -q -F "$1"; do
        _n=$((_n + 1))
        [ $_n -lt 30 ] || break
        sleep 1
    done
}

# verdict WHY FIGURES [inconclusive]: the case's last line, PASS when WHY
# is empty and the file system of DIR still takes writes. FIGURES end with
# what the kernel counted since COUNTS0, or since the boot when that is
# empty, until COUNTS1 when the case read it.
verdict()
{
    ro=$(rofs)
    [ -z "$ro" ] || set -- "$ro went read-only${1:+; $1}" "$2"
    [ -z "${COUNTS0+set}" ] || set -- "$1" "$2; kernel: $(counted "$COUNTS0" "${COUNTS1:-$(counters)}")" "${3:-}"
    if [ -z "$1" ]; then
        say "case $case_n $case_name: PASS: $2"
    elif [ "${3:-}" = inconclusive ] && [ -z "$ro" ]; then
        say "case $case_n $case_name: INCONCLUSIVE: $1; $2"
    else
        say "case $case_n $case_name: FAIL: $1; $2"
    fi
}

# kills SINCE: the kernel's OOM kills logged after the kernel second SINCE,
# one `SECONDS PID COMM LINE` each: Rach2's `killed pid N (COMM)` and Linux's
# `Killed process N (COMM)`.
kills()
{
    klog | awk -v t="${1:-0}" '$1 >= t && / (killed pid|Killed process) [0-9]+/ {
        line = $0; sub(/^[^ ]+ /, "", line)
        match(line, / (killed pid|Killed process) [0-9]+/); pid = substr(line, RSTART, RLENGTH)
        sub(/.* /, "", pid)
        comm = "?"; if (match(line, /\([^)]*\)/)) comm = substr(line, RSTART + 1, RLENGTH - 2)
        print $1, pid, comm, line }'
}

# faults SINCE: the kernel's lines after SINCE that end a process for a bad
# access, which a refused allocation must never cause.
faults() { klog | awk -v t="${1:-0}" '$1 >= t && /fault: killing pid/'; }

# services: `NAME PID ADJ` for each protected service that runs. A name is
# the kernel's, cut to 15 characters: journald's is systemd-journal.
services()
{
    for n in sshd dropbear rdpd systemd-journal tailscaled; do
        for p in $(pgrep -x "$n" 2> /dev/null); do
            [ "$(awk '{ print $4 }' "/proc/$p/stat" 2> /dev/null)" = 1 ] || continue
            echo "$n $p $(cat "/proc/$p/oom_score_adj" 2> /dev/null)"
        done
    done
}

# ---------------------------------------------------------------- setup ----

do_setup()
{
    [ $# -eq 1 ] || [ $# -eq 2 ] || fail "usage: target.sh DIR setup OWNER [NODE]"
    [ -f "$DIR/memload.c" ] || fail "no $DIR/memload.c: accept.sh copies it first"
    chmod 755 "$DIR"
    cc=''
    for c in cc gcc tcc; do
        command -v "$c" > /dev/null && cc=$c && break
    done
    [ -n "$cc" ] || fail "no C compiler on the machine"
    # TinyCC on Rach2 links only static programs.
    "$cc" -O2 -o "$ML" "$DIR/memload.c" 2> "$DIR/cc.err" ||
        "$cc" -O2 -static -o "$ML" "$DIR/memload.c" 2>> "$DIR/cc.err" ||
        fail "memload did not build with $cc: $(cat "$DIR/cc.err")"
    grep -q ' /sys/kernel/debug ' /proc/mounts || {
        mount -t debugfs debugfs /sys/kernel/debug && echo "$DIR" > "$DIR/debugfs"
    }
    owner=$1 owner_uid='' node=${2:-/dev/dri/renderD128}
    if [ "$owner" != - ]; then
        owner_uid=$(id -u "$owner") || fail "no account $owner"
        OWNER_UID=$owner_uid
        command -v runuser > /dev/null && ! runuser -u "$owner" -- test -x "$DIR" &&
            fail "$owner cannot reach $DIR, where the programs' runners write; let others search /data/trial"
    fi
    owner_sessions=$(owner_sessions | tr '\n' ' ')
    # The volume that holds DIR: the mount with the longest prefix of it.
    # shellcheck disable=SC2046 # the device and its mount point are words
    set -- $(awk -v d="$DIR/" '{ m = $2 == "/" ? "/" : $2 "/" }
        index(d, m) == 1 && length(m) > best { best = length(m); dev = $1; mp = $2 }
        END { print dev, mp }' /proc/mounts)
    data=${1-} mp=${2-}
    [ -n "$data" ] || fail "no file system holds $DIR"
    # The superblock's inode and block counts, the 1st and 2nd words at 1024.
    # shellcheck disable=SC2046 # the two counts are words
    set -- $(dd if="$data" bs=1024 skip=1 count=1 2> /dev/null | od -An -tu4 -N8)
    blocks=${2-} inodes=${1-}
    case $(uname -v) in *Rach2*) kernel=rach2 ;; *) kernel=linux ;; esac
    release=$(cat /etc/rach2/release 2> /dev/null | tr '\n' ' ')
    [ -n "$release" ] || release=$(sed -n 's/^PRETTY_NAME="*\([^"]*\)"*$/\1/p' /etc/os-release 2> /dev/null)
    {
        echo "KERNEL=$kernel"
        echo "OWNER=$owner"
        echo "OWNER_UID=$owner_uid"
        echo "NODE=$node"
        echo "OWNER_SESSIONS='$owner_sessions'"
        echo "BOOT=$(cat /proc/sys/kernel/random/boot_id)"
        echo "DATA=$data DATA_BLOCKS=$blocks DATA_INODES=$inodes"
        echo "MEM_KIB=$(meminfo MemTotal)"
    } > "$STATE"
    say "setup: built memload with $cc"
    say "setup: kernel: $kernel: $(uname -r -v); release: $release"
    say "setup: boot: $(cat /proc/sys/kernel/random/boot_id): $(cat /proc/cmdline)"
    say "setup: memory: MemTotal $(meminfo MemTotal) kB, MemAvailable $(meminfo MemAvailable) kB, SwapTotal $(meminfo SwapTotal) kB, SwapFree $(meminfo SwapFree) kB"
    tail -n +2 /proc/swaps | while read -r dev type size used prio; do
        say "setup: swap: $dev $type $size kB, $used kB used, priority $prio"
    done
    for f in /sys/module/zswap/parameters/*; do
        [ -r "$f" ] && say "setup: zswap: ${f##*/} $(cat "$f")"
    done
    for s in swappiness page-cluster watermark_scale_factor overcommit_memory min_free_kbytes; do
        f=/proc/sys/vm/$(echo $s | tr - _)
        [ -r "$f" ] || f=/proc/sys/vm/$s
        [ -r "$f" ] && say "setup: vm.$s $(cat "$f")"
    done
    services | while read -r n p a; do say "setup: service $n pid $p oom_score_adj $a"; done
    say "setup: volume: $data at $mp, $blocks blocks, $inodes inodes"
    say "setup: owner: $owner${owner_uid:+, uid $owner_uid}; sessions of the owner now: ${owner_sessions:-none}"
    killers=$(for k in systemd-oomd earlyoom nohang; do pgrep -x "$k" > /dev/null && printf ' %s' "$k"; done)
    say "setup: killers in user space:${killers:- none}"
    say "setup: kernel's counts: $(counted '' "$(counters)")"
    [ -r /sys/kernel/debug/mem_lock ] && sed 's/^/memaccept: setup: mem_lock: /' /sys/kernel/debug/mem_lock
    [ "$(meminfo SwapTotal)" -gt 0 ] || say "setup: warning: no swap is on"
}

# ------------------------------------------------------------- case 1 ----

# sample FILE: every 5 s, the kernel's second and the memory's figures.
sample()
{
    while :; do
        echo "$(cut -d' ' -f1 /proc/uptime) $(meminfo MemAvailable) $(meminfo SwapTotal) $(meminfo SwapFree) $(meminfo Shmem) $(meminfo Zswap) $(vmstat pswpout) $(vmstat zswpout) $(vmstat oom_kill)"
        sleep 5
    done > "$1"
}

# space: the MiB free on DIR's file system.
space() { df -Pk "$DIR" | awk 'NR == 2 { print int($4 / 1024) }'; }

# runs: what stands against starting the owner's programs named: a tool this
# machine lacks, or one of them that runs already.
runs()
{
    _missing='' _why=''
    for _c in labwc Xwayland python3 runuser nsenter unshare; do
        command -v "$_c" > /dev/null || _missing="${_missing:+$_missing, }$_c"
    done
    [ -z "$_missing" ] || _why="no $_missing: this machine has no desktop to run the programs on"
    for _p in "$@"; do
        ! pgrep -u "$OWNER_UID" -f "$_p" > /dev/null || _why="${_why:+$_why; }the owner's $_p runs already"
    done
    echo "$_why"
}

# prompts OUT: the titles of OUT's desktop's windows that ask for a sign-in,
# a password, a licence or terms.
prompts()
{
    sh "$DIR/view.sh" in "$VIEW" sh "$DIR/desktop.sh" -x "$1" python3 "$DIR/xtest.py" windows 2> /dev/null |
        cut -d' ' -f6- | grep -i -E "$TITLES"
}

# workload_cpu OUT: each program's processor seconds, including its session's
# live processes and the children they have waited for. The session starts
# with the program, after the compositor and the graphics probe have started.
workload_cpu()
{
    hz=$(getconf CLK_TCK) || return 1
    cat /proc/[0-9]*/stat 2> /dev/null |
        awk -v hz="$hz" -v dir="$1" '
            BEGIN {
                n = split("unity rider clion steam", apps)
                for (i = 1; i <= n; i++) {
                    f = dir "/" apps[i] "/program.pid"
                    if ((getline sid < f) > 0 && sid > 0) name[sid] = apps[i]
                    close(f)
                }
            }
            {
                pid = $1; sub(/^.*\) /, "")
                parent[pid] = $2; session[pid] = $4
                ticks[pid] = $12 + $13 + $14 + $15
            }
            END {
                for (pid in ticks) {
                    p = pid
                    while (p > 1 && !(session[p] in name) && p in parent && parent[p] != p) p = parent[p]
                    if (session[p] in name) total[name[session[p]]] += ticks[pid]
                }
                for (i = 1; i <= n; i++) printf "%s %.2f\n", apps[i], total[apps[i]] / hz
            }'
}

do_workload()
{
    [ $# -eq 4 ] || [ $# -eq 6 ] || fail "usage: target.sh DIR workload SECONDS UNITY RIDER CLION [TMPFS CYCLER]"
    seconds=$1 unity=$2 rider=$3 clion=$4 tmpfs_mib=${5:-2048} cycler_mib=${6:-4096}
    begin 1 workload
    w=$DIR/w
    mkdir -p "$w" && chmod 755 "$w"
    # With no owner's account, the loads run alone, from the start.
    alone=''
    [ "$OWNER" != - ] || alone=1
    why=''
    [ -n "$alone" ] || why=$(runs rider clion Unity steam)
    [ "$unity" != - ] || unity=$(home_of "$OWNER")/Ball
    # A project elsewhere would be read only, and is no part of the view.
    [ -n "$alone" ] || for p in "$unity" "$rider" "$clion"; do
        case $p in - | "$(home_of "$OWNER")"/?*) ;; *) why="${why:+$why; }$p is not in the owner's home" ;; esac
        case $p in *..*) why="${why:+$why; }a plain path, please: $p" ;; esac
    done
    [ -n "$alone" ] || [ "$(space)" -ge 4096 ] || why="${why:+$why; }$(space) MiB free for the view's scratch, which needs 4096"
    [ -n "$why" ] || [ -n "$alone" ] || view_begin "$unity" || why=$view_why
    if [ -n "$why" ]; then
        verdict "$why" "nothing was started"
        return 0
    fi
    kill0=$(vmstat oom_kill)
    t0=$(cut -d' ' -f1 /proc/uptime)
    bg sample "$w/samples"
    half=$((seconds / 2)) heavy='' prompt='' asks='' looks=0 full='' elapsed=0 cycler='' cpu_checked='' idle=''
    if [ -n "$alone" ]; then
        half=0
        say "case 1: no owner's account: the loads alone, for $seconds s"
    else
        # Each program on a desktop of its own, as #6605's and #6606's runners
        # start them, with the view's copy of the account's settings and
        # licences.
        bg sh "$DIR/view.sh" in "$VIEW" sh "$DIR/editor.sh" -n "$NODE" -c 'New Scene' "$OWNER" "$unity" "$w/unity" "$seconds" > "$w/unity.log" 2>&1
        unity_pid=$BG
        set -- rider
        [ "$rider" = - ] || set -- rider "$rider"
        bg sh "$DIR/view.sh" in "$VIEW" sh "$DIR/desktop.sh" -n "$NODE" "$OWNER" "$w/rider" $((seconds + 300)) "$@" > "$w/rider.log" 2>&1
        rider_pid=$BG
        set -- clion
        [ "$clion" = - ] || set -- clion "$clion"
        bg sh "$DIR/view.sh" in "$VIEW" sh "$DIR/desktop.sh" -n "$NODE" "$OWNER" "$w/clion" $((seconds + 300)) "$@" > "$w/clion.log" 2>&1
        clion_pid=$BG
        bg sh "$DIR/view.sh" in -s "$VIEW" sh "$DIR/desktop.sh" -n "$NODE" "$OWNER" "$w/steam" $((seconds + 300)) steam > "$w/steam.log" 2>&1
        steam_pid=$BG
        say "case 1: unity $unity_pid, rider $rider_pid, clion $clion_pid, steam $steam_pid, for $seconds s"
    fi
    while [ "$elapsed" -lt "$seconds" ] || [ -n "$asks" ]; do
        if [ -z "$heavy" ] && [ "$elapsed" -ge "$half" ]; then
            heavy=1
            say "case 1: filler at $(date +%s.%N)"
            mkdir -p "$w/tmpfs"
            mount -t tmpfs -o size=$((tmpfs_mib + 152))m memaccept "$w/tmpfs" && mounts="$w/tmpfs $mounts"
            "$ML" fill "$w/tmpfs/fill" "$tmpfs_mib" 11 > "$w/tmpfs.out" 2>&1
            bg "$ML" cycle "$cycler_mib" 0 > "$w/cycler.out" 2>&1
            cycler=$BG
            say "case 1: from $elapsed s: $tmpfs_mib MiB in a tmpfs and a cycler of $cycler_mib MiB, pid $cycler"
        fi
        # A wait, which the watcher's TERM ends at once, as a sleep's would
        # not.
        delay=30
        if [ -z "$alone$cpu_checked" ] && [ "$elapsed" -lt 120 ] && [ "$elapsed" -gt 90 ]; then
            delay=$((120 - elapsed))
        fi
        bg sleep "$delay"
        wait "$BG"
        unkid "$BG"
        # By the clock, since the fill and the checks for prompts take time
        # of their own, and the programs' desktops end at SECONDS + 300 by it.
        elapsed=$(awk -v t0="$t0" '{ printf "%d", $1 - t0 }' /proc/uptime)
        [ -z "$alone" ] || continue
        if [ -z "$cpu_checked" ] && [ "$elapsed" -ge 120 ]; then
            cpu_checked=1
            workload_cpu "$w" > "$w/program-cpu.txt" || idle='unity, rider, clion, steam'
            while read -r app used; do
                case $app in rider | clion) minimum=20 ;; *) minimum=10 ;; esac
                say "case 1: at $elapsed s: $app used $used processor s (minimum $minimum)"
                awk -v used="$used" -v min="$minimum" 'BEGIN { exit !(used >= min) }' || idle="${idle:+$idle, }$app"
            done < "$w/program-cpu.txt"
            if [ -n "$idle" ]; then
                say "case 1: $idle did not compute enough; the run does not count"
                break
            fi
        fi
        # Steam's client shows its sign-in window for 5 s as it starts offline,
        # and longer under load, so a window asks once five looks in a row,
        # two minutes, have found it.
        seen=''
        for d in rider clion steam; do
            t=$(prompts "$w/$d" | head -n 1)
            [ -z "$t" ] || seen="$d: $t"
        done
        [ "$seen" = "$asks" ] || looks=0
        looks=$((looks + 1)) asks=$seen
        [ -z "$asks" ] || say "case 1: at $elapsed s a window with the title of a question, look $looks of 5: $asks"
        [ -z "$asks" ] || [ "$looks" -lt 5 ] || prompt=$asks
        if [ -n "$prompt" ]; then
            say "case 1: a window asks for what nobody types: $prompt; the run stops"
            break
        fi
        if [ "$(space)" -lt 1024 ]; then
            full="the view's scratch left $(space) MiB free"
            break
        fi
    done
    # A desktop's env file stays while its program runs, and editor.sh notes
    # the editor's nodes at the end only while it runs.
    alive='' dead=''
    [ -n "$alone" ] || for d in rider clion steam; do
        if [ -s "$w/$d/env" ]; then alive="$alive $d"; else dead="$dead $d"; fi
        : > "$w/$d/stop" 2> /dev/null
    done
    if [ -n "$cycler" ]; then
        kill -TERM "$cycler" 2> /dev/null
        wait "$cycler"
        cycler_rc=$?
        unkid "$cycler"
        tmpfs_check=$("$ML" check "$w/tmpfs/fill" "$tmpfs_mib" 11 2>&1)
        umount "$w/tmpfs" && mounts=''
    fi
    statuses=none
    if [ -z "$alone" ]; then
        [ -z "$prompt$full$idle" ] || kill -TERM "$unity_pid" 2> /dev/null
        [ -z "$idle" ] || kill -TERM "$rider_pid" "$clion_pid" "$steam_pid" 2> /dev/null
        for p in $unity_pid $rider_pid $clion_pid $steam_pid; do
            wait "$p"
            eval "rc_$p=\$?"
            unkid "$p"
        done
        if grep -q '^at the end:' "$w/unity/nodes.txt" 2> /dev/null; then alive="$alive unity"; else dead="$dead unity"; fi
        # Keep the editor's last picture of its run and leave out the rest.
        rm -f "$w"/unity/shot-[0-9]*.png
        statuses="unity $(eval echo "\$rc_$unity_pid"), rider $(eval echo "\$rc_$rider_pid"), clion $(eval echo "\$rc_$clion_pid"), steam $(eval echo "\$rc_$steam_pid")"
    fi
    t1=$(cut -d' ' -f1 /proc/uptime)
    settle "memaccept: case 1: end"
    # The comparison reads every inode of the home, so it comes after the
    # figures of the load.
    COUNTS1=$(counters)
    kills=$(kills 0)
    faults=$(faults 0)
    peak=$(awk '$3 - $4 > m { m = $3 - $4 } END { print m + 0 }' "$w/samples")
    first=$(head -n 1 "$w/samples")
    last=$(tail -n 1 "$w/samples")
    pswp=$(($(echo "$last" | cut -d' ' -f7) - $(echo "$first" | cut -d' ' -f7)))
    zswp=$(($(echo "$last" | cut -d' ' -f8) - $(echo "$first" | cut -d' ' -f8)))
    why=''
    [ -z "$prompt" ] || why="a prompt: $prompt"
    [ -z "$full" ] || why="${why:+$why; }$full"
    [ -z "$dead" ] || why="${why:+$why; }ended before the end:$dead"
    case "$statuses" in *' '[1-9]*) why="${why:+$why; }a runner's status was not 0: $statuses" ;; esac
    [ -z "$kills" ] || why="${why:+$why; }the kernel killed: $(echo "$kills" | awk '{ printf "%s%s (%s)", s, $2, $3; s = ", " }')"
    [ -z "$faults" ] || why="${why:+$why; }bad-access kills: $(echo "$faults" | wc -l)"
    [ "$(vmstat oom_kill)" -eq "$kill0" ] || why="${why:+$why; }oom_kill counted $(($(vmstat oom_kill) - kill0))"
    # The loads alone need not reach swap: they take 6 GiB.
    [ -n "$alone" ] || { [ "$peak" -gt 0 ] && [ $((pswp + zswp)) -gt 0 ]; } || why="${why:+$why; }swap was not used"
    if [ -n "$heavy" ]; then
        case "$tmpfs_check" in *' 0 bad'*) ;; *) why="${why:+$why; }the tmpfs did not read back whole: $tmpfs_check" ;; esac
        [ "$cycler_rc" = 0 ] || why="${why:+$why; }the cycler's status was $cycler_rc"
    fi
    figures="$(awk "BEGIN { printf \"%.0f\", $t1 - $t0 }") s; alive at the end:${alive:- none}; runners: $statuses"
    [ -z "$alone" ] || figures="$(awk "BEGIN { printf \"%.0f\", $t1 - $t0 }") s of the loads alone, with no programs"
    figures="$figures; swap in use at most $peak kB, pswpout +$pswp, zswpout +$zswp; least MemAvailable $(awk 'NR == 1 || $2 < m { m = $2 } END { print m + 0 }' "$w/samples") kB"
    [ -z "$heavy" ] || figures="$figures; cycler: $(tail -n 1 "$w/cycler.out" | sed 's/^memload: cycle: result: //'); tmpfs: ${tmpfs_check#memload: check: }"
    view_end
    [ -z "$view_why" ] || why="${why:+$why; }$view_why"
    [ -n "$alone" ] || figures="$figures; $view_figures"
    if [ -n "$idle" ] && [ -z "$view_why$kills$faults" ]; then
        verdict "$idle did not compute enough; the run does not count" "$figures" inconclusive
    else
        verdict "$why" "$figures"
    fi
    [ -z "$prompt" ] || exit 4
}

# ------------------------------------------------------------- case 6 ----

# connected CLASS: the number of TCP connections over the network, the
# loopback's left out, that the owner's processes named steam whose program is
# of the ELF class CLASS, 1 for 32-bit and 2 for 64-bit, hold established, and
# nothing else about them.
connected()
{
    for _p in $(pgrep -u "$OWNER_UID" -x steam); do
        [ "$(od -An -tu1 -j4 -N1 "/proc/$_p/exe" 2> /dev/null | tr -d ' ')" = "$1" ] || continue
        find "/proc/$_p/fd" -printf '%l\n' 2> /dev/null | sed -n 's/^socket:\[\([0-9]*\)\]$/socket \1/p'
    done | cat - /proc/net/tcp /proc/net/tcp6 2> /dev/null | awk '
        $1 == "socket" { held[$2] = 1; next }
        $4 == "01" && $10 in held {
            split($3, at, ":")
            if (at[1] ~ /7F$/ && (length(at[1]) == 8 || at[1] ~ /^0000000000000000FFFF0000/)) next
            if (at[1] == "00000000000000000000000001000000") next
            n++
        }
        END { print n + 0 }'
}

do_client()
{
    [ $# -eq 1 ] || fail "usage: target.sh DIR client SECONDS"
    seconds=$1
    begin 6 client
    why=''
    if [ "$OWNER" = - ]; then
        why="no owner's account to start Steam in"
    else
        why=$(runs steam)
        command -v steam > /dev/null || why="${why:+$why; }no steam on this machine"
    fi
    [ -n "$why" ] || view_begin -e || why=$view_why
    if [ -n "$why" ]; then
        verdict "$why" "nothing was started"
        return 0
    fi
    c=$DIR/c
    mkdir -p "$c" && chmod 755 "$c"
    bg sh "$DIR/view.sh" in "$VIEW" sh "$DIR/desktop.sh" -n "$NODE" "$OWNER" "$c/steam" $((seconds + 300)) steam \
        > "$c/steam.log" 2>&1
    steam_pid=$BG
    say "case 6: steam $steam_pid on an empty home, for at most $seconds s"
    t0=$(cut -d' ' -f1 /proc/uptime)
    elapsed=0 updating=0 window='' readings='' n=0
    # Six readings of ten seconds follow the sign-in window's opening.
    while [ "$elapsed" -lt "$seconds" ] && [ "$n" -lt 6 ] && kill -0 "$steam_pid" 2> /dev/null; do
        bg sleep 10
        wait "$BG"
        unkid "$BG"
        elapsed=$(awk -v t0="$t0" '{ printf "%d", $1 - t0 }' /proc/uptime)
        now=$(connected 1)
        if [ -n "$window" ]; then
            readings="$readings $now+$(connected 2)"
            n=$((n + 1))
        else
            [ "$now" -le "$updating" ] || updating=$now
            [ -z "$(prompts "$c/steam")" ] || window=$elapsed
        fi
    done
    : > "$c/steam/stop" 2> /dev/null
    wait "$steam_pid"
    rc=$?
    unkid "$steam_pid"
    settle "memaccept: case 6: end"
    most=$(echo "$readings" | tr ' ' '\n' | awk -F+ '$1 + $2 > m { m = $1 + $2 } END { print m + 0 }')
    [ -n "$window" ] || why="no sign-in window in $elapsed s"
    [ -z "$window" ] || [ "$most" -gt 0 ] || why="the client held no connection with its sign-in window open"
    [ "$rc" = 0 ] || why="${why:+$why; }the runner's status was $rc"
    [ -z "$(faults 0)" ] || why="${why:+$why; }bad-access kills: $(faults 0 | wc -l)"
    view_end
    [ -z "$view_why" ] || why="${why:+$why; }$view_why"
    verdict "$why" "established connections: at most $updating of the 32-bit updater's before the sign-in window, which came at ${window:-no} s; then, 32-bit+64-bit,$readings; $view_figures"
}

# ------------------------------------------------------------- case 2 ----

# load_case NAME TOTAL FILE HOT SECONDS FIRST: run memload's load of four
# workers at 500, FILE percent of their memory files in DIR, into
# DIR/NAME.out; LOAD_S is the kernel's second of the load's start, LOAD_T0
# that of its touches' start.
load_case()
{
    echo "memaccept: case 2: $1" > /dev/kmsg
    "$ML" load "$DIR" "$2" "$3" "$4" 4 500 "$5" "$6" > "$DIR/$1.out" 2>&1 &
    p=$!
    kids="$kids $p"
    wait "$p"
    LOAD_RC=$?
    unkid "$p"
    settle "memaccept: case 2: $1: end"
    LOAD_S=$(klog | awk -v m="memaccept: case 2: $1" 'substr($0, index($0, " ") + 1) == m { t = $1 } END { print t + 0 }')
    LOAD_T0=$(klog | awk -v s="$LOAD_S" '$1 >= s && /memaccept: load: touching$/ { t = $1 } END { print t + 0 }')
}

# stalled SINCE [KILL]: the last stall line since SINCE, at or before KILL
# when given. Print the seconds from the start of the stall to KILL (or the
# line itself when omitted), and the line's `held N s`. Nothing when the
# kernel logged none.
stalled()
{
    klog | awk -v s="$1" -v k="${2:-}" '$1 >= s && (k == "" || $1 <= k) && /oom: stall: / && match($0, /held [0-9]+ s/) {
        n = substr($0, RSTART + 5) + 0; r = sprintf("%.1f %d", (k == "" ? $1 : k) - $1 + n, n) }
        END { if (r != "") print r }'
}

# judge_stall FILE KILLS: judge the stall load of FILE percent files from its
# output, DIR/stall.out, and the case's copy of the kernel's log, KILLS being
# what oom_kill counted over it: `why` is empty when it passed, and `killed`
# says what was killed and when.
#
# The kernel's line gives its held time and the time of the kill. A load
# without a kill has its own evidence: weighted full PSI and reactivations
# continuously counted by memload, with no streaming swap progress. When
# those do not reach the rule's time, four touches per page of the working
# set (in aggregate) give the load repeated chances to bring in its files.
# Exhausting that budget alone leaves the case inconclusive.
judge_stall()
{
    deaths=$(grep 'load: died:' "$DIR/stall.out")
    kills=$(kills "$LOAD_S")
    nkills=$(printf '%s' "$kills" | grep -c .)
    workers=$(awk '/load: worker [0-9]+ pid/ { printf "%s ", $NF }' "$DIR/stall.out")
    victim=$(echo "$kills" | head -n 1)
    vpid=$(echo "$victim" | cut -d' ' -f2)
    after=$(echo "$victim" | awk -v t="$LOAD_T0" '{ printf "%.1f", $1 - t }')
    # SwapFree at the last reading before the death, the fill's own as
    # second 0, or the first after it for a death while filling.
    swap_at=$(awk -v d="$(echo "$deaths" | head -n 1 | sed -n 's/.* at \([0-9]*\) s$/\1/p')" '
        /load: filled:/ { s = 0 }
        /load: at [0-9]+ s:/ { s = $4 + 0 }
        /load: (filled|at [0-9]+ s):/ { if (d == "" || s < d + 0 || last == "") last = $0 }
        END { n = split(last, w, " "); print w[n - 1] + 0 }' "$DIR/stall.out")
    why='' inconclusive=''
    killed='killed nothing'
    outcome=$(sed -n 's/^memload: load: stall stop: //p' "$DIR/stall.out" | tail -n 1)
    if [ -z "$deaths" ] && [ "$nkills" -eq 0 ] && [ "$2" -eq 0 ]; then
        if [ "${LOAD_RC:-0}" -ne 0 ] || ! grep -q 'load: result:' "$DIR/stall.out"; then
            why="the stall load did not complete"
        elif [ -n "$(stalled "$LOAD_S")" ]; then
            why="the kernel logged a sustained stall but killed no worker"
        else
            case $outcome in
                'sustained pressure,'*) why="the rule missed a sustained stall: $outcome" ;;
                'touch budget,'*) inconclusive="the load never showed sustained stall pressure: $outcome" ;;
                *) why="the stall load gave no stopping count" ;;
            esac
        fi
        return
    fi
    [ "${LOAD_RC:-0}" -eq 0 ] || why="the stall load exited $LOAD_RC"
    [ -n "$deaths" ] || why="${why:+$why; }no worker died"
    [ "$(echo "$deaths" | grep -c .)" -le 1 ] || why="${why:+$why; }more than one worker died"
    case "$deaths" in *'while filling'*) why="${why:+$why; }a worker died before the touches began" ;; esac
    [ -z "$deaths" ] || case "$deaths" in *'signal 9 '*) ;; *) why="${why:+$why; }the worker did not die of SIGKILL: $deaths" ;; esac
    [ "$nkills" -eq 1 ] || why="${why:+$why; }the kernel logged $nkills kills"
    [ "$2" -eq 1 ] || why="${why:+$why; }oom_kill counted $2"
    if [ -n "$victim" ]; then
        case " $workers" in *" $vpid "*) ;; *) why="${why:+$why; }the kernel killed pid $vpid, no worker" ;; esac
        echo "$victim" | grep -q 'reason stall' || why="${why:+$why; }the kill gives no reason stall: $(echo "$victim" | cut -d' ' -f4-)"
        began=$(stalled "$LOAD_S" "${victim%% *}")
        held=${began#* }
        began=${began% *}
        if [ -z "$began" ]; then
            why="${why:+$why; }the kernel logged no stall before the kill"
        else
            awk -v a="$began" 'BEGIN { exit !(a >= 20 && a <= 40) }' || why="${why:+$why; }the kill came $began s after the stall began, not 20 to 40"
        fi
        killed="killed $vpid ${began:-?} s after the stall began, held ${held:-?} s, and $after s after the touches began, SwapFree $swap_at kB, \"$(echo "$victim" | cut -d' ' -f4-)\""
    fi
    [ "$swap_at" -gt $((MEM_KIB / 64)) ] || why="${why:+$why; }no swap to spare at the kill: SwapFree $swap_at kB"
}

do_stall()
{
    [ $# -le 1 ] || fail "usage: target.sh DIR stall [SHARE]"
    file=${1:-50}
    case $file in '' | *[!0-9]*) fail "stall: a share from 0 to 100, please: $file" ;; esac
    [ "$file" -le 100 ] || fail "stall: a share from 0 to 100, please: $file"
    begin 2 stall
    mem=$((MEM_KIB / 1024))
    swapfree=$(($(meminfo SwapFree) / 1024))
    total=$((mem * 3 / 2))
    [ $total -le $((mem + swapfree / 2)) ] || total=$((mem + swapfree / 2))
    if [ $total -lt $((mem * 6 / 5)) ]; then
        verdict "too little swap for a stall with swap to spare: $swapfree MiB free beside $mem MiB of memory" "nothing was started"
        return 0
    fi
    # SHARE percent of each worker's memory is a file of its own, as the stall
    # load of tests/kvm maps its programs' files, unless DIR's file system has
    # less than twice that free.
    space=$(df -Pk "$DIR" | awk 'NR == 2 { print int($4 / 1024) }')
    requested=$file
    worker_mib=$((total / 4))
    total=$((worker_mib * 4))
    if [ $((total * file / 100)) -gt $((space / 2)) ]; then
        file=$((space * 50 / total))
        say "case 2: only $space MiB free on the volume; reducing requested $requested% files to $file%"
    fi
    # memload rounds each worker's size and the file within it down to MiB.
    worker_file=$((worker_mib * file / 100))
    file_mib=$((worker_file * 4))
    actual=$(awk -v f="$file_mib" -v t="$total" 'BEGIN { printf "%.2f", 100*f/t }')
    say "case 2: $file_mib of $total MiB files ($actual%, requested $requested%)"
    kill0=$(vmstat oom_kill)
    load_case stall "$total" "$file" 100 0 1
    judge_stall "$file" $(($(vmstat oom_kill) - kill0))
    sleast=$(sed -n 's/.*least touches of a living worker in 5 s \([0-9]*\)$/\1/p' "$DIR/stall.out")
    figures="stall: $total MiB in 4 workers, $file_mib MiB of it files ($actual%, requested $requested%), on $mem MiB with $swapfree MiB of swap free; $killed; least touches of a living worker in 5 s ${sleast:-0}"
    # The load that makes progress writes its memory once and reads none of
    # it back, as the progress row of tests/musl/stallkillmusl.c does.
    ptotal=$((mem * 5 / 4))
    [ $ptotal -le $((mem + swapfree / 2)) ] || ptotal=$((mem + swapfree / 2))
    kill2=$(vmstat oom_kill)
    load_case progress "$ptotal" 0 0 60 0
    pdeaths=$(grep -c 'load: died:' "$DIR/progress.out")
    pkills=$(kills "$LOAD_S" | grep -c .)
    least=$(sed -n 's/.*least touches of a living worker in 5 s \([0-9]*\)$/\1/p' "$DIR/progress.out")
    pswap=$(awk '/load: at [0-9]+ s:/ { n = split($0, w, " "); s = w[n - 1] } END { print s + 0 }' "$DIR/progress.out")
    [ "$LOAD_RC" -eq 0 ] || why="${why:+$why; }the progress load exited $LOAD_RC"
    [ -z "$(faults 0)" ] || why="${why:+$why; }bad-access kills: $(faults 0 | wc -l)"
    [ "$pdeaths" -eq 0 ] || why="${why:+$why; }the load that makes progress lost $pdeaths workers"
    [ "$pkills" -eq 0 ] && [ "$(vmstat oom_kill)" -eq "$kill2" ] || why="${why:+$why; }the kernel killed during the load that makes progress"
    grep -q 'load: stream: 4 of 4 workers finished writing' "$DIR/progress.out" || why="${why:+$why; }the progress load did not finish writing"
    figures="$figures; progress: $ptotal MiB to write once at a pace of 60 s, deaths $pdeaths, least pages written in 5 s ${least:-0}, SwapFree at the end $pswap kB"
    if [ -n "$why" ]; then
        verdict "$why" "$figures"
    elif [ -n "$inconclusive" ]; then
        verdict "$inconclusive" "$figures" inconclusive
    else
        verdict "" "$figures"
    fi
}

# ------------------------------------------------------------- case 3 ----

do_exhaust()
{
    [ $# -eq 1 ] || fail "usage: target.sh DIR exhaust ROUNDS"
    begin 3 exhaust
    why='' figures=''
    before=$(services)
    round=1
    while [ $round -le "$1" ]; do
        echo "memaccept: case 3: round $round" > /dev/kmsg
        kill0=$(vmstat oom_kill)
        out=$DIR/runaway-$round.out
        "$ML" runaway 0 > "$out" 2>&1 &
        p=$!
        kids="$kids $p"
        # A runaway that has neither grown nor died for 300 s means the
        # kernel stopped choosing; end it, and the round fails.
        (
            seen='' quiet=0
            while kill -0 "$p" 2> /dev/null; do
                sleep 10
                now=$(tail -n 1 "$out" 2> /dev/null)
                if [ "$now" = "$seen" ]; then quiet=$((quiet + 10)); else quiet=0 seen=$now; fi
                [ $quiet -lt 300 ] || { echo stuck > "$out.stuck"; kill -KILL "$p"; exit 0; }
            done
        ) &
        w=$!
        kids="$kids $w"
        wait "$p"
        rc=$?
        unkid "$p"
        kill "$w" 2> /dev/null
        wait "$w" 2> /dev/null
        unkid "$w"
        settle "memaccept: case 3: round $round: end"
        t0=$(klog | awk -v m="memaccept: case 3: round $round" '$0 ~ m "$" { t = $1 } END { print t + 0 }')
        held=$(grep 'runaway: [0-9]* MiB$' "$out" | tail -n 1 | sed 's/.*runaway: //')
        kills=$(kills "$t0")
        n=$(printf '%s' "$kills" | grep -c .)
        # A runaway in parts names each part's pid; a kill of a part is the
        # runaway's.
        family=" $p $(sed -n 's/^memload: runaway: part [0-9]*: pid \([0-9]*\)$/\1/p' "$out" | tr '\n' ' ')"
        others=$(echo "$kills" | awk -v f="$family" 'NF && index(f, " " $2 " ") == 0 { printf "%s%s (%s)", s, $2, $3; s = ", " }')
        reason=$(echo "$kills" | head -n 1 | cut -d' ' -f4-)
        when=$(echo "$kills" | head -n 1 | awk -v t="$t0" 'NF { printf ", killed %.1f s after the round began", $1 - t }')
        r=''
        [ ! -f "$out.stuck" ] || r="the runaway neither grew nor died for 300 s"
        [ $rc -eq 137 ] || r="${r:+$r; }the runaway's status was $rc, not SIGKILL's 137"
        [ "$n" -ge 1 ] || r="${r:+$r; }the kernel logged no kill"
        [ -z "$others" ] || r="${r:+$r; }the kernel killed others: $others"
        [ $(($(vmstat oom_kill) - kill0)) -ge 1 ] || r="${r:+$r; }oom_kill counted nothing"
        f=$(faults "$t0")
        [ -z "$f" ] || r="${r:+$r; }bad-access kills: $(echo "$f" | wc -l)"
        [ -z "$r" ] || why="${why:+$why; }round $round: $r"
        figures="${figures:+$figures; }round $round: pid $p held ${held:-under 256 MiB}$when, $n kill(s), \"$reason\""
        say "case 3: round $round: ${r:-the runaway alone died}: pid $p held ${held:-under 256 MiB}; $reason"
        round=$((round + 1))
    done
    after_s=$(services)
    [ "$before" = "$after_s" ] || why="${why:+$why; }the protected services changed: before: $(echo "$before" | tr '\n' ' ') after: $(echo "$after_s" | tr '\n' ' ')"
    verdict "$why" "$figures; services kept: $(echo "$after_s" | awk '{ printf "%s%s", s, $1; s = " " }')"
}

# ------------------------------------------------------------- case 4 ----

# ask COMMAND: give the page checker COMMAND and read its line of answer.
ask()
{
    echo "$1" >&3
    read -r ANSWER <&4 || ANSWER="memload: pages: no answer"
    echo "$ANSWER" >> "$DIR/pages.out"
}

# push: fill memory with a holder at 1000 until the checker's pages have
# gone to swap, then end the holder; SWAPPED gets what the checker had out.
# The holder says it is ready in a file of DIR, so the wait ends too when
# DIR's file system goes read-only, and after 600 s.
push()
{
    "$ML" hold "$balloon" 1000 > "$DIR/hold.out" 2>&1 &
    h=$!
    kids="$kids $h"
    _n=0
    while kill -0 "$h" 2> /dev/null && ! grep -q 'hold: ready' "$DIR/hold.out" &&
        [ -z "$(rofs)" ] && [ $_n -lt 600 ]; do
        sleep 1
        _n=$((_n + 1))
    done
    [ $_n -lt 600 ] || why="${why:+$why; }the holder was not ready after 600 s, at VmRSS $(awk '/VmRSS/ { print $2 }' "/proc/$h/status" 2> /dev/null) kB"
    ask swap
    SWAPPED="$(echo "$ANSWER" | sed 's/^memload: pages: //'), ShmemSwapped $(meminfo ShmemSwapped) kB, Zswapped $(meminfo Zswapped) kB, SwapFree $(meminfo SwapFree) kB"
    kill -TERM "$h" 2> /dev/null
    wait "$h" 2> /dev/null
    unkid "$h"
}

do_data()
{
    begin 4 data
    mem=$((MEM_KIB / 1024))
    each=$((mem / 16))
    balloon=$((mem * 9 / 10))
    swapfree=$(($(meminfo SwapFree) / 1024))
    if [ $swapfree -lt $((each * 5 + balloon - mem * 7 / 10)) ]; then
        verdict "too little swap: $swapfree MiB free for $((each * 5)) MiB of pages and a holder of $balloon MiB" "nothing was started"
        return 0
    fi
    areas=$(tail -n +2 /proc/swaps | awk '{ print $1 ":" $5 }')
    mkdir -p "$DIR/d"
    mount -t tmpfs -o size=$((each * 2))m memaccept "$DIR/d" && mounts="$DIR/d $mounts"
    rm -f "$DIR/pages.in" "$DIR/pages.ans"
    mkfifo "$DIR/pages.in" "$DIR/pages.ans"
    "$ML" pages "$DIR/d" "$each" -1000 < "$DIR/pages.in" > "$DIR/pages.ans" 2> "$DIR/pages.err" &
    checker=$!
    kids="$kids $checker"
    exec 3> "$DIR/pages.in" 4< "$DIR/pages.ans"
    read -r ANSWER <&4 && echo "$ANSWER" > "$DIR/pages.out"
    why='' figures="$((each * 5)) MiB in five kinds"
    for round in 1 2; do
        [ $round -eq 1 ] || ask write
        push
        out1=$SWAPPED
        ask check
        figures="$figures; round $round: out: $out1; ${ANSWER#memload: pages: }"
        case "$ANSWER" in *', 0 bad') ;; *) why="${why:+$why; }round $round: $ANSWER" ;; esac
        case "$out1" in 'VmSwap 0 kB'*'ShmemSwapped 0 kB'*'Zswapped 0 kB'*) why="${why:+$why; }round $round: no page reached swap" ;; esac
    done
    # Out once more, then every area off: each page must come back.
    push
    out1=$SWAPPED
    used=$(($(meminfo SwapTotal) - $(meminfo SwapFree)))
    avail=$(meminfo MemAvailable)
    if [ "$avail" -le $((used + 131072)) ]; then
        why="${why:+$why; }too little memory to take swap back: MemAvailable $avail kB, swap used $used kB"
    else
        off=''
        swapback=$areas
        for a in $areas; do
            swapoff "${a%:*}" || off="$off ${a%:*}"
        done
        left=$(tail -n +2 /proc/swaps | grep -c .)
        stored=$(cat /sys/kernel/debug/zswap/stored_pages 2> /dev/null || echo -)
        cached=$(meminfo SwapCached)
        ask check
        figures="$figures; swapoff: out: $out1, $used kB in swap; areas left $left, zswap stored_pages $stored, SwapCached $cached kB, SwapTotal $(meminfo SwapTotal) kB; ${ANSWER#memload: pages: }"
        [ -z "$off" ] || why="${why:+$why; }swapoff failed on$off"
        [ "$left" -eq 0 ] || why="${why:+$why; }$left areas still listed after swapoff"
        [ "$stored" = 0 ] || [ "$stored" = - ] || why="${why:+$why; }zswap still holds $stored pages"
        [ "$(meminfo SwapTotal)" -eq 0 ] || why="${why:+$why; }SwapTotal is $(meminfo SwapTotal) kB after swapoff"
        case "$ANSWER" in *', 0 bad') ;; *) why="${why:+$why; }after swapoff: $ANSWER" ;; esac
        back=''
        for a in $areas; do
            swap_on "$a" || back="$back ${a%:*}"
        done
        swapback=''
        now=$(tail -n +2 /proc/swaps | awk '{ printf "%s%s:%s used %s", s, $1, $5, $4; s = ", " }')
        figures="$figures; back on: $now"
        [ -z "$back" ] || why="${why:+$why; }swapon failed on$back"
        [ "$(tail -n +2 /proc/swaps | awk '{ p = $5 < 0 ? "-" : $5; print $1 ":" p }')" = "$(echo "$areas" | sed 's/:-.*/:-/')" ] ||
            why="${why:+$why; }the areas came back otherwise: $now"
    fi
    ask quit
    exec 3>&- 4<&-
    wait "$checker"
    unkid "$checker"
    rm -f "$DIR/pages.in" "$DIR/pages.ans" "$DIR/d/pages"
    figures="$figures; the volume for the next boot: $DATA $DATA_BLOCKS blocks, $DATA_INODES inodes, this boot $BOOT"
    verdict "$why" "$figures"
}

# ------------------------------------------------------------- case 5 ----

# bkl: the big lock's longest wait and hold since the boot, from /proc/stat,
# or that the kernel has none, as Linux has none.
bkl()
{
    grep -E '^bkl_(wait_us|wait_max_us|hold_max_us|hold_max_entry) ' /proc/stat | tr '\n' ' ' | grep . ||
        echo "no big lock in /proc/stat"
}

do_lock()
{
    begin 5 lock
    # The kernel's counts since the boot, the whole run's on a machine that
    # booted for it.
    COUNTS0=''
    f=/sys/kernel/debug/mem_lock
    if [ ! -r $f ]; then
        verdict "no $f: this kernel does not measure the big lock's holds in reclaim and swap" "$(bkl)"
        return 0
    fi
    # The header names the columns; read work, holds, max_us and the place.
    rows=$(awk 'NR == 1 { for (i = 1; i <= NF; i++) c[$i] = i; next }
        { site = c["longest_site"] ? $c["longest_site"] : $c["last_site"]
          print $c["work"], $c["holds"], $c["max_us"], site }' $f)
    why='' figures=''
    for k in reclaim swap; do
        # shellcheck disable=SC2046 # the row's fields are words
        set -- $(echo "$rows" | awk -v k=$k '$1 == k')
        if [ $# -lt 3 ]; then
            why="${why:+$why; }no row for $k"
            continue
        fi
        figures="${figures:+$figures; }$k: $2 holds, longest $3 us at $4"
        [ "$2" -gt 0 ] || why="${why:+$why; }no hold of the big lock included $k, so nothing was measured"
        [ "$2" -eq 0 ] || [ "$3" -gt 0 ] || why="${why:+$why; }$k's holds read 0 us: the kernel has no clock for them"
        [ "$3" -le $LIMIT_US ] || why="${why:+$why; }$k held the big lock $3 us, over $LIMIT_US"
    done
    verdict "$why" "$figures; $(bkl)"
}

# ------------------------------------------------------- remote desktop ----

# The run's listener is the service UNIT and keeps its sessions' sockets in
# RUNDIR, in memory, as the installed one keeps them in /run/rdp.
UNIT=memaccept-rdpd.service
RUNDIR=/run/memaccept-rdp

# listening PORT: whether a socket listens on 127.0.0.1:PORT or on every
# IPv4 address at PORT.
listening()
{
    awk -v p="$(printf ':%04X' "$1")" '$4 == "0A" && ($2 == "0100007F" p || $2 == "00000000" p) { f = 1 }
        END { exit !f }' /proc/net/tcp
}

# saver_off ACCOUNT: turn Xfce's screen saver and its lock off in the settings
# of ACCOUNT, which the run made. Nobody types in the remote desktop, so the
# saver of a system that has one would lock it after five minutes and hide the
# clock, whose pictures the probe counts.
saver_off()
{
    # shellcheck disable=SC2016 # the shell of ACCOUNT expands $1
    runuser -u "$1" -- sh -c 'umask 077; mkdir -p "$1" && cat > "$1/xfce4-screensaver.xml"' sh \
        "$(home_of "$1")/.config/xfce4/xfconf/xfce-perchannel-xml" << 'EOF' || fail "enrol: could not turn $1's screen saver off"
<?xml version="1.1" encoding="UTF-8"?>
<channel name="xfce4-screensaver" version="1.0">
  <property name="saver" type="empty">
    <property name="enabled" type="bool" value="false"/>
  </property>
  <property name="lock" type="empty">
    <property name="enabled" type="bool" value="false"/>
  </property>
</channel>
EOF
}

do_enrol()
{
    [ $# -eq 2 ] || fail "usage: target.sh DIR enrol ACCOUNT PORT < PASSWORD"
    account=$1 port=$2
    case $port in '' | *[!0-9]*) fail "enrol: a port number, please: $port" ;; esac
    command -v rdp-cred > /dev/null || fail "no rdp-cred on this machine"
    # A machine without the account, as the owner's has no test, gets it for
    # the run, and clean removes it with its home; the record comes first, so
    # that clean removes one made in part too.
    if ! id "$account" > /dev/null 2>&1; then
        echo "$account" > "$DIR/made"
        useradd -m -g users -s "$(command -v bash)" -c 'made by memaccept' "$account" ||
            fail "enrol: no account $account, and none could be made"
        saver_off "$account"
        say "enrol: made the account $account for this run"
    fi
    uid=$(id -u "$account") || fail "enrol: no account $account"
    main=$(systemctl show -P MainPID rdpd 2> /dev/null)
    [ -n "$main" ] && [ "$main" != 0 ] || main=$(pgrep -o -x rdpd)
    r=$DIR/rdp
    mkdir -m 700 "$r" || fail "enrol: cannot make $r"
    # The installed listener's program and options, but those that name its
    # address, port, credentials, run directory, pid file and UDP, which
    # follow; every option of rdpd takes a value. Its environment, but what
    # systemd gives a service of its own.
    [ -n "$main" ] && tr '\0' '\n' < "/proc/$main/cmdline" > "$r/argv" 2> /dev/null && [ -s "$r/argv" ] ||
        fail "enrol: no rdpd runs, whose program and options the run's listener takes"
    ! listening "$port" || fail "enrol: port $port is taken on the machine"
    rdp-cred -f "$r/credentials" -p "$r/rdpd.pid" add -s "$account" > /dev/null ||
        fail "enrol: rdp-cred add $account failed"
    echo "$account" > "$DIR/enrolled"
    loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$uid" '$2 == u { print $1 }' > "$DIR/rdp-before"
    tr '\0' '\n' < "/proc/$main/environ" |
        grep -v -E '^(INVOCATION_ID|JOURNAL_STREAM|NOTIFY_SOCKET|MAINPID|MANAGERPID|SYSTEMD_EXEC_PID|LISTEN_[A-Z]+|WATCHDOG_[A-Z]+|MONITOR_[A-Z]+)=' > "$r/environ"
    : > "$r/options"
    skip='' prog=''
    while IFS= read -r w; do
        if [ -z "$prog" ]; then
            prog=$w
        elif [ -n "$skip" ]; then
            skip=''
        else
            case $w in
                -a | -p | -f | -r | -P | -U) skip=1 ;;
                *) printf '%s\n' "$w" >> "$r/options" ;;
            esac
        fi
    done < "$r/argv"
    systemctl stop "$UNIT" 2> /dev/null
    rm -rf "$RUNDIR"
    # Each line of environ and options is one word, spaces and all.
    nl='
'
    set -f
    old=$IFS IFS=$nl
    # shellcheck disable=SC2046 # one word per line
    set -- $(cat "$r/environ") "$prog" $(cat "$r/options") -a 127.0.0.1 -p "$port" \
        -f "$r/credentials" -r "$RUNDIR" -P "$r/rdpd.pid" -U off
    IFS=$old
    set +f
    # A service, as the installed listener is: a desktop that a listener in
    # this SSH session started would join the session, and pam_systemd would
    # give it no login session of its own for clean to end. The memory list
    # protects rdpd, and the run's listener with it.
    systemd-run --quiet --collect --unit="$UNIT" -p OOMScoreAdjust=-1000 \
        -p StandardOutput="append:$r/rdpd.log" -p StandardError="append:$r/rdpd.log" \
        "$(command -v env)" -i "$@" || fail "enrol: systemd-run did not start the run's listener"
    i=0
    until listening "$port" && [ -s "$r/rdpd.pid" ]; do
        i=$((i + 1))
        if [ $i -ge 30 ] || ! systemctl -q is-active "$UNIT"; then
            systemctl stop "$UNIT" 2> /dev/null
            fail "enrol: the run's listener did not listen on port $port: $(tail -n 3 "$r/rdpd.log" | tr '\n' ' ')"
        fi
        sleep 1
    done
    say "enrol: $account for this run, on the run's listener at 127.0.0.1:$port, pid $(cat "$r/rdpd.pid"), oom_score_adj $(cat "/proc/$(cat "$r/rdpd.pid")/oom_score_adj")"
}

do_clock()
{
    [ $# -eq 1 ] || fail "usage: target.sh DIR clock ACCOUNT"
    account=$1
    uid=$(id -u "$account") || fail "no account $account"
    home=$(home_of "$account")
    [ -f "$DIR/rdp-before" ] || loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$uid" '$2 == u { print $1 }' > "$DIR/rdp-before"
    found='' i=0
    while [ -z "$found" ] && [ $i -lt 120 ]; do
        # NixOS runs it as .xfce4-session-wrapped, whose name is cut to 15. A
        # remote desktop's sound server is its own, rdp-pulse.
        for p in $(pgrep -u "$uid" -x '\.?xfce4-session-?' 2> /dev/null); do
            tr '\0' '\n' < "/proc/$p/environ" 2> /dev/null | grep -q '^PULSE_SERVER=unix:.*/rdp-pulse$' && found=$p
        done
        [ -n "$found" ] || sleep 1
        i=$((i + 1))
    done
    [ -n "$found" ] || fail "clock: no remote desktop of $account in 120 s"
    vars=$(tr '\0' '\n' < "/proc/$found/environ" | grep -E '^(WAYLAND_DISPLAY|DISPLAY|XDG_RUNTIME_DIR|DBUS_SESSION_BUS_ADDRESS|XDG_CONFIG_HOME|XDG_CACHE_HOME|XDG_DATA_DIRS)=' | tr '\n' ' ')
    term=''
    for t in xfce4-terminal xterm; do
        command -v $t > /dev/null && term=$t && break
    done
    [ -n "$term" ] || fail "clock: no terminal to show a clock in"
    # The terminal shows the clock's errors on the screen alone, so its
    # loop's errors and end go to clock.err, which the account writes, and
    # clock.log ends with the terminal's; a status is 128 and the number of
    # the signal that ended it.
    : > "$DIR/clock.err"
    chown "$account" "$DIR/clock.err"
    cat > "$DIR/clock.sh" << EOF
exec 2>> $DIR/clock.err
sh -c 'while :; do printf "\\033[2J\\033[H  %s" "\$(date +%T)"; sleep 1; done'
s=\$?
echo "clock: the loop ended at \$(date +%T): status \$s" >&2
EOF
    case $term in
        xfce4-terminal) set -- xfce4-terminal --disable-server --title=memaccept-clock --geometry=24x3 -x sh "$DIR/clock.sh" ;;
        xterm) set -- xterm -T memaccept-clock -geometry 24x3 -e sh "$DIR/clock.sh" ;;
    esac
    # shellcheck disable=SC2086,SC2016 # vars is NAME=VALUE words; sh expands
    setsid runuser -u "$account" -- env -i HOME="$home" PATH="$PATH" $vars GDK_BACKEND=wayland,x11 \
        sh -c '"$@"; s=$?; echo "clock: the terminal ended at $(date +%T): status $s"' sh "$@" \
        < /dev/null > "$DIR/clock.log" 2>&1 &
    echo $! > "$DIR/clock.pid"
    say "clock: $term in $account's remote desktop, session process $found"
}

# ---------------------------------------------------------------- clean ----

do_clean()
{
    # shellcheck disable=SC1090 # the run's own record
    [ -f "$STATE" ] && . "$STATE"
    if [ -f "$DIR/clock.pid" ]; then
        p=$(cat "$DIR/clock.pid")
        pkill -TERM -s "$p" 2> /dev/null || kill -TERM "$p" 2> /dev/null
    fi
    # A case whose connection was lost may still run; it ends its own
    # processes and mounts on TERM, once the memload it waits on is gone.
    p=$(cat "$DIR/case.pid" 2> /dev/null)
    if [ -n "$p" ] && grep -q target.sh "/proc/$p/cmdline" 2> /dev/null; then
        kill -TERM "$p" 2> /dev/null
        pkill -TERM -f "^$ML " 2> /dev/null
        _n=0
        while kill -0 "$p" 2> /dev/null && [ $_n -lt 300 ]; do
            sleep 1
            _n=$((_n + 1))
        done
        if kill -0 "$p" 2> /dev/null; then
            say "clean: the case at pid $p, still running, did not end in 300 s"
        else
            say "clean: the case at pid $p was still running; it ended in $_n s"
        fi
    fi
    pkill -TERM -f "^$ML " 2> /dev/null
    # A view is left only by a case that was killed before it could end it.
    left=''
    if [ -d "$VIEW" ] || [ -f "$DIR/killed.log" ]; then
        [ ! -d "$VIEW" ] || say "clean: $(sh "$DIR/view.sh" stop "$VIEW" 2>&1)"
        for s in "$DIR/stamp-6" "$DIR/stamp-1"; do
            [ -f "$s" ] || continue
            say "clean: $(sh "$DIR/view.sh" written "$OWNER" "$s" "$DIR/written-${s##*-}" 2>&1)"
            break
        done
        [ ! -d "$VIEW" ] || left=$VIEW
    fi
    if [ -f "$DIR/enrolled" ]; then
        a=$(cat "$DIR/enrolled")
        # The run's listener, and the remote desktops its connections made,
        # end with the run; its credentials go with DIR. A desktop's FUSE
        # mount of gvfs in RUNDIR goes when its session ends.
        systemctl stop "$UNIT" 2> /dev/null
        for s in $(loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$(id -u "$a")" '$2 == u { print $1 }'); do
            grep -qx "$s" "$DIR/rdp-before" 2> /dev/null || loginctl terminate-session "$s" 2> /dev/null
        done
        _n=0
        while grep -q " $RUNDIR/" /proc/mounts && [ $_n -lt 30 ]; do
            sleep 1
            _n=$((_n + 1))
        done
        awk -v d="$RUNDIR/" 'index($2, d) == 1 { print $2 }' /proc/mounts | while read -r m; do
            umount -l "$m"
        done
        rm -rf "$RUNDIR" || say "clean: $RUNDIR could not be removed"
        say "clean: stopped the run's listener and $a's new sessions"
    fi
    if [ -f "$DIR/made" ]; then
        a=$(cat "$DIR/made")
        if id "$a" > /dev/null 2>&1; then
            h=$(home_of "$a")
            loginctl terminate-user "$a" 2> /dev/null
            systemctl stop "user@$(id -u "$a").service" 2> /dev/null
            pkill -KILL -u "$a" 2> /dev/null
            userdel -f -r "$a" 2> /dev/null
            case $h in /home/?*) rm -rf "$h" ;; esac
            rm -f "/var/lib/AccountsService/users/$a" "/var/lib/AccountsService/icons/$a"
        fi
        if id "$a" > /dev/null 2>&1; then
            left=$a
            say "clean: the account $a that the run made could not be removed; remove it by hand"
        else
            say "clean: removed the account $a that the run made, with its home"
        fi
    fi
    awk -v d="$DIR/" 'index($2, d) == 1 { print $2 }' /proc/mounts | while read -r m; do
        umount "$m" 2> /dev/null || umount -l "$m"
    done
    [ ! -f "$DIR/debugfs" ] || umount /sys/kernel/debug 2> /dev/null
    if rm -rf "$DIR" && [ ! -e "$DIR" ]; then
        say "clean: removed $DIR"
        [ -z "$left" ] || exit 1
    else
        ro=$(rofs)
        say "clean: $DIR could not be removed${ro:+, since $ro is read-only}; remove it by hand"
        exit 1
    fi
}

case $CASE in
    setup) do_setup "$@" ;;
    workload) do_workload "$@" ;;
    stall) do_stall "$@" ;;
    exhaust) do_exhaust "$@" ;;
    data) do_data ;;
    lock) do_lock ;;
    client) do_client "$@" ;;
    enrol) do_enrol "$@" ;;
    clock) do_clock "$@" ;;
    clean)
        trap - EXIT
        do_clean
        ;;
    *) fail "no case $CASE" ;;
esac
