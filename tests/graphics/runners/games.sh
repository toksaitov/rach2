#!/bin/sh
# games.sh: a native game's fixed replay with its frame times, inside a
# graphics guest or on a machine's own display, as an ordinary user, the way
# Linux's reference runs on the Lenovo took them.
#
#   games.sh [-d] [-s WxH] [-t SECONDS] [-o OUT] [-r REPLAYS] GAME
#
# Plays the game's fixed replay of REPLAYS (/usr/share/games/rach2/replays,
# which the games layer installs) once, fullscreen at WxH (1280x800) under a
# headless Weston of its own, or with -d on the caller's own Wayland display:
#
#   supertuxkart  SuperTuxKart's profile mode, its benchmark, with the
#                 arguments of supertuxkart.args: AI karts drive one track for
#                 a fixed span of the race's own time, and the game ends
#                 itself with its profile summary.
#   supertuxkart-i386
#                 the same race in the i386 SuperTuxKart of the x86-64 root's
#                 i386 layer, supertuxkart.i386-linux-gnu, on the i386 Mesa.
#   0ad           0 A.D.'s visual replay of 0ad-mainland/commands.txt, a
#                 recorded match of two AI players, played for 150 s after
#                 its loading screen and then ended.
#
# These are the replays, arguments, settings and environment of
# tools/lenovo/debian-ref/games.sh, which took Linux's numbers, and the
# measured window and figures are those of its frames.py, so that the two
# compare. -t gives the race SECONDS of its own time in place of
# supertuxkart.args's, and 0 A.D.'s window SECONDS in place of 150: the small
# form for a machine that draws a frame in seconds, as llvmpipe does under
# QEMU's TCG, whose numbers compare with nothing. Each game starts with a new
# home, so that no setting, save or cache of an earlier run is reused; Mesa's
# shader cache is guest-env.sh's. Run it with guest-env.sh's performance
# class.
#
# The frame times come from Mesa's Gallium HUD, hidden, which writes, at each
# frame a GL context presents, the time since the last in milliseconds to a
# file of GALLIUM_HUD_DUMP_DIR: the same on llvmpipe and on Crocus. The
# window starts 5 s after the last frame of 1 s or more in the dump's first
# 120 s, the end of the loading screen, and lasts to the end of the dump for
# SuperTuxKart and 150 s for 0 A.D.; games.sh ends 0 A.D. once the dump holds
# that whole window. It never starts before the game's own start, which comes
# later only where every frame lasts about a second, as under TCG: for 0 A.D.
# the frames the HUD had written when the engine printed GAME STARTED, and
# for either SuperTuxKart the race's frames counted back from the dump's end
# until they make the race's time, each giving at most 50 ms of it, as its main
# loop gives.
#
# OUT (.) gets the record, the game's log, 0 A.D.'s own logs in `0ad-logs`,
# `hud`, every frame time the HUD wrote, one a line, `frametimes`, the
# window's, and `summary`, a line each:
# the window's first and last frame of the dump and its seconds, the frames,
# the mean frame rate, the median, 90th, 99th and 99.9th percentiles and the
# largest frame time, in milliseconds, and the frames over 16.7, 33.3, 50 and
# 100 ms. It prints one line:
#
#   games: result: GAME frames N seconds S fps F median A p90 B p99 C
#       p99.9 D max E over50 G end END
#
# END is `profile`, SuperTuxKart's summary printed, or `window`, 0 A.D. still
# playing once the window was whole. The status is 0 when the game reached
# that end and the window has frames, and 1 otherwise; games.sh sets no time
# limit of its own.
#
# The race and SuperTuxKart's exit are judged apart. Before the result the
# runner prints
#
#   games: exit: GAME status N
#
# where N is 0, or 139 for the segmentation fault in which 1.4 ends its
# cleanup, on Debian as here: it frees its meshes through GL functions that
# SDL has unmapped with its window (dev-log/92-apps/upstream.md). 139 passes
# only in 1.4 and after the whole of the race's table; any other status
# fails. The table and the race's figures are read from the log that the game
# keeps in its home, written without a buffer, which OUT gets as
# GAME-stdout.log: the fault loses up to 4095 bytes of the game's output.
set -eu

