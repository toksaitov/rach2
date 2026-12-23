#!/bin/sh
# shellcheck disable=SC2086,SC2046 # the options, lists and figures are words
# accept.sh: the memory list's acceptance on the installed Lenovo, from the
# Mac or the testing host: probes of the machine from outside the whole time,
# the cases on the machine one after another (target.sh), and a table of their
# verdicts.
#
#   sh accept.sh run [-c CASES] [-w SECONDS] [-l TMPFS,CYCLER] [-n ROUNDS]
#                    [-s SHARE] [-u OWNER] [-U PROJECT] [-D SOLUTION]
#                    [-L PROJECT] [-A ACCOUNT] [-R FILE] [-P RDP-PROBE]
#                    [-F SECONDS] [-x PROBES] [-d BASE] [-g NODE] [-p PORT]
#                    [-k KEY] [-K KERNEL] [-o OUT] HOST
#   sh accept.sh after [-p PORT] [-k KEY] OUT HOST
#
# run copies target.sh, view.sh, memload.c and the programs' runners to a
# directory of its own, memaccept-TIME under BASE, /data/trial unless given,
# on HOST, starts the probes, runs the cases CASES, `1,6,2,3,4,5` unless
# given, or without 6 when OWNER is `-`, in that order, fetches the directory
# into OUT, build/runs/memaccept-TIME of the main checkout unless given,
# removes it from HOST, and prints the table, which OUT/summary.txt keeps. The
# scratch of the owner's home's view, memaccept-TIME.view beside it, is never
# fetched. after reads the boot that followed the run of OUT, as case 4's
# last part asks, and adds its verdict to the table; run prints the command.
#
# The probes, each with its log in OUT:
#   ping   five a second (ping.log); a gap is the time between two replies
#   ssh    a command on a new connection every 2 s (ssh.log), timed from the
#          connect to the command's end
#   rdp    the remote desktop of ACCOUNT, `test` unless given, which the run
#          makes on a machine that has none and removes with its home at its
#          end, showing a clock of seconds, a new connection every minute
#          (rdp.log); each
#          connection must show its first picture within 30 s and then,
#          54 times, a new picture within SECONDS, 5 unless given, of 0.9 s
#          after the last, or it counts as dropped; the clock's picture each
#          second takes a connection to about its 55th second, and a clock
#          that ended in a case is named in its row and started again; a
#          dropped connection keeps the client's log, the commands it ran
#          and FreeRDP's lines, in rdp-START.out, START its first epoch
#          second
# -x leaves out the probes it names, as `-x ping,rdp`, for a machine that
# the network passes no ICMP to or that has no remote desktop: a guest
# under QEMU's user network. The probes go to HOST, the machine's address on
# the LAN from the Mac or its Tailscale name from the testing host, and the
# chat's tunnel and tailscale serve are not touched.
#
# The remote desktop's connections go to the run's own listener, which
# target.sh's enrol starts on the machine's 127.0.0.1, port 3390, with the
# installed rdpd's program and options and a file of credentials of its own,
# so that the installed listener's credentials in /var/lib/rdp are never
# written; ACCOUNT is enrolled there alone, with a random password that
# OUT/rdp-password keeps unless -R names a file of one. They reach it through
# an SSH tunnel from a port of this host's 127.0.0.1, made again whenever it
# ends (tunnel.log). RDP-PROBE is the client,
# tests/system/rdp/tcp/rdp-probe.c, which `nix-build tools/lenovo/memaccept`
# builds; run builds it into build/memaccept-rdp of the main checkout when -P
# is not given.
#
# The cases are target.sh's: 1 the owner's workload for SECONDS, 1800 unless
# given, in OWNER's account, the account numbered 1000 unless given, with
# Unity's PROJECT (~OWNER/Ball unless given), Rider's SOLUTION and CLion's
# PROJECT, each what the program opens by itself unless given, or with OWNER
# `-` the workload's loads alone, a tmpfs of TMPFS MiB and a cycler of CYCLER
# MiB, 2048 and 4096 unless given; 2 the stall, SHARE percent of its memory
# files, 50 unless given, or less when BASE's volume lacks the room; 3
# exhaustion ROUNDS times, 3 unless given; 4 the data; 5 the big lock; 6
# Steam's client on an empty home with the network, whose established
# connections are counted. Cases 1 and 6 run OWNER's programs in a throwaway
# view of the home (view.sh), on desktops drawn on NODE, /dev/dri/renderD128
# unless given, or `pixman` on a machine with no GPU. A
# case passes when target.sh says PASS and, for case 1, the probes kept to
# their bounds over its time: no ping gap over 1 s, every ssh probe done
# within 3 s, no remote desktop connection dropped. Cases 2 and 3 pass only
# when every ssh probe over their time was answered too, and there was one.
# The probes' figures over every case's time are in the table. A probe counts
# in the case in whose time it ended, so that a connection the next case's
# load ends fails that case and not the one it began in.
#
# Nobody types anything: the run asks for no password, licence or key, and
# stops when the owner connects to HOST or a program asks for one; with OWNER
# `-`, as on a Linux that has no owner's account, a new session at the
# machine or a remote one of an account other than root is the owner's. KEY is
# the key root takes on HOST, tools/flow/machine_key.sh's unless given; PORT
# its SSH port, 22 unless given. KERNEL is this host's copy of the kernel HOST
# booted, whose digest and commit setup.txt then names, since a running
# kernel tells neither. The exit status is 0 when every case run
# passed, 1 when one failed or could not run, 3 when the owner connected and
# 4 when a program asked for a sign-in, a password or a licence.

