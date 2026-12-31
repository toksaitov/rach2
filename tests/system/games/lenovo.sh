#!/bin/sh
# lenovo.sh: the native games' fixed replays on the GNU root's own desktop
# session, on the panel, judged against Linux's frame times on the Lenovo.
#
#   sh lenovo.sh [-n RUNS] [-s WxH] [-t SECONDS] [-r RUNNERS] [-u USER]
#       OUT [GAME...]
#
# Run as root on a GNU root with the desktop's supervisor (vendor/gnu/desktop),
# by hand or as the native cases games/GAME (tests/native/gpu.cases), in its
# kiosk session, which `desktopctl choose kiosk` and `start` run when no kiosk
# serves and SIGUSR2 ends at the exit, starting again the session it replaced:
# Weston's kiosk-shell on the DRM device as USER (desktop), with PulseAudio on
# /dev/dsp. Each GAME, by default supertuxkart, 0ad and supertuxkart-i386, plays
# its replay RUNS times (2), one run after another, through RUNNERS' games.sh -d
# (/tmp/graphics/runners) as USER, fullscreen at WxH (1366x768, the panel's
# mode) on the session's display, as Linux's runs on the Lenovo played them
# under cage (dev-log/80-games/80-2.md). -s and -t give games.sh its small form,
# for a machine that draws a frame in seconds; a run of the small form is not
# judged.
#
# Mesa's shader cache is OUT/cache, which every run shares, so that a
# game's first run starts with it empty and its second finds it warm, as
# Linux's runs found it.
#
# The volume is set to 1 before each game, and again 5 s and 30 s after its
# start, once the game has opened its sound; `mixer vol` is read every 10 s
# while it plays and logged, not changed. The GPU's clock,
# gt_act_freq_mhz, is read every second, as Linux's runs read theirs.
#
# OUT gets the record of the session, `session`, the volume's log, `volume`,
# and for each run a directory GAME-N with games.sh's output, its summary
# and frame times, `freq`, the clock's samples, `rps-boost-info`, the GPU's
# boost counters when i915 exposes them, and `dmesg`, the kernel's log
# at the run's end, which holds the lines of rach2.trace=enosys before the
# log's 16 KiB turn over. The 64-bit games also save stat-before and
# stat-after, /proc/stat's processor times around the run, and print the
# ratio of system to user time. The raw snapshots go to stdout too, since a
# native case removes its workspace. Their GPU minimum is 1000 MHz for
# the run and restored on exit, so that the ratio is taken at one clock; a
# forced stop skips this script's exit trap, so the native cases also take
# the gpumin fixture, with which etude-guest writes the minimum back once
# every process of the case has ended (tests/native/gpu.cases).
# Each run prints its
# games.sh result line and then one line:
#
#   lenovo-games: result: GAME-N median A p90 B p99 C against Linux's
#       A' B' C': pass | fail | not judged
#
# where pass means each of the three percentiles is at most 10% over
# Linux's, the mean of its two Wayland runs. The i386 game, which Linux did
# not run, is set beside the 64-bit game's numbers and not judged, nor is
# the small form. The
# last line is `lenovo-games: result: pass` or `fail`, and the status 0 when
# every run reached its end and every judged run passed.
set -eu

