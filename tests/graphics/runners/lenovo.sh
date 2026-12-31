#!/bin/sh
# lenovo.sh: one of the Lenovo's GPU conformance cases (tests/native/gpu.cases):
# a runner on the machine's own GPU and display, judged against Linux's run
# on the same machine.
#
#   lenovo.sh igt LIST PART REF
#   lenovo.sh piglit PART REF
#   lenovo.sh deqp SUITE START/EVERY REF
#   lenovo.sh glmark2 gl|es2 REF
#   lenovo.sh webgl BROWSER CHUNK REF
#   lenovo.sh gate glmark2 gl|es2 GATE
#   lenovo.sh gate probe BROWSER GATE
#
# Run as root from a directory that holds the runners and the files the case
# names, as etude-guest's workspace holds them; it writes the runner's output
# under ./out. REF and GATE are files there, Linux's results for the case and
# the speed gate's settings, or `-`, which makes the run a reference and
# judges nothing; `exclusions`, when there, is the owner's list of approved
# differences, which judge.py takes for igt, piglit, deqp and webgl. The
# cases:
#
#   igt      igt.sh, as root, on the lines of LIST from its `# part PART` to
#            the next part, or on the test program PART of LIST, with the
#            session's compositor stopped, since IGT's display tests take
#            the card's master as Linux's run did with none; judged by
#            name over the part's subtests
#   piglit   piglit.sh's PART on the GPU through GBM, as the session's user,
#            without judging the tests piglit-lenovo.flakes names when it is
#            there
#   deqp     deqp.sh's SUITE, every EVERYth case from the STARTth, as root,
#            as step 9 ran it
#   glmark2  glmark2.sh's validation of each scene, fullscreen on the
#            session's compositor, as the session's user
#   webgl    webgl.sh's CHUNK of the WebGL 2.0.1 list in BROWSER, on the
#            session's compositor, as the session's user, without the pages
#            of webgl-lenovo.omit when it is there, judged against the same
#            pages of REF, all of the browser's chunks
#   gate     glmark2.sh's benchmark of API, or probe.sh in BROWSER, on the
#            session's compositor, as the session's user, judged by
#            `judge.py gate`
#
# The session is Rach2's desktop: its user `desktop`, runtime directory
# /run/user/1001 and display wayland-0, the kiosk's, which `desktopctl
# choose kiosk` and `start` run and SIGUSR2 to /run/rach2-desktop.pid's
# supervisor ends; the runner leaves the session as it found it, the kiosk
# running when it ran, another session started again when one ran, and
# otherwise none. LENOVO_USER, LENOVO_RUNTIME
# and LENOVO_DISPLAY name another, such as Debian's on the same machine;
# LENOVO_IGT, the IGT stage's directory, LENOVO_CTS, VK-GL-CTS's, and
# LENOVO_WEBGL, the WebGL suite's sdk/tests, other copies of those;
# LENOVO_THREADS, when not empty, gives probe.sh -t, its threads' snapshots,
# which the gate's own runs leave out. LENOVO_ROUNDS names one draw for
# probe.sh -r, instead of using LENOVO_THREADS. A run uses guest-env.sh,
# with Mesa's shader cache emptied first. It prints the runner's lines and
# the judge's, for igt the end of IGT's own output for each subtest worse
# than the reference, since the case keeps only what it prints, and exits 0
# when both pass.
set -eu

here=$(pwd)
user=${LENOVO_USER:-desktop}
runtime=${LENOVO_RUNTIME:-/run/user/1001}
display=${LENOVO_DISPLAY:-wayland-0}
pidfile=/run/rach2-desktop.pid
out=$here/out
work='' found=0 found_session='' found_choice=''

usage()
{
    sed -n '6,12p' "$0" | sed 's/^# *//' >&2
    exit 2
}

die()
{
    echo "lenovo: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$work" ] || rm -rf "$work"
    (session_restore) || echo "lenovo: session: not left as it was found" >&2
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# desktop_state KEY: the value of KEY in the supervisor's state, as
# desktopctl current prints it, or nothing when there is no supervisor.
desktop_state()
{
    [ -f "$pidfile" ] || return 0
    desktopctl current 2> /dev/null | awk -v k="$1" '$1 == k { print $2 }'
}