set -u
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
M=$(cd "$(git -C "$T" rev-parse --git-common-dir)/.." && pwd)
SSH=ssh
[ -x /usr/bin/ssh ] && SSH=/usr/bin/ssh # Apple's ssh is spared Local Network privacy

usage()
{
    sed -n '/^#   sh accept.sh/,/^#   sh accept.sh after/p' "$0" | sed 's/^#  *//' >&2
    exit 2
}
say() { echo "accept: $*"; }
fail()
{
    echo "accept: $*" >&2
    exit 1
}

# now: the seconds since the epoch, to the millisecond. nap SECONDS: sleep
# for a fraction of a second too.
now() { perl -MTime::HiRes=time -e 'printf "%.3f\n", time'; }
nap() { perl -MTime::HiRes=sleep -e 'sleep shift if $ARGV[0] > 0' -- "$1"; }

[ $# -ge 1 ] || usage
cmd=$1
shift
cases='' node=/dev/dri/renderD128 seconds=1800 loads=2048,4096 rounds=3 share=50 owner='' unity=- rider=- clion=- account=test
pwfile='' probe='' gap=5 leave='' base=/data/trial port=22 key='' kernel='' out=''
while getopts c:w:l:n:s:u:U:D:L:A:R:P:F:x:d:g:p:k:K:o: o; do
    case $o in
        c) cases=$OPTARG ;;
        w) seconds=$OPTARG ;;
        l) loads=$OPTARG ;;
        n) rounds=$OPTARG ;;
        s) share=$OPTARG ;;
        u) owner=$OPTARG ;;
        U) unity=$OPTARG ;;
        D) rider=$OPTARG ;;
        L) clion=$OPTARG ;;
        A) account=$OPTARG ;;
        R) pwfile=$OPTARG ;;
        P) probe=$OPTARG ;;
        F) gap=$OPTARG ;;
        x) leave=$OPTARG ;;
        d) base=$OPTARG ;;
        g) node=$OPTARG ;;
        p) port=$OPTARG ;;
        k) key=$OPTARG ;;
        K) kernel=$OPTARG ;;
        o) out=$OPTARG ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
echo "$loads" | grep -q -E '^[0-9]+,[0-9]+$' || usage
[ -n "$key" ] || key=$(sh "$T/tools/flow/machine_key.sh") || exit 1
RDP_PORT=3390 # the run's listener on the machine's 127.0.0.1
SSHO="-i $key -p $port -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 -o ServerAliveCountMax=40 -o LogLevel=ERROR -o ControlMaster=no -o ControlPath=none -o StrictHostKeyChecking=accept-new"