RUNNER_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=common.sh
. "$RUNNER_DIR/common.sh"

own=1 out=. replays=/usr/share/games/rach2/replays size='' seconds=''
while getopts ds:t:o:r: o; do
    case $o in
        d) own=0 ;;
        s) size=$OPTARG ;;
        t) seconds=$OPTARG ;;
        o) out=$OPTARG ;;
        r) replays=$OPTARG ;;
        *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || {
    echo "usage: games.sh [-d] [-s WxH] [-t SECONDS] [-o OUT] [-r REPLAYS] supertuxkart|supertuxkart-i386|0ad" >&2
    exit 2
}
game=$1
PATH=$PATH:/usr/games
case $game in
    supertuxkart) program=supertuxkart span= ;;
    supertuxkart-i386) program=supertuxkart.i386-linux-gnu span= ;;
    0ad) program=pyrogenesis span=150 ;;
    *) echo "games: no game $game; supertuxkart, supertuxkart-i386 or 0ad" >&2; exit 2 ;;
esac
command -v "$program" > /dev/null || { echo "games: no $program" >&2; exit 1; }
case $seconds in
    '') ;;
    *[!0-9]* | 0*) echo "games: -t $seconds is no whole number of seconds" >&2; exit 2 ;;
    *) [ "$game" != 0ad ] || span=$seconds ;;
esac