# session_stop: have the desktop's supervisor end whatever session it runs,
# so that a test may take the card's master, and wait until the supervisor
# runs none and no compositor is left.
session_stop()
{
    s=$(desktop_state session)
    { [ -n "$s" ] && [ "$s" != none ]; } || pgrep -x weston > /dev/null || return 0
    [ -f "$pidfile" ] || die "a compositor not the desktop's holds the display: $(pgrep -l -x weston | tr '\n' ' ')"
    kill -USR2 "$(cat "$pidfile")"
    tries=0
    while pgrep -x weston > /dev/null || [ "$(desktop_state session)" != none ]; do
        tries=$((tries + 1))
        [ "$tries" -lt 600 ] || die "the session did not end in 600 tries"
        sleep 0.1
    done
    echo "lenovo: session: stopped"
}

# desktop_start: have the supervisor start its session, and wait until the
# one it starts for this request serves; 1 when that one ends first. An
# earlier session, about to end, may have the same socket and a compositor.
desktop_start()
{
    reply=$(desktopctl start) || return 1
    desktopctl wait "${reply#accepted }" > /dev/null
}

# session_start: have the desktop's supervisor start the kiosk, in place of
# its saved choice until the session's stop, when its compositor is not up,
# and wait until it serves.
session_start()
{
    socket=$runtime/$display
    if [ ! -S "$socket" ] || ! pgrep -x weston > /dev/null; then
        [ -f "$pidfile" ] || die "no session compositor at $socket and no desktop supervisor"
        desktopctl choose kiosk > /dev/null || die "the supervisor refused the kiosk"
        { desktop_start && [ -S "$socket" ]; } || die "the session made no socket $socket"
        echo "lenovo: session: started"
    fi
}

# session_restore: leave the session as the runner found it: the kiosk
# running, or another session started again from the choice it ran by, or
# none.
# shellcheck disable=SC2329 # the exit trap runs it
session_restore()
{
    if [ "$found" = 1 ]; then
        session_start
        return
    fi
    session_stop
    [ -n "$found_session" ] || return 0
    [ "$found_session" = "$found_choice" ] || desktopctl choose "$found_session" > /dev/null
    desktop_start || die "$found_session did not start again"
    echo "lenovo: session: $found_session started again"
}

# The session found: the kiosk's compositor serving, or another session the
# supervisor runs, and the choice it would start.
found_session=$(desktop_state session) found_choice=$(desktop_state choice)
[ "$found_session" != none ] || found_session=''
if [ -S "$runtime/$display" ] && pgrep -x weston > /dev/null; then
    found=1 found_session=''
fi