# ---------------------------------------------------------------- after ----

if [ "$cmd" = after ]; then
    [ $# -eq 2 ] || usage
    out=$1 HOST=$2
    [ -f "$out/target/state" ] || fail "no $out/target/state: that run did not record /data"
    # shellcheck disable=SC1091 # the run's own record
    . "$out/target/state"
    # The next boot may be another root, or a RAM root with a new host key,
    # so it gets a known-hosts file of its own; the boot's ID and /data's
    # counts say which machine and volume answered.
    rm -f "$out/known_hosts.after"
    line=$($SSH $SSHO -o UserKnownHostsFile="$out/known_hosts.after" "root@$HOST" \
        "sh -s -- after $BOOT $DATA $DATA_BLOCKS $DATA_INODES" < "$D/target.sh") ||
        fail "the machine did not answer"
    echo "$line"
    echo "| 4 data, the next boot | ${line#memaccept: case 4 data, the next boot: } | | | | |" >> "$out/summary.txt"
    case $line in *'next boot: PASS'*) exit 0 ;; *) exit 1 ;; esac
fi

# ------------------------------------------------------------------ run ----

[ "$cmd" = run ] && [ $# -eq 1 ] || usage
HOST=$1
case $cases in *[!1-6,]*) usage ;; esac
case $node in pixman | /dev/dri/render*) ;; *) usage ;; esac
case $seconds$rounds$share$gap$port in *[!0-9]*) usage ;; esac
[ "$share" -le 100 ] || usage
case $base in /*) ;; *) usage ;; esac
case $base in *..* | *[!A-Za-z0-9/._-]*) usage ;; esac
probes=''
for p in ping ssh rdp; do
    case ",$leave," in *",$p,"*) ;; *) probes="$probes $p" ;; esac
done
stamp=$(date +%Y%m%dT%H%M%S)
[ -n "$out" ] || out=$M/build/runs/memaccept-$stamp
mkdir -p "$out" || exit 1
out=$(cd "$out" && pwd)
DIR=${base%/}/memaccept-$stamp
SSHO="$SSHO -o UserKnownHostsFile=$out/known_hosts"
t() { $SSH $SSHO "root@$HOST" "$@"; }

pids='' pushed='' status=0 stopped=''
# shellcheck disable=SC2329 # the traps run it
finish()
{
    rc=$?
    trap - EXIT HUP INT TERM
    for p in $pids; do kill "$p" 2> /dev/null; done
    for p in $pids; do wait "$p" 2> /dev/null; done
    if [ -n "$pushed" ]; then
        mkdir -p "$out/target"
        # The owners' numbers are the machine's, which this host may not have.
        # A stopped case 1's file in its tmpfs is left out, as no record.
        t "cd $DIR && tar --exclude=./w/tmpfs -cf - ." 2> /dev/null | (cd "$out/target" && tar --no-same-owner -xf -) ||
            say "the machine's records could not be fetched"
        t "sh $DIR/target.sh $DIR clean" || say "clean did not finish; remove $DIR and $DIR.view on the machine"
    fi
    exit "$rc"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

say "run of $(git -C "$T" rev-parse --short HEAD) on $HOST into $out, cases ${cases:-1,6,2,3,4,5}, probes:${probes:- none}"
t true || fail "$HOST does not answer SSH on port $port"
if [ -z "$owner" ]; then
    owner=$(t "awk -F: '\$3 == 1000 { print \$1; exit }' /etc/passwd")
    [ -n "$owner" ] || owner=-
fi
if [ -z "$cases" ]; then
    [ "$owner" = - ] && cases=1,2,3,4,5 || cases=1,6,2,3,4,5
fi
t "mkdir -p $DIR" || exit 1
pushed=1
for f in "$D/target.sh" "$D/view.sh" "$D/memload.c" "$T/nix/apps/rider/desktop.sh" "$T/nix/apps/rider/xtest.py" \
    "$T/nix/apps/unity/editor.sh"; do
    t "cat > $DIR/${f##*/}" < "$f" || fail "could not copy ${f##*/}"
done
t "sh $DIR/target.sh $DIR setup $owner $node" | tee "$out/setup.txt"
grep -q '^memaccept: setup: built' "$out/setup.txt" || exit 1
[ -z "$kernel" ] || {
    # The commit follows the panic report's word `build ` in the image.
    commit=$(tr '\0' '\n' < "$kernel" | grep -ax -A1 'build ' | sed -n 2p)
    say "kernel booted, as -K gives it: sha256 $(sha256sum "$kernel" | cut -c 1-64), commit ${commit:-unknown}"
} | tee -a "$out/setup.txt"

# ------------------------------------------------------------- probes ----

ping_probe()
{
    # A reply's time is ping's own where it can give one, -D on Linux and
    # --apple-time on the Mac, and otherwise when its line arrives.
    if [ "$(uname)" = Linux ] && ping -D -c 1 127.0.0.1 > /dev/null 2>&1; then
        exec ping -D -i 0.2 "$HOST"
    elif [ "$(uname)" = Darwin ] && ping --apple-time -c 1 127.0.0.1 > /dev/null 2>&1; then
        echo "# day $(perl -e '@t = localtime; print time - $t[0] - 60 * $t[1] - 3600 * $t[2]')"
        exec ping --apple-time -i 0.2 "$HOST"
    fi
    ping -i 0.2 "$HOST" | perl -MTime::HiRes=time -ne 'BEGIN { $| = 1 } printf "\@%.3f %s", time, $_'
}

ssh_probe()
{
    while :; do
        s=$(now)
        $SSH $SSHO "root@$HOST" true < /dev/null > /dev/null 2>> "$out/ssh.err"
        rc=$?
        e=$(now)
        echo "$s $e $rc"
        nap "$(awk -v s="$s" -v e="$e" 'BEGIN { print s + 2 - e }')"
    done
}

# tunnel: forward LPORT of this host's 127.0.0.1 to the run's listener on
# the machine, over a connection made again a second after it ends, until
# the run stops it.
tunnel()
{
    sp=''
    trap 'kill "$sp" 2> /dev/null; exit 0' TERM
    while :; do
        $SSH $SSHO -N -o ExitOnForwardFailure=yes -L "127.0.0.1:$lport:127.0.0.1:$RDP_PORT" \
            "root@$HOST" < /dev/null 2>> "$out/tunnel.err" &
        sp=$!
        echo "$(now) tunnel: started pid $sp"
        wait "$sp"
        echo "$(now) tunnel: ended: status $?"
        sleep 1
    done
}

# rdp_connect SECONDS SCRIPT...: one connection of the remote desktop's
# client, the commands SCRIPT, its stderr's last line to OUT/rdp.last.
rdp_connect()
{
    HOME=$out/rdp-home "$probe" "$@" -- "/args-from:$out/rdp-args" > "$out/rdp.out" 2>&1
    rc=$?
    grep -v '^\[' "$out/rdp.out" | tail -n 1 > "$out/rdp.last"
    return $rc
}

rdp_probe()
{
    # A picture counts from 0.9 s after the last, so that the clock's one
    # each second, and not every other the desktop draws, sets how long a
    # connection lasts.
    set -- -e 'frame 30000'
    i=0
    while [ $i -lt 54 ]; do
        set -- "$@" -e 'wait 900' -e "frame $((gap * 1000))"
        i=$((i + 1))
    done
    set -- "$@" -e "save $out/rdp-last.ppm"
    while :; do
        s=$(now)
        rdp_connect "$@"
        rc=$?
        e=$(now)
        echo "$s $e $rc $(cat "$out/rdp.last")"
        # The next connection writes rdp.out again.
        [ $rc -eq 0 ] || cp "$out/rdp.out" "$out/rdp-${s%.*}.out"
        nap "$(awk -v s="$s" -v e="$e" 'BEGIN { print s + 60 - e }')"
    done
}

for p in $probes; do
    case $p in
        ping)
            ping -c 2 -i 0.2 127.0.0.1 > /dev/null 2>&1 || fail "ping refuses five a second to this user"
            ping_probe > "$out/ping.log" 2>&1 &
            pids="$pids $!"
            ;;
        ssh)
            ssh_probe > "$out/ssh.log" &
            pids="$pids $!"
            ;;
        rdp)
            if [ -z "$probe" ]; then
                nix-build "$D" -o "$M/build/memaccept-rdp" > /dev/null || fail "rdp-probe did not build"
                probe=$M/build/memaccept-rdp/bin/rdp-probe
            fi
            umask 077
            if [ -z "$pwfile" ]; then
                od -An -N12 -tx1 /dev/urandom | tr -d ' \n' > "$out/rdp-password"
                pwfile=$out/rdp-password
            fi
            t "sh $DIR/target.sh $DIR enrol $account $RDP_PORT" < "$pwfile" || exit 1
            lport=$(perl -MIO::Socket::INET -e 'print IO::Socket::INET->new(Listen => 1, LocalAddr => "127.0.0.1", LocalPort => 0)->sockport') ||
                fail "no free port on this host for the remote desktop's tunnel"
            tunnel > "$out/tunnel.log" &
            pids="$pids $!"
            i=0
            until perl -MIO::Socket::INET -e 'exit !IO::Socket::INET->new(PeerAddr => "127.0.0.1", PeerPort => shift)' "$lport"; do
                i=$((i + 1))
                [ $i -lt 30 ] || fail "the remote desktop's tunnel did not listen on port $lport"
                nap 1
            done
            printf '/v:127.0.0.1:%s\n/u:%s\n/p:%s\n/cert:tofu\n/size:1280x720\n' "$lport" "$account" \
                "$(cat "$pwfile")" > "$out/rdp-args"
            umask 022
            mkdir -p "$out/rdp-home"
            # The first connection makes the desktop, which the clock then
            # joins; the minutes are counted from the clock's start.
            rdp_connect -e 'frame 60000' -e 'wait 30000' &
            first=$!
            t "sh $DIR/target.sh $DIR clock $account" || exit 1
            wait "$first"
            rdp_probe > "$out/rdp.log" &
            pids="$pids $!"
            ;;
    esac
