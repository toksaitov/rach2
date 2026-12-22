#!/bin/sh
# judge.sh [RUN SHARE]...: task 6795's proof that memaccept's case 2 passes the
# kills it should and fails the rest, with no machine: the judgement of
# tools/lenovo/memaccept/target.sh and the table's of accept.sh, taken from the
# two scripts as they stand, on logs made from the rows below. RUN is a kept
# run's directory, whose own logs are judged too, SHARE its percent of files.
#
# A row is NAME WANT SHARE LINE HELD KILL PID REASON SSH: the stall line's and
# the kill's seconds after the first touch, `-` for none, the seconds the line
# says it held, the pid killed, the workers being 101 to 104, the reason, and
# the logins: `ok` for all answered, `lost` for one refused, `none` for none.
# WANT is `pass` or the words the verdict must hold, `_` for a space. The exit
# status is 0 when every row came out as wanted.
# shellcheck disable=SC1090,SC1091,SC2034,SC2154 # the functions and their variables are the two scripts'
set -u
T=$(cd "$(dirname "$0")/../../.." && pwd)
M=$T/tools/lenovo/memaccept
mkdir -p "$T/build/tmp"
W=$(mktemp -d "$T/build/tmp/stall-clock.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT
trap 'exit 1' HUP INT TERM

for f in klog kills stalled judge_stall; do
    sed -n "/^$f()\$/,/^}/p" "$M/target.sh"
done > "$W/judge"
sed -n '/^# -* verdicts -*$/,$p' "$M/accept.sh" > "$W/table"
. "$W/judge"

# judged SHARE KILLS OUT: judge the logs in DIR and print the case's verdict as
# accept.sh's table gives it with the logins of OUT.
judged()
{
    LOAD_S=$(klog | awk '/memaccept: case 2: stall$/ { t = $1 } END { print t + 0 }')
    LOAD_T0=$(klog | awk -v s="$LOAD_S" '$1 >= s && /memaccept: load: touching$/ { print $1; exit }')
    judge_stall "$1" "$2"
    if [ -z "$why" ]; then v="PASS: $killed"; else v="FAIL: $why; $killed"; fi
    echo "memaccept: case 2 stall: $v" > "$3/case-2.txt"
    (out=$3 probes=' ssh' cases=2 status=0 stopped='' && . "$W/table") |
        sed -n 's/^| 2 stall | \(.*\) | - | \(.*\) | - |$/\1 | \2/p'
}

bad=0
case_n=2
while read -r name want share line held kill pid reason ssh; do
    case $name in '' | '#'*) continue ;; esac
    DIR=$W/$name KMSG=$W/$name/kmsg MEM_KIB=16634880
    mkdir "$DIR"
    awk -v l="$line" -v h="$held" -v k="$kill" -v p="$pid" -v r="$reason" 'BEGIN {
        print "12,1,100000000,-;memaccept: case 2: begin"
        print "12,2,100000000,-;memaccept: case 2: stall"
        print "12,3,200000000,-;memaccept: load: touching"
        if (l != "-") printf "4,4,%d,-;memory: oom: stall: full 67%% over 10 s, held %d s, 25188 pages of the working set read back, 72000 frames free, the low mark 72809\n", (200 + l) * 1000000, h
        if (k != "-") printf "4,5,%d,-;memory: oom: killed pid %d (%s), reason %s, 3626384 kib resident, 679820 kib swapped, 12368 kib page tables, oom_score_adj 500\n", (200 + k) * 1000000, p, (p > 100 ? "memload" : "sshd"), r }' > "$KMSG"
    {
        for w in 0 1 2 3; do echo "memload: load: worker $w pid $((101 + w))"; done
        echo 'memload: load: filled: MemAvailable 2940576 kB, SwapFree 16777212 kB'
        [ "$kill" = - ] || [ "$pid" -le 100 ] ||
            echo "memload: load: died: worker $((pid - 101)) pid $pid signal 9 at ${kill%.*} s"
    } > "$DIR/stall.out"
    echo '2 1000 1300' > "$DIR/windows"
    case $ssh in
        ok) printf '1001 1001.2 0\n1003 1005.2 0\n' ;;
        lost) printf '1001 1001.2 0\n1003 1013 255\n' ;;
        none) echo '1001 1400 0' ;;
    esac > "$DIR/ssh.log"
    got=$(judged "$share" "$([ "$kill" = - ] && echo 0 || echo 1)" "$DIR")
    want=$(echo "$want" | tr _ ' ')
    case $want in pass) hit='PASS | PASS: ' ;; *) hit="$want" ;; esac
    case $got in *"$hit"*) r=as-wanted ;; *) r=NOT-AS-WANTED bad=1 ;; esac
    echo "$name: $r: $got" | sed 's/, "memory: .*" |/ |/'
done << 'ROWS'
# v's five runs on the LENOVO at 2f29b4e24, made from the figures of #6762.
v-half-11:38    pass                                50  88.5 20  88.5 101 stall ok
v-half-11:55    pass                                50  83.4 20  83.4 101 stall ok
v-half-12:01    pass                                50  84.1 20  84.1 101 stall ok
v-few-11:50     pass                                 6  35.8 20  35.8 101 stall ok
v-few-12:04     pass                                 6  22.3 20  22.3 101 stall ok
# The first of them with one thing wrong.
no-kill         no_worker_died                      50     -  0     -   0 -     ok
wrong-victim    killed_pid_42,_no_worker            50  88.5 20  88.5  42 stall ok
wrong-reason    gives_no_reason_stall               50     -  0  88.5 101 swap  ok
no-stall-line   logged_no_stall_before_the_kill     50     -  0  88.5 101 stall ok
held-too-long   45.0_s_after_the_stall_began        50  93.5 45  93.5 101 stall ok
kill-after-line 41.0_s_after_the_stall_began        50  68.5 20  89.5 101 stall ok
late-rule       103.4_s_after_the_touches_began     50 103.4 20 103.4 101 stall ok
late-rule-few   55.8_s_after_the_touches_began       6  55.8 20  55.8 101 stall ok
login-lost      1_ssh_probes_failed                 50  88.5 20  88.5 101 stall lost
no-login        no_ssh_probe_ended                  50  88.5 20  88.5 101 stall none
ROWS

while [ $# -ge 2 ]; do
    run=$1
    DIR=$run/target KMSG=$run/target/kmsg-2.log MEM_KIB=$(sed -n 's/^MEM_KIB=//p' "$run/target/state")
    mkdir "$W/kept"
    cp "$run/windows" "$run/ssh.log" "$W/kept/"
    echo "$(basename "$run"): $(judged "$2" "$(grep -c 'oom: killed pid' "$KMSG")" "$W/kept")" | sed 's/, "memory: .*" |/ |/'
    rm -r "$W/kept"
    shift 2
done
exit $bad