runner_init games "$out"
RUNNER_GAME=''
if [ -n "$size" ]; then
    RUNNER_WIDTH=${size%x*}
    RUNNER_HEIGHT=${size#*x}
fi
size=${RUNNER_WIDTH}x$RUNNER_HEIGHT
runner_start plain
if [ "$own" = 1 ]; then
    runner_weston
else
    [ -n "${WAYLAND_DISPLAY:-}" ] || runner_die "-d needs WAYLAND_DISPLAY"
    runner_record "compositor the caller's, $WAYLAND_DISPLAY"
fi
runner_record "size $size"
[ -z "$seconds" ] || runner_record "seconds $seconds, the small form"

# game_stop: end the game's session, if it runs, and wait for it.
game_stop()
{
    [ -n "$RUNNER_GAME" ] || return 0
    kill -TERM "-$RUNNER_GAME" 2>/dev/null || true
    tries=0
    while kill -0 "$RUNNER_GAME" 2>/dev/null && [ "$tries" -lt 100 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    kill -KILL "-$RUNNER_GAME" 2>/dev/null || true
    wait "$RUNNER_GAME" 2>/dev/null || true
    RUNNER_GAME=
}
trap 'game_stop; runner_cleanup' EXIT

# A new home for the game, under the work directory, which the exit trap
# removes.
HOME=$RUNNER_WORK/home
mkdir -p "$HOME" "$RUNNER_WORK/hud"
export HOME
runner_record "cache game a new home"

# SDL on Wayland without libdecor, whose path draws nothing under cage, as
# the Linux runs had it; GL from the guest's Mesa through EGL. The HUD draws
# nothing and writes every frame.
SDL_VIDEODRIVER=wayland
SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0
GALLIUM_HUD=frametime
GALLIUM_HUD_VISIBLE=false
GALLIUM_HUD_PERIOD=0
GALLIUM_HUD_DUMP_DIR=$RUNNER_WORK/hud
LANG=C.UTF-8
export SDL_VIDEODRIVER SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR GALLIUM_HUD GALLIUM_HUD_VISIBLE \
    GALLIUM_HUD_PERIOD GALLIUM_HUD_DUMP_DIR LANG
for v in SDL_VIDEODRIVER SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR GALLIUM_HUD GALLIUM_HUD_VISIBLE \
    GALLIUM_HUD_PERIOD LANG; do
    runner_record "env $v=$(printenv "$v")"
done

# frames [SPAN [FROM]]: the window's frame times, one a line, after a line
# `# FIRST LAST` that gives its bounds in the dump, as frames.py chooses them
# but past the dump's first FROM frames; nothing while the dump does not yet
# reach the window's end, when SPAN is given.
frames()
{
    cat "$RUNNER_WORK/hud/"* 2>/dev/null | awk -v span="${1:-}" -v from="${2:-0}" '
        NF { v[++n] = $NF }
        END {
            t = 0; last = 0
            for (i = 1; i <= n && t <= 120000; i++) {
                if (v[i] >= 1000) last = i
                t += v[i]
            }
            t = 0
            for (i = last + 1; i <= n && t < 5000; i++) t += v[i]
            if (i <= from) i = from + 1
            start = i; t = 0
            for (; i <= n && (span == "" || t < span * 1000); i++) t += v[i]
            if (span != "" && t < span * 1000) exit
            printf "# %d %d\n", start - 1, i - 1
            for (j = start; j < i; j++) print v[j]
        }'
}

# table_whole LOG: whether SuperTuxKart's log has the race's table to its end,
# which is a row of dashes, the averages under it and an empty line, the
# last three lines that the game's `profile` component writes.
table_whole()
{
    awk '{ at = index($0, "] profile: ") }
        at { dashes = means; means = last; last = substr($0, at + 11) }
        END { exit !(dashes ~ /^-----/ && means ~ /[0-9]/ && last == "") }' "$1"
}

log=$out/$game.log
case $game in
    supertuxkart | supertuxkart-i386)
        args=$replays/supertuxkart.args
        [ -r "$args" ] || runner_die "no $args"
        words="$(grep -v '^#' "$args" | tr '\n' ' ')--fullscreen --screensize=$size"
        if [ -n "$seconds" ]; then
            words=$(echo "$words" | sed "s/--profile-time=[0-9]*/--profile-time=$seconds/")
        fi
        runner_record "case $game the profile race of $args"
        # The ELF header's fifth byte is its class: 1 for 32-bit, 2 for 64-bit.
        runner_record "program $(command -v "$program"), ELF class $(od -An -tu1 -j4 -N1 \
            "$(command -v "$program")" | tr -d ' ')"
        version=$("$program" --version 2>&1 |
            sed -n 's/.*\(SuperTuxKart, [0-9][^ ]*\)\.$/\1/p' | head -n 1)
        runner_record "game $version"
        runner_record "arguments $words"
        # shellcheck disable=SC2086 # the arguments are words
        "$program" $words > "$log" 2>&1 < /dev/null && status=0 || status=$?
        gamelog=${XDG_CONFIG_HOME:-$HOME/.config}/supertuxkart/config-0.10/stdout.log
        [ -f "$gamelog" ] ||
            runner_die "$program kept no log of its own, status $status: $(tail -n 3 "$log")"
        cp "$gamelog" "$out/$game-stdout.log"
        gamelog=$out/$game-stdout.log
        grep -q 'Number of frames: ' "$gamelog" ||
            runner_die "$program printed no profile summary, status $status: $(tail -n 3 "$gamelog")"
        case $status in
            0) ;;
            139)
                if [ "$version" != 'SuperTuxKart, 1.4' ] || ! table_whole "$gamelog"; then
                    runner_die "$program died of a segmentation fault that is not 1.4's known one: $(tail -n 3 "$gamelog")"
                fi
                ;;
            *) runner_die "$program failed after its race, status $status: $(tail -n 3 "$gamelog")" ;;
        esac
        runner_record "exit $status"
        echo "games: exit: $game status $status"
        runner_record "profile $(sed -n 's/.*\(Number of frames: .*\)/\1/p' "$gamelog" | tail -n 1)"
        race=$(echo "$words" | sed -n 's/.*--profile-time=\([0-9]*\).*/\1/p')
        from=$(cat "$RUNNER_WORK/hud/"* 2>/dev/null | awk -v race="$((race * 1000))" '
            NF { v[++n] = $NF }
            END { for (i = n; i >= 1 && t < race; i--) t += v[i] < 50 ? v[i] : 50; print i + 0 }')
        runner_record "start frame $from of the dump, the race's first counted back from its end"
        end=profile
        ;;
    0ad)
        replay=$replays/0ad-mainland/commands.txt
        [ -r "$replay" ] || runner_die "no $replay"
        runner_record "case 0ad the visual replay of $replay for $span s after its loading screen"
        runner_record "replay $(grep -c '^turn ' "$replay") turns, sha256 $(sha256sum "$replay" | cut -d' ' -f1)"
        runner_record "game $(pyrogenesis -version 2>/dev/null | head -n 1)"
        words="-replay-visual=$replay -conf=windowed:false -conf=xres:$RUNNER_WIDTH"
        words="$words -conf=yres:$RUNNER_HEIGHT -conf=sound.mastergain:0"
        runner_record "arguments $words"
        # shellcheck disable=SC2086 # the arguments are words
        setsid 0ad $words > "$log" 2>&1 < /dev/null &
        RUNNER_GAME=$!
        from=''
        while [ -z "$from" ] || [ -z "$(frames "$span" "$from" | head -n 1)" ]; do
            kill -0 "$RUNNER_GAME" 2>/dev/null ||
                runner_die "0 A.D. ended before its window was whole: $(tail -n 3 "$log")"
            if [ -z "$from" ] && grep -q 'GAME STARTED, ALL INIT COMPLETE' "$log"; then
                from=$(cat "$RUNNER_WORK/hud/"* 2>/dev/null | grep -c .)
                runner_record "start frame $from of the dump, when the engine printed GAME STARTED"
            fi
            sleep 1
        done
        game_stop
        end=window
        # The engine names the GL renderer in its own logs, not on its
        # output: system_info.txt's "Video Card" line.
        if [ -d "$HOME/.config/0ad/logs" ]; then
            cp -R "$HOME/.config/0ad/logs" "$out/0ad-logs"
        fi
        ;;