runs=2 size=1366x768 seconds='' runners=/tmp/graphics/runners user=desktop
while getopts n:s:t:r:u: o; do
    case $o in
        n) runs=$OPTARG ;;
        s) size=$OPTARG ;;
        t) seconds=$OPTARG ;;
        r) runners=$OPTARG ;;
        u) user=$OPTARG ;;
        *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || {
    echo "usage: lenovo.sh [-n RUNS] [-s WxH] [-t SECONDS] [-r RUNNERS] [-u USER] OUT [GAME...]" >&2
    exit 2
}
out=$1
shift
[ $# -ge 1 ] || set -- supertuxkart 0ad supertuxkart-i386
[ "$(id -u)" = 0 ] || { echo "lenovo-games: run as root" >&2; exit 2; }
[ -r "$runners/games.sh" ] || { echo "lenovo-games: no $runners/games.sh" >&2; exit 1; }
# The user's shell runs games.sh from the run's own directory, so both
# paths are made absolute, as a native case gives them relative to its
# workspace (tests/native/gpu.cases).
runners=$(cd "$runners" && pwd)
mkdir -p "$out"
out=$(cd "$out" && pwd)
uid=$(id -u "$user")
run=/run/user/$uid
pidfile=/run/rach2-desktop.pid
started=0
sample=''
volumes=''
clock_file=''
clock_min=''
# stop: end the samplers.
stop()
{
    for p in $sample $volumes; do
        kill "$p" 2>/dev/null || :
        wait "$p" 2>/dev/null || :
    done
    sample='' volumes=''
}
# cleanup: restore the GPU minimum after ending the samplers, and end the
# desktop's session when this script started it, waiting until no Weston
# runs, 600 tries of 0.1 s at most, so that the next case finds none and
# starts its own instead of drawing in one about to end.
cleanup()
{
    stop
    if [ -n "$clock_file" ]; then
        echo "$clock_min" > "$clock_file"
    fi
    if [ "$started" = 1 ] && [ -f "$pidfile" ]; then
        kill -USR2 "$(cat "$pidfile")" 2>/dev/null || :
        tries=0
        while pgrep -x weston > /dev/null && [ "$tries" -lt 600 ]; do
            tries=$((tries + 1))
            sleep 0.1
        done
        [ "$tries" -lt 600 ] || echo "lenovo-games: session: weston did not end" >&2
        desktop_restore || echo "lenovo-games: session: $found_session did not start again" >&2
    fi
}
# The session that served before, by the supervisor's state, and the saved
# choice; desktop_restore starts it again once the kiosk has stopped.
found_session='' found_choice=''
desktop_restore()
{
    [ -n "$found_session" ] || return 0
    [ "$found_session" = "$found_choice" ] || desktopctl choose "$found_session" > /dev/null || return 1
    desktop_start
}
# desktop_start: have the supervisor start its session, and wait until the
# one it starts for this request serves; 1 when that one ends first. An
# earlier session, about to end, may have the same socket and a Weston.
desktop_start()
{
    reply=$(desktopctl start) || return 1
    desktopctl wait "${reply#accepted }" > /dev/null
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# session_up: whether the user's compositor runs and its socket is there.
session_up()
{
    [ -S "$run/wayland-0" ] && pgrep -x weston > /dev/null
}
# The desktop's supervisor starts the kiosk when none runs, in place of any
# other session, and the exit trap ends one started here with SIGUSR2.
# Weston and PulseAudio start apart, so the games wait for
# PulseAudio's socket too.
if ! session_up; then
    # The supervisor writes its pid once udev has settled and seatd is up,
    # which a case run just after the boot may come before.
    tries=0
    until [ -s "$pidfile" ]; do
        tries=$((tries + 1))
        [ "$tries" -lt 600 ] || { echo "lenovo-games: no desktop session and no supervisor" >&2; exit 1; }
        sleep 0.1
    done
    found_session=$(desktopctl current | awk '$1 == "session" && $2 != "none" { print $2 }')
    found_choice=$(desktopctl current | awk '$1 == "choice" { print $2 }')
    started=1
    desktopctl choose kiosk > /dev/null
    { desktop_start && session_up; } ||
        { echo "lenovo-games: no desktop session: no $run/wayland-0" >&2; exit 1; }
fi
tries=0
until [ -S "$run/pulse/native" ]; do
    tries=$((tries + 1))
    [ "$tries" -lt 600 ] || { echo "lenovo-games: no sound server: no $run/pulse/native" >&2; exit 1; }
    sleep 0.1
done
judged=1
[ "$size" = 1366x768 ] && [ -z "$seconds" ] || judged=0

# Linux's median, 90th and 99th percentiles in ms on the Lenovo, the mean of
# its two Wayland runs under cage with translation off (80-2.md).
linux()
{
    case $1 in
        supertuxkart | supertuxkart-i386) echo 14.72 16.96 19.14 ;;
        0ad) echo 17.06 19.40 36.135 ;;
    esac
}

mkdir -p "$out"
chmod 0755 "$out"
rm -rf "$out/cache"
install -d -o "$user" -m 0755 "$out/cache"
freq=''
for f in /sys/class/drm/card*/gt_act_freq_mhz; do
    [ -r "$f" ] && freq=$f && break
done
{
    echo "cmdline $(cat /proc/cmdline)"
    echo "kernel $(uname -sr)"
    echo "user $user uid $uid"
    ls -l "$run/wayland-0" "$run/pulse/native" 2>&1
    echo "freq ${freq:-none}"
    grep -E 'Loading module|DRM backend|GL renderer|Output .* mode|kiosk' \
        /var/log/services 2>/dev/null | tail -n 20
    echo "volume $(mixer vol)"
} > "$out/session"


# time_snapshot WHEN: keep the processors' times.
time_snapshot()
{
    cat /proc/stat > "$dir/stat-$1"
}