done
nap 10

# -------------------------------------------------------------- cases ----

: > "$out/windows"
for n in $(echo "$cases" | tr , ' '); do
    case $n in
        1) set -- workload "$seconds" "$unity" "$rider" "$clion" "${loads%,*}" "${loads#*,}" ;;
        2) set -- stall "$share" ;;
        3) set -- exhaust "$rounds" ;;
        4) set -- data ;;
        5) set -- lock ;;
        6) set -- client 1800 ;;
    esac
    words=''
    for w in "$@"; do words="$words '$w'"; done
    s=$(now)
    t "sh $DIR/target.sh $DIR$words" | tee "$out/case-$n.txt"
    rc=$(t "test -f $DIR/owner && echo 3" 2> /dev/null)
    e=$(now)
    echo "$n $s $e" >> "$out/windows"
    grep -q -E "^memaccept: case $n .*: (PASS|FAIL|INCONCLUSIVE)" "$out/case-$n.txt" ||
        echo "memaccept: case $n $1: FAIL: the case gave no verdict; the connection to the machine may have been lost" >> "$out/case-$n.txt"
    if [ "$rc" = 3 ]; then
        stopped='the owner connected to the machine'
        status=3
        break
    fi
    if grep -q 'a window asks for what nobody types' "$out/case-$n.txt"; then
        stopped='a program asked for what nobody types'
        status=4
        break
    fi
    t true || {
        stopped="the machine stopped answering after case $n"
        break
    }
    # Every picture the probe waits for is the clock's, so a clock that
    # ended would drop every later connection: the case says so, and the
    # next case has a new clock.
    case " $probes " in
        *" rdp "*)
            t "kill -0 \$(cat $DIR/clock.pid)" 2> /dev/null || {
                echo "memaccept: case $n $1: the clock ended: $(t "tail -qn 2 $DIR/clock.log $DIR/clock.err" 2> /dev/null | tr '\n' ' ')" |
                    tee -a "$out/case-$n.txt"
                t "sh $DIR/target.sh $DIR clock $account" | tee -a "$out/case-$n.txt"
            }
            ;;
    esac