# prepare: a work directory with a copy of the runners, which an ordinary
# user can read and write, and the empty output directory.
prepare()
{
    rm -rf "$out"
    mkdir -p "$out"
    work=$(mktemp -d "${TMPDIR:-/tmp}/lenovo.XXXXXX")
    for f in "$here"/*.sh "$here"/*.py "$here"/*.html; do
        [ -f "$f" ] && cp "$f" "$work/"
    done
    mkdir "$work/out" "$work/tmp"
    chmod 755 "$work"
}

# run AS CLASS RUNNER [ARGUMENT...]: run a runner of the work directory as
# root or as the session's user (AS `root` or `user`), in guest-env.sh's
# CLASS, with its output in the work directory's out.
run()
{
    as=$1 class=$2
    shift 2
    {
        echo "set -e"
        echo "cd '$work'"
        echo "TMPDIR='$work/tmp' GRAPHICS_CLASS=$class GRAPHICS_DONE=1"
        echo "MESA_SHADER_CACHE_DIR='$work/tmp/shader-cache'"
        echo "export TMPDIR GRAPHICS_CLASS GRAPHICS_DONE MESA_SHADER_CACHE_DIR"
        if [ "$as" = user ]; then
            echo "HOME='$work' XDG_RUNTIME_DIR='$runtime' WAYLAND_DISPLAY='$display' RUNNER_SESSION=1"
            echo "export HOME XDG_RUNTIME_DIR WAYLAND_DISPLAY RUNNER_SESSION"
        fi
        echo ". ./guest-env.sh"
        echo "graphics_env > '$work/tmp/graphics.env'"
        printf 'sh'
        for a; do
            printf " '%s'" "$a"
        done
        echo
    } > "$work/run.sh"
    status=0
    if [ "$as" = user ]; then
        chown -R "$user" "$work"
        su -s /bin/sh "$user" -c "sh '$work/run.sh'" || status=$?
    else
        sh "$work/run.sh" || status=$?
    fi
    cp -R "$work/out/." "$out/"
    return "$status"
}

# igt_output RESULTS NAMES: print the end of igt's own output for each
# subtest of the file NAMES that igt_runner's RESULTS hold, its stdout, stderr
# and the kernel's log, since a case keeps only what it prints. Bounded: the
# first 20 subtests, the last 30 lines of each stream and 20 of the log, each
# line cut at 240 bytes.
igt_output()
{
    python3 -I - "$1" "$2" << 'EOF'
import json, sys
try:
    with open(sys.argv[1], encoding="utf-8", errors="replace") as f:
        tests = json.load(f)["tests"]
except (OSError, ValueError, KeyError) as e:
    print("igt: output: no results to read: %s" % e)
    sys.exit(0)
with open(sys.argv[2], encoding="utf-8") as f:
    names = [line.strip() for line in f if line.strip()]
for name in names[:20]:
    t = tests.get(name)
    if t is None:
        print("igt: output: %s: not in the results" % name)
        continue
    for stream, keep in (("out", 30), ("err", 30), ("dmesg", 20)):
        lines = (t.get(stream) or "").splitlines()
        if len(lines) > keep:
            print("igt: %s: %s: %d lines before these left out" % (stream, name, len(lines) - keep))
        for line in lines[-keep:]:
            print("igt: %s: %s: %s" % (stream, name, line[:240]))
if len(names) > 20:
    print("igt: output: %d more subtests worse, their output left out" % (len(names) - 20))
EOF
}

# judge KIND ARGUMENT...: judge.py's KIND, with the exclusions when there are
# any and KIND takes them: results, deqp and webgl do; glmark2's validations
# and the gate do not, and judge.py refuses an option it does not take.
judge()
{
    kind=$1
    shift
    set -- "$kind" "$@"
    case $kind in
        results | deqp | webgl)
            [ ! -f "$here/exclusions" ] || set -- "$@" -x "$here/exclusions"
            ;;
    esac
    python3 -I "$here/judge.py" "$@"
}

# mixer_low: the volume at the step's level before a browser may play.
mixer_low()
{
    if command -v mixer > /dev/null; then
        mixer vol 1 > /dev/null || true
    fi
}

[ $# -ge 1 ] || usage
[ "$(id -u)" = 0 ] || die "run as root"
kind=$1
shift
case $kind:$# in
    igt:3 | piglit:2 | deqp:3 | glmark2:2 | webgl:3 | gate:3) ;;
    *) usage ;;
esac
ref=$(eval echo "\${$#}")
[ "$ref" = - ] || [ -f "$here/$ref" ] || die "no file $ref"
prepare
status=0
case $kind in
    igt)
        list=$1 part=$2
        [ -f "$here/$list" ] || die "no list $list"
        awk -v p="# part $part" '$0 == p { on = 1; next } /^# part / { on = 0 } on' \
            "$here/$list" > "$work/part.list"
        session_stop
        if [ -s "$work/part.list" ]; then
            run root conformance igt.sh -l "$work/part.list" ${LENOVO_IGT:+-t "$LENOVO_IGT"} \
                -o "$work/out" || status=$?
        else
            run root conformance igt.sh -l "$here/$list" ${LENOVO_IGT:+-t "$LENOVO_IGT"} \
                -o "$work/out" "$part" || status=$?
        fi
        if [ "$ref" != - ] && [ ! -f "$out/list" ]; then
            echo "lenovo: igt: igt.sh listed no subtests of the part; nothing judged" >&2
            status=1
        elif [ "$ref" != - ]; then
            sed 's/^/=/' "$out/list" > "$work/scope"
            cat "$out"/*.results > "$work/got" 2> /dev/null || : > "$work/got"
            judge results "$here/$ref" "$work/got" -s "$work/scope" > "$work/judge.out" || status=1
            cat "$work/judge.out"
            sed -n 's/^judge: worse: \([^ :]*\): .*/\1/p' "$work/judge.out" > "$work/worse"
            [ ! -s "$work/worse" ] || igt_output "$out/results.json" "$work/worse" || true
        fi
        ;;
    piglit)
        part=$1
        run user conformance piglit.sh -p gbm -o "$work/out" "$part" || status=$?
        if [ "$ref" != - ]; then
            # The empty SAMPLE takes the whole reference, within the scope.
            set -- "$here/$ref" "$out/$part.results"
            [ ! -f "$here/piglit-lenovo.flakes" ] || set -- "$@" '' "$here/piglit-lenovo.flakes"
            judge results "$@" -s "$out/$part.scope" || status=1
        fi
        ;;
    deqp)
        suite=$1 start=${2%/*} every=${2#*/}
        run root conformance deqp.sh -e "$every" -s "$start" ${LENOVO_CTS:+-c "$LENOVO_CTS"} \
            -o "$work/out" "$suite" || status=$?
        if [ "$ref" != - ]; then
            if [ -s "$out/flakes" ]; then
                judge deqp "$here/$ref" "$out/results.csv.gz" "$out/flakes" || status=1
            else
                judge deqp "$here/$ref" "$out/results.csv.gz" || status=1
            fi
        fi
        ;;
    glmark2)
        session_start
        run user performance glmark2.sh -a "$1" -m validate -o "$work/out" || status=$?
        [ "$ref" = - ] || judge glmark2 "$here/$ref" "$out/validations" || status=1
        ;;
    webgl)
        browser=$1 chunk=$2
        session_start
        mixer_low
        omit=''
        if [ -f "$here/webgl-lenovo.omit" ]; then
            cp "$here/webgl-lenovo.omit" "$work/"
            omit=$work/webgl-lenovo.omit
        fi
        run user conformance webgl.sh -b "$browser" ${LENOVO_WEBGL:+-s "$LENOVO_WEBGL"} \
            ${omit:+-x "$omit"} -o "$work/out" "$chunk" || status=$?
        mixer_low
        if [ "$ref" != - ]; then
            pages=$out/$browser-2.0.1-$(printf '%02d' "$chunk").pages
            awk -v lo=$((chunk * 250)) -v hi=$((chunk * 250 + 249)) '$1 >= lo && $1 <= hi' \
                "$here/$ref" > "$work/ref.pages"
            [ -s "$work/ref.pages" ] || die "$ref has no page of chunk $chunk"
            judge webgl "$work/ref.pages" "$pages" || status=1
        fi
        ;;
    gate)
        what=$1 which=$2
        session_start
        case $what in
            glmark2)
                run user performance glmark2.sh -a "$which" -m benchmark -o "$work/out" || status=$?
                sed -n "s/^score \\([0-9][0-9]*\\)\$/glmark2-$which \\1/p" "$out/scores" > "$out/measures" ||
                    : > "$out/measures"
                ;;
            probe)
                mixer_low
                set -- -b "$which" -o "$work/out"
                if [ -n "${LENOVO_ROUNDS:-}" ]; then
                    set -- "$@" -r "$LENOVO_ROUNDS"
                elif [ -n "${LENOVO_THREADS:-}" ]; then
                    set -- "$@" -t
                fi
                run user performance probe.sh "$@" || status=$?
                mixer_low
                ;;
            *) usage ;;
        esac
        [ "$ref" = - ] || judge gate "$here/$ref" "$out/measures" || status=1
        ;;
esac
exit "$status"