esac
renderer=$(sed -n 's/.*\(GL_RENDERER\|OpenGL renderer\)[^:=]*[:=] *//p' "$log" | head -n 1)
if [ -z "$renderer" ] && [ -r "$out/0ad-logs/system_info.txt" ]; then
    renderer=$(sed -n 's/^Video Card *: *//p' "$out/0ad-logs/system_info.txt" | head -n 1)
fi
runner_record "renderer $renderer"
runner_finish

[ -n "$(ls "$RUNNER_WORK/hud")" ] || runner_die "the HUD wrote no frame times"
cat "$RUNNER_WORK/hud/"* > "$out/hud"
frames "$span" "$from" > "$RUNNER_WORK/window"
sed 1d "$RUNNER_WORK/window" > "$out/frametimes"
[ -s "$out/frametimes" ] || runner_die "no frame in the window"
# frames.py's figures: of the window's sorted times, the one at the index
# that the quantile times the count gives, counted from 0, never past the
# largest.
sort -g "$out/frametimes" | awk -v bounds="$(sed -n '1s/^# //p' "$RUNNER_WORK/window")" '
    BEGIN { lim[1] = 16.7; lim[2] = 33.3; lim[3] = 50; lim[4] = 100 }
    { s[NR] = $1; t += $1; for (k = 1; k <= 4; k++) if ($1 > lim[k]) over[k]++ }
    function p(q,   i) { i = int(q * NR) + 1; return s[i > NR ? NR : i] }
    END {
        printf "window %s\nseconds %.3f\nframes %d\nfps %.2f\n", bounds, t / 1000, NR, NR * 1000 / t
        printf "median %.2f\np90 %.2f\np99 %.2f\np99.9 %.2f\nmax %.2f\n",
            p(0.5), p(0.9), p(0.99), p(0.999), s[NR]
        printf "over16.7 %d\nover33.3 %d\nover50 %d\nover100 %d\n", over[1] + 0, over[2] + 0,
            over[3] + 0, over[4] + 0
    }' > "$out/summary"
echo "end $end" >> "$out/summary"
v()
{
    awk -v k="$1" '$1 == k { print $2 }' "$out/summary"
}
echo "games: result: $game frames $(v frames) seconds $(v seconds) fps $(v fps) median $(v median)" \
    "p90 $(v p90) p99 $(v p99) p99.9 $(v p99.9) max $(v max) over50 $(v over50) end $end" |
    tee -a "$out/results"