done
nap 5
for p in $pids; do kill "$p" 2> /dev/null; done
for p in $pids; do wait "$p" 2> /dev/null; done
pids=''

# ------------------------------------------------------------ verdicts ----

# pinggap S E: the longest gap between replies over [S, E], counting the
# window's edges, and the replies, as `GAP REPLIES`.
pinggap()
{
    awk -v s="$1" -v e="$2" '
        /^# day / { day = $3; next }
        /icmp_seq=/ && /time=/ {
            if ($1 ~ /^\[[0-9.]+\]$/) t = substr($1, 2, length($1) - 2) + 0
            else if ($1 ~ /^@/) t = substr($1, 2) + 0
            else if ($1 ~ /^[0-9][0-9]:[0-9][0-9]:[0-9.]+$/) {
                split($1, h, ":"); t = day + h[1] * 3600 + h[2] * 60 + h[3]
                if (t < last - 43200) { day += 86400; t += 86400 }
                last = t
            } else next
            if (t < s || t > e) next
            if (t - p > g) g = t - p
            p = t; n++
        }
        BEGIN { p = s }
        END { if (e - p > g) g = e - p; printf "%.2f %d\n", g, n }' "$out/ping.log"
}

# sshfig S E: the probes that ended in [S, E]: `COUNT FAILED LONGEST`.
sshfig()
{
    awk -v s="$1" -v e="$2" '$2 >= s && $2 <= e { n++; if ($3 != 0) f++; if ($2 - $1 > m) m = $2 - $1 }
        END { printf "%d %d %.2f\n", n, f, m }' "$out/ssh.log"
}