# time_result: print the system and user time of the run and their ratio.
time_result()
{
    time_status=0
    for snapshot in stat-before stat-after; do
        sed "s/^/lenovo-games: $game-$n $snapshot: /" "$dir/$snapshot" || time_status=1
    done
    awk -v game="$game-$n" '
        $1 == "cpu" {
            sign = FILENAME == ARGV[1] ? -1 : 1
            user += sign * ($2 + $3) / 100
            stime += sign * $4 / 100
        }
        END {
            if (user <= 0 || stime < 0) {
                print "lenovo-games: invalid processor time window" > "/dev/stderr"
                exit 1
            }
            printf "lenovo-games: result: %s system %.3f s, user %.3f s, system/user %.3f (under 0.5)\n",
                game, stime, user, stime / user
        }' "$dir/stat-before" "$dir/stat-after" || time_status=1
    return "$time_status"
}

failed=0
for game in "$@"; do
    n=1
    while [ "$n" -le "$runs" ]; do
        dir=$out/$game-$n
        rm -rf "$dir"
        install -d -o "$user" -m 0755 "$dir"
        measure=0
        case $game in
            supertuxkart | 0ad)
                measure=1
                if [ -z "$clock_file" ]; then
                    [ -n "$freq" ] || { echo "lenovo-games: no GPU clock" >&2; exit 1; }
                    minimum=${freq%gt_act_freq_mhz}gt_min_freq_mhz
                    clock_min=$(cat "$minimum")
                    clock_file=$minimum
                    echo 1000 > "$clock_file"
                fi
                ;;
        esac
        mixer vol 1 > /dev/null
        echo "$(date +%T) $game-$n start, volume $(mixer vol)" >> "$out/volume"
        if [ -n "$freq" ]; then
            (while :; do echo "$(cat /proc/uptime | cut -d' ' -f1) $(cat "$freq")"; sleep 1; done) \
                > "$dir/freq" &
            sample=$!
        fi
        if [ "$measure" = 1 ]; then time_snapshot before; fi
        # shellcheck disable=SC2016 # the user's shell expands the words
        su -s /bin/sh "$user" -c 'cd "$1" && XDG_RUNTIME_DIR=$2 WAYLAND_DISPLAY=wayland-0 \
            PULSE_SERVER=unix:$2/pulse/native MESA_SHADER_CACHE_DIR=$7 \
            exec sh "$3/games.sh" -d -s "$4" ${5:+-t "$5"} -o "$1" "$6"' \
            lenovo "$dir" "$run" "$runners" "$size" "$seconds" "$game" "$out/cache" \
            > "$dir/lenovo.out" 2>&1 < /dev/null &
        game_pid=$!
        (
            t=0
            while kill -0 "$game_pid" 2>/dev/null; do
                sleep 5
                t=$((t + 5))
                case $t in
                    5 | 30) mixer vol 1 > /dev/null ;;
                esac
                [ $((t % 10)) -ne 0 ] || echo "$(date +%T) $game-$n ${t}s volume $(mixer vol)"
            done
        ) >> "$out/volume" &
        volumes=$!
        status=0
        wait "$game_pid" || status=$?
        if [ "$measure" = 1 ]; then time_snapshot after; fi
        stop
        if [ "$measure" = 1 ]; then time_result || failed=1; fi
        echo "$(date +%T) $game-$n end, status $status, volume $(mixer vol)" >> "$out/volume"
        dmesg > "$dir/dmesg" 2>&1 || :
        if [ -r /sys/kernel/debug/dri/0/i915_rps_boost_info ]; then
            cat /sys/kernel/debug/dri/0/i915_rps_boost_info > "$dir/rps-boost-info"
        fi
        line=$(grep 'games: result: ' "$dir/lenovo.out" | tail -n 1) || line=''
        if [ "$status" -ne 0 ] || [ -z "$line" ]; then
            echo "lenovo-games: result: $game-$n fail: games.sh status $status: $(tail -n 3 "$dir/lenovo.out")"
            failed=1
            n=$((n + 1))
            continue
        fi
        echo "$line"
        gated=$judged
        [ "$game" != supertuxkart-i386 ] || gated=0
        verdict=$(awk -v judged="$gated" -v ref="$(linux "$game")" '
            $1 == "median" || $1 == "p90" || $1 == "p99" { v[$1] = $2 }
            END {
                split(ref, l, " ")
                ok = v["median"] <= 1.1 * l[1] && v["p90"] <= 1.1 * l[2] && v["p99"] <= 1.1 * l[3]
                printf "median %s p90 %s p99 %s against Linux'"'"'s %s %s %s: %s\n",
                    v["median"], v["p90"], v["p99"], l[1], l[2], l[3],
                    judged ? (ok ? "pass" : "fail") : "not judged"
            }' "$dir/summary")
        echo "lenovo-games: result: $game-$n $verdict"
        case $verdict in *': fail') failed=1 ;; esac
        n=$((n + 1))
    done
done
if [ "$failed" = 0 ]; then
    echo "lenovo-games: result: pass"
else
    echo "lenovo-games: result: fail"
    exit 1
fi
