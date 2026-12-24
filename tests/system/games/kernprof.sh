#!/bin/sh
# kernprof.sh OUT GAME...: each GAME once through lenovo.sh, with the GPU's
# clock pinned at 1000 MHz and debugfs's calls and profile (debugfs(5)) zeroed
# before the run and read after it, with /proc/stat around it, for the split
# of the kernel's time by system call, ioctl request and function
# (dev-log/80-games/80-41.md, 80-75.md). The profile samples every tick that
# finds a processor in the kernel. Run as root on the trial root, beside
# lenovo.sh; OUT/GAME gets lenovo.sh's output and calls, profile, stat-before
# and stat-after. audio-* snapshots separate the game from the report reads
# when a refill comes late. lenovo.sh and its runners, tests/graphics/runners,
# are copied beside this script, as the trial's payload lays them out. An exit
# trap, an interrupted run's too, puts the clock's minimum back and stops the
# profile.
set -u

[ $# -ge 2 ] || { echo "usage: kernprof.sh OUT GAME..." >&2; exit 2; }
out=$1
shift
d=/sys/kernel/debug
gpu=/sys/class/drm/card0
here=$(dirname "$0")
[ -w "$d/calls" ] || { echo "kernprof: no $d/calls" >&2; exit 1; }
[ -f "$here/lenovo.sh" ] || { echo "kernprof: no $here/lenovo.sh" >&2; exit 1; }
min=$(cat "$gpu/gt_min_freq_mhz")
khda=''
for p in /proc/[0-9]*/comm; do
    if [ "$(cat "$p" 2>/dev/null)" = khda ]; then
        khda=${p%/comm}
        break
    fi
done
# Keep the audio counters on either side of each operation under study.
audio_snapshot() {
    [ -r /proc/audio ] || return 0
    {
        cat /proc/uptime /proc/audio
        if [ -n "$khda" ]; then cat "$khda/schedstat"; fi
        grep hda /proc/interrupts
    } > "$o/audio-$1"
}
# shellcheck disable=SC2329 # the exit trap calls it
restore() {
    echo 0 > "$d/profile"
    echo "$min" > "$gpu/gt_min_freq_mhz"
    echo "kernprof: clock minimum back at $(cat "$gpu/gt_min_freq_mhz") MHz"
}
trap restore EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
echo 1000 > "$gpu/gt_min_freq_mhz"
status=0
for g; do
    o=$out/$g
    mkdir -p "$o"
    audio_snapshot before
    cat /proc/stat > "$o/stat-before"
    echo 0 > "$d/calls"
    echo kernel > "$d/profile"
    sh "$here/lenovo.sh" -n 1 "$o" "$g" || status=1
    audio_snapshot after-game
    cat "$d/calls" > "$o/calls"
    audio_snapshot after-calls
    cat "$d/profile" > "$o/profile"
    audio_snapshot after-profile
    cat /proc/stat > "$o/stat-after"
    echo "kernprof: $g: $(grep -c . "$o/calls") lines of calls, $(head -n 1 "$o/profile")"
done
exit $status