# logintimes S E TURN: the login durations by start time, split at the filler.
# Percentiles use nearest rank, except the median averages the middle pair.
logintimes()
{
    awk -v s="$1" -v e="$2" -v turn="$3" '$1 >= s && $1 < e && $2 <= e {
        print ($1 < turn ? 1 : 2), $2 - $1, $3 }' "$out/ssh.log" |
        sort -k1,1n -k2,2n | awk '
        { n[$1]++; t[$1,n[$1]] = $2; failed[$1] += ($3 != 0)
          for (i = 1; i <= 3; i++) over[$1,i] += ($2 > i) }
        END {
            for (p = 1; p <= 2; p++) {
                label = p == 1 ? "before the filler" : "from the filler on"
                k = n[p]
                if (!k) { printf "| %s | 0 | - | - | - |\n", label; continue }
                median = (t[p,int((k + 1) / 2)] + t[p,int(k / 2) + 1]) / 2
                rank = int((99 * k + 99) / 100)
                printf "| %s | %d, %d | %.2f s | %.2f s | %d, %d, %d |\n", label, k, failed[p], median, t[p,rank], over[p,1], over[p,2], over[p,3]
            }
        }'
}

# rdpfig S E: the connections that overlapped [S, E] and those of them that
# were dropped in it: `COUNT DROPPED`. A connection is dropped when it ends.
rdpfig()
{
    awk -v s="$1" -v e="$2" '$2 >= s && $1 <= e { n++; if ($3 != 0 && $2 <= e) f++ } END { printf "%d %d\n", n, f }' "$out/rdp.log"
}

on() { case " $probes " in *" $1 "*) return 0 ;; esac; return 1; }

