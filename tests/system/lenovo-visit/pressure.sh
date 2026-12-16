#!/bin/sh
# Run the four-user memory pressure check as root on the disposable kernel
# trial. The host probes SSH for the same three minutes and keeps netconsole.
set -eu
cg=/sys/fs/cgroup
groups=
work=
# clean: kill only this run's groups and wait for those processes to leave.
clean()
{
    for group in $groups; do
        echo 1 > "$group/cgroup.kill"
        until grep -qx 'populated 0' "$group/cgroup.events"; do sleep 1; done
        rmdir "$group"
    done
    [ -z "$work" ] || rm -rf "$work"
}
trap clean EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# The fixture's tail is a BusyBox link. Give the executable its own name
# so the kernel's OOM log distinguishes it from the other applets.
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-visit-pressure.XXXXXX")
tailbin=$(command -v tail)
case $tailbin in
    /*) ;;
    tail) tailbin=/bin/busybox ;;
    *) echo "press: cannot find the tail executable" >&2; exit 1 ;;
esac
cp -L "$tailbin" "$work/tail"
chmod 755 "$work" "$work/tail"

grep -qw memory "$cg/cgroup.controllers"
grep -qw pids "$cg/cgroup.controllers"
echo '+cpu +memory +pids' > "$cg/cgroup.subtree_control"
avail=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
limit=$((avail * 9 * 1024 / 40))
before=$(dmesg | grep -c 'memory: oom: killed' || :)
echo "press: MemAvailable $avail kB, memory.max $limit bytes for each of four users"
for user in 1 2 3 4; do
    group=$cg/visit-6318-$user
    mkdir "$group"
    groups="$groups $group"
    echo "$limit" > "$group/memory.max"
    echo 64 > "$group/pids.max"
    sh -c 'echo $$ > "$1/cgroup.procs" && exec setuidgid "$2" sh -c "
        while :; do
            \"\$1\" /dev/zero &
            \"\$1\" /dev/zero &
            wait
        done" pressure "$3"
    ' pressure "$group" "$((40000 + user))" "$work/tail" </dev/null >/dev/null 2>&1 &
done
sample=0
while [ "$sample" -lt 18 ]; do
    # Sample process 1 and the pressure counters ten seconds apart.
    sleep 10
    sample=$((sample + 1))
    kill -0 1
    printf 'press: %ds available %s kB' "$((sample * 10))" \
        "$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)"
    for group in $groups; do
        printf ' %s %s MiB kills %s' "${group##*-}" \
            "$(($(cat "$group/memory.current") / 1048576))" \
            "$(awk '/^oom_kill / {print $2}' "$group/memory.events")"
    done
    printf '\n'
done
status=0
for group in $groups; do
    echo 1 > "$group/cgroup.kill"
    until grep -qx 'populated 0' "$group/cgroup.events"; do sleep 1; done
    max=$(cat "$group/memory.max")
    peak=$(cat "$group/memory.peak")
    kills=$(awk '/^oom_kill / {print $2}' "$group/memory.events")
    echo "press: ${group##*/} max $max peak $peak oom_kill $kills"
    if [ "$peak" -gt "$max" ] || [ "$kills" -lt 3 ]; then status=1; fi
done
if dmesg | grep 'memory: oom: killed' | sed -n "$((before + 1)),\$p" | grep -v '(tail)'; then
    status=1
fi
[ "$status" -eq 0 ] || exit 1
echo 'press: PASS'