{
    echo
    echo "| Case | Verdict | On the machine | Ping, longest gap | SSH probes, failed, longest | Remote desktop, dropped |"
    echo "|---|---|---|---|---|---|"
} > "$out/summary.txt"
while read -r n s e; do
    line=$(grep -E "^memaccept: case $n [a-z]+: (PASS|FAIL|INCONCLUSIVE)" "$out/case-$n.txt" | tail -n 1)
    name=$(echo "$line" | sed 's/^memaccept: case [0-9] \([a-z]*\):.*/\1/')
    machine=$(echo "$line" | sed 's/^memaccept: case [0-9] [a-z]*: //')
    why=''
    case $machine in PASS* | INCONCLUSIVE*) ;; *) why=machine ;; esac
    pg=- sf=- rf=-
    if on ping; then
        set -- $(pinggap "$s" "$e")
        pg="$1 s over $2 replies"
        [ "$n" != 1 ] || awk -v g="$1" 'BEGIN { exit !(g <= 1) }' || why="${why:+$why, }ping gap $1 s"
    elif [ "$n" = 1 ]; then
        why="${why:+$why, }no ping probe"
    fi
    set -- $(sshfig "$s" "$e")
    sf="$1, $2 failed, $3 s"
    case $n in
        [123])
            [ "$1" -gt 0 ] || why="${why:+$why, }no ssh probe ended"
            [ "$2" -eq 0 ] || why="${why:+$why, }$2 ssh probes failed"
            ;;
    esac
    [ "$n" != 1 ] || awk -v m="$3" 'BEGIN { exit !(m <= 3) }' || why="${why:+$why, }ssh took $3 s"
    if on rdp; then
        set -- $(rdpfig "$s" "$e")
        rf="$1, $2 dropped"
        ! grep -q "^memaccept: case $n [a-z]*: the clock ended" "$out/case-$n.txt" || rf="$rf, the clock ended"
        [ "$n" != 1 ] || [ "$2" -eq 0 ] || why="${why:+$why, }$2 remote desktop connections dropped"
        [ "$n" != 1 ] || [ "$1" -gt 0 ] || why="${why:+$why, }no remote desktop connection"
    elif [ "$n" = 1 ]; then
        why="${why:+$why, }no remote desktop probe"
    fi
    if [ "${machine%%:*}" = INCONCLUSIVE ] && [ "$n" = 1 ] && echo "$machine" | grep -q 'did not compute enough; the run does not count'; then
        verdict=INCONCLUSIVE
        [ $status -ne 0 ] || status=1
    elif [ -n "$why" ]; then
        verdict="FAIL ($why)"
        [ $status -ne 0 ] || status=1
    elif [ "${machine%%:*}" = INCONCLUSIVE ]; then
        verdict=INCONCLUSIVE
        [ $status -ne 0 ] || status=1
    else
        verdict=PASS
    fi
    echo "| $n $name | $verdict | $machine | $pg | $sf | $rf |" >> "$out/summary.txt"
done < "$out/windows"
if grep -q '^1 ' "$out/windows"; then
    read -r _ s e << EOF
$(grep '^1 ' "$out/windows" | head -n 1)
EOF
    turn=$(sed -n 's/^memaccept: case 1: filler at //p' "$out/case-1.txt")
    {
        echo
        echo '| Part | SSH logins, failed | Median | 99th percentile | Over 1, 2, 3 s |'
        echo '|---|---|---|---|---|'
        logintimes "$s" "$e" "${turn:-$e}"
    } >> "$out/summary.txt"
fi
for n in $(echo "$cases" | tr , ' '); do
    grep -q "^$n " "$out/windows" || {
        echo "| $n | not run | ${stopped:-} | | | |" >> "$out/summary.txt"
        [ $status -ne 0 ] || status=1
    }
done
[ -z "$stopped" ] || echo "Stopped: $stopped." >> "$out/summary.txt"
if grep -q '^4 ' "$out/windows"; then
    if grep -q '^memaccept: setup: kernel: linux:' "$out/setup.txt"; then
        # Linux logs no check of a volume at its mount that after can read.
        vol=$(sed -n 's/^memaccept: setup: volume: \([^ ]*\) .*/\1/p' "$out/setup.txt")
        echo "Case 4's last part: once no system has it mounted, e2fsck -fn $vol" >> "$out/summary.txt"
    else
        echo "Case 4's last part: after the machine's next boot, sh $0 after -p $port -k $key $out $HOST" >> "$out/summary.txt"
    fi
fi
cat "$out/summary.txt"
exit $status
