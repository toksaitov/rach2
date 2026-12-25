#!/bin/sh
#
# cases.sh: the RDP server's cases over TCP and UDP on Linux. Each case starts
# rdpd from build/rdp/ on the loopback, with a certificate and a credentials
# file of the run's own, drives it with rdp-probe, a FreeRDP client, and judges
# what the client saw and what rdpd logged.
#
# Usage: tests/system/rdp/tcp/cases.sh [CASE...]
#
# With no CASE it runs every case. Unprivileged, the cases log in as the
# account that runs them, with a password made for the run, since such an
# rdpd serves only its own user; as root they make two accounts named for the
# run, rdptPIDa and rdptPIDb, refuse to run when either exists, and change no
# other; they add the cases of a locked, an expired and a nologin account and
# of a link whose MTU is 1280 bytes, which takes two network namespaces.
# A case prints `rdp-tcp: pass: CASE` or `rdp-tcp: fail: CASE: DETAIL`, and a
# failed case keeps its directory, which the last line names. The exit
# status is 0 when every case passed, 1 when one failed and 2 for a CASE
# not known. Scratch is under TMPDIR, or build/tmp, with a link to it in a
# directory under /tmp when its path is too long for rdpd's sockets. With
# RDP_PATIENT set, as `tests/run rdp` sets it, no wait has a time limit of its
# own: each ends with what it waits for or with the process it waits on.
#

set -u

ROOT=$(cd "$(dirname "$0")/../../../.." && pwd)
BIN=${RDP_BIN:-$ROOT/build/rdp}
SCRATCH=${TMPDIR:-$ROOT/build/tmp}

W=
LINKS=
RDPD=
RELAY=
MADE=
USER_B=
NETNS=
KEEP=
FAILS=0

# The texts the cases type, in UTF-8: "Privet, mir" in Russian, the Kyrgyz
# capitals En with descender, straight U and barred O, the Russian keys Q, W
# and E with Shift+Q after them, and the three Kyrgyz keys, minus, equals and
# backslash. GRIN, U+1F600, crosses RDP as two UTF-16 units.
HELLO=$(printf '\320\237\321\200\320\270\320\262\320\265\321\202, \320\274\320\270\321\200')
KG_CAPITALS=$(printf '\322\242\322\256\323\250')
GRIN=$(printf '\360\237\230\200')
RU_KEYS=$(printf '\320\271\321\206\321\203\320\231')
KG_KEYS=$(printf '\323\251\322\243\322\257')

# The probe's keys, as scan codes.
CTRL_C="chord 0x1d 0x2e"
CTRL_V="chord 0x1d 0x2f"
LOGOUT="chord 0x1d 0x2a 0x10"

# The client's option to take a UDP tunnel and move its channels there.
TAKE_UDP=/multitransport:udp

# sessions: the sessions rdpd started, by PID, from its log.
sessions() {
    [ -n "${C:-}" ] && [ -f "$C/rdpd.log" ] &&
        sed -n 's/^rdpd: session \([0-9]*\): started.*/\1/p' "$C/rdpd.log"
}

# stop_server: end rdpd and the sessions it started, which outlive it, and
# the relay of a slow link.
stop_server() {
    if [ -n "$RELAY" ]; then
        kill "$RELAY" 2>/dev/null
        wait "$RELAY" 2>/dev/null
        RELAY=
    fi
    if [ -n "$RDPD" ]; then
        kill "$RDPD" 2>/dev/null
        wait "$RDPD" 2>/dev/null
        RDPD=
    fi
    for pid in $(sessions); do
        kill "$pid" 2>/dev/null
    done
}

# cleanup: the exit trap; scratch stays only when a case failed.
cleanup() {
    stop_server
    for u in $MADE; do
        userdel -r "$u" 2>/dev/null
    done
    for ns in $NETNS; do
        ip netns del "$ns" 2>/dev/null
    done
    if [ -n "$LINKS" ]; then
        rm -f "$LINKS/w"
        rmdir "$LINKS"
    fi
    if [ -n "$W" ] && [ -z "$KEEP" ]; then
        rm -rf "$W"
    elif [ -n "$W" ]; then
        echo "rdp-tcp: kept $W" >&2
    fi
}

trap cleanup EXIT
trap 'exit 130' INT TERM

for prog in rdpd rdp-cred rdp-connection rdp-udp rdp-session rdp-probe rdp-relay ntlm-case gfx-case; do
    if [ ! -x "$BIN/$prog" ]; then
        echo "rdp-tcp: $BIN/$prog is missing; run make -C rdp" >&2
        exit 1
    fi
done
# Without the font the memory desktop draws a box for each character, in
# frames too small to fill the slow line of suspended_acks.
if [ ! -r "$(dirname "$(readlink -f "$BIN/rdp-session")")/../unifont/unifont.font" ] &&
    [ ! -r /usr/share/term/unifont.font ]; then
    echo "rdp-tcp: the desktop's font is missing; run make unifont" >&2
    exit 1
fi
mkdir -p "$SCRATCH" && W=$(mktemp -d "$SCRATCH/rdp-tcp.XXXXXX") || exit 1
mkdir -p "$W/home"
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=rach2-rdp-test -days 2 \
    -keyout "$W/key.pem" -out "$W/cert.pem" 2>/dev/null || {
    echo "rdp-tcp: openssl cannot make the test certificate" >&2
    exit 1
}
FINGERPRINT=$(openssl x509 -noout -fingerprint -sha256 -in "$W/cert.pem" | sed 's/.*=//')

# The accounts: a root run makes its own, an unprivileged one has only itself.
# useradd refuses a name that exists, so that no account of the host is used.
if [ "$(id -u)" -eq 0 ]; then
    USER_A=rdpt$$a
    USER_B=rdpt$$b
    for u in $USER_A $USER_B; do
        useradd -m -s /bin/sh "$u" || {
            echo "rdp-tcp: cannot make the account $u; the cases change no account of the host" >&2
            exit 1
        }
        MADE="$MADE $u"
    done
    CONN_USER="-u nobody"
else
    USER_A=$(id -un)
    CONN_USER=
fi
PASS_A=rdp-test-$$-$(od -An -N6 -tx1 /dev/urandom | tr -d ' \n')

# slow_link DELAY KBITS [HOLD]: put a relay with that delay each way and that
# rate between the clients and rdpd, until the case ends, holding no more
# than HOLD bytes of TCP when given; PORT is then its port. What is written
# to LINK changes the link, as rdp-relay.c lists.
slow_link() {
    LINK=$C/link
    : >"$C/relay.log"
    "$BIN/rdp-relay" "$PORT" "$1" "$2" "$LINK" ${3:+"$3"} 2>"$C/relay.log" &
    RELAY=$!
    i=0
    while ! grep -q '^rdp-relay: listening' "$C/relay.log"; do
        kill -0 "$RELAY" 2>/dev/null && tick 100 || why "the relay did not start" || return 1
    done
    PORT=$(sed -n 's/^rdp-relay: listening on port \([0-9]*\)$/\1/p' "$C/relay.log")
}

# connections: the connection processes rdpd started, by PID.
connections() {
    sed -n 's/^rdpd: connection \([0-9]*\): from.*/\1/p' "$C/rdpd.log"
}

# why: say why the case failed; the case then returns 1.
why() {
    REASON=$*
    return 1
}

# tick N: spend a tenth of a second of a wait, whose count `i` the caller
# set to 0; fail after N of them.
tick() {
    i=$((i + 1))
    [ -n "${RDP_PATIENT:-}" ] || [ "$i" -lt "$1" ] || return 1
    sleep 0.1
}

# await PATTERN: wait until rdpd's log has a line that matches.
await() {
    i=0
    while ! grep -q -- "$1" "$C/rdpd.log"; do
        kill -0 "$RDPD" 2>/dev/null && tick 300 || return 1
    done
}

# ready FILE PID: wait until the background client PID has made FILE, once it
# drew.
ready() {
    i=0
    while [ ! -e "$1" ]; do
        kill -0 "$2" 2>/dev/null && tick 300 || return 1
    done
}

# logged PATTERN: whether rdpd's log has a line that matches.
logged() {
    grep -q -- "$1" "$C/rdpd.log"
}

# enrol USER PASSWORD: give USER an RDP credential.
enrol() {
    printf '%s\n' "$2" | "$BIN/rdp-cred" -f "$C/creds" -p "$C/rdpd.pid" add -s "$1" >/dev/null
}

# cred ARGS...: run rdp-cred on the case's file, telling rdpd.
cred() {
    "$BIN/rdp-cred" -f "$C/creds" -p "$C/rdpd.pid" "$@" >/dev/null
}

# start_server: rdpd on the loopback, or at HOST in the network namespace
# SERVER_NS, at a port the kernel chooses, with the case's run directory RUN,
# and with UDP and the clipboard's ways as the case wants them. The log is
# emptied before the start, so that the port is never read from the lines of
# the case's server before.
start_server() {
    : >"$C/rdpd.log"
    # shellcheck disable=SC2086
    ${SERVER_NS:+ip netns exec $SERVER_NS} env -u HOME "$BIN/rdpd" -c "$W/cert.pem" \
        -k "$W/key.pem" -a "$HOST" -p 0 -f "$C/creds" -r "$RUN" -P "$C/rdpd.pid" -U "$UDP" \
        -C "$CLIPBOARD" \
        $CONN_USER 2>"$C/rdpd.log" &
    RDPD=$!
    i=0
    while ! grep -q '^rdpd: listening on' "$C/rdpd.log"; do
        kill -0 "$RDPD" 2>/dev/null || why "rdpd did not start" || return 1
        tick 100 || why "rdpd did not listen" || return 1
    done
    PORT=$(sed -n 's/^rdpd: listening on .* port \([0-9]*\)$/\1/p' "$C/rdpd.log")
}

# probe LOG OPTIONS [-e COMMAND]...: run the client with the case's user,
# password and certificate policy, and FreeRDP's OPTIONS besides.
probe() {
    log=$1
    extra=$2
    case $HOST in
    *:*) server="[$HOST]" ;;
    *) server=$HOST ;;
    esac
    shift 2
    # shellcheck disable=SC2086
    HOME=$W/home ${CLIENT_NS:+ip netns exec $CLIENT_NS} "$BIN/rdp-probe" ${RDP_PATIENT:+-p} "$@" \
        -- /v:"$server" /port:"$PORT" /u:"$PUSER" \
        /p:"$PPASS" $CERT /sec:nla $extra >"$C/$log" 2>&1
}

# refused LOG [OPTIONS]: whether the client was refused its connection,
# which rdp-probe says by its exit status 2.
refused() {
    probe "$1" "${2:-}"
    rc=$?
    [ "$rc" -eq 2 ]
}

# serve: enrol the case's user and start rdpd.
serve() {
    enrol "$PUSER" "$PPASS" || why "rdp-cred cannot enrol $PUSER" || return 1
    start_server
}

# desktop_state: the memory desktop's state file of the case's user, in the
# runtime directory that rdpd gives its session: /run/user/UID when rdpd runs
# as root and the user owns that, and otherwise runtime-UID in its own.
desktop_state() {
    uid=$(id -u "$PUSER") || return 1
    dir=$C/run/runtime-$uid
    if [ "$(id -u)" = 0 ] && [ -d "/run/user/$uid" ] &&
        [ "$(stat -c %u "/run/user/$uid")" = "$uid" ]; then
        dir=/run/user/$uid
    fi
    printf '%s/rdp-memory.state\n' "$dir"
}

# fresh_state MARK: set state to the desktop's state file, which must have
# been written after the file MARK was made, or say why not and fail.
fresh_state() {
    state=$(desktop_state) || why "the case's user has no number" || return 1
    [ "$state" -nt "$1" ] || why "the desktop wrote no state during the connection: $state"
}

# no_desktop: rdpd started no session and attached no connection.
no_desktop() {
    ! logged ': started for ' && ! logged 'attached to'
}

case_login() {
    serve || return 1
    probe login.log "" -e "frame" -e "pixel 900 10 2f4f6f" -e "pixel 500 400 1d2b3a" ||
        why "the client did not reach the desktop; see login.log" || return 1
    logged "$PUSER proved their password" || why "rdpd logged no proof"
}

case_keyboard_pointer() {
    serve || return 1
    probe input.log "" -e "frame" -e "key 0x23 0x17" -e "chord 0x2a 0x23" -e "key 0x0e" \
        -e "click 300 300" -e "pixel 300 300 e03030" -e "click 400 300 right" \
        -e "pixel 400 300 30c030" -e "click 500 300 middle" -e "pixel 500 300 3060e0" \
        -e "wheel 3" -e "wheel -3" -e "$CTRL_C" -e "expect-clip hi" ||
        why "keys or buttons went wrong; see input.log"
}

case_unicode() {
    serve || return 1
    probe unicode.log /kbd:unicode -e "frame" -e "unicode $HELLO" -e "key 0x1c" \
        -e "unicode $KG_CAPITALS$GRIN$GRIN" -e "key 0x0e" -e "$CTRL_C" -e "expect-clip $HELLO
$KG_CAPITALS$GRIN" ||
        why "typed characters went wrong; see unicode.log"
}

case_layouts() {
    serve || return 1
    probe ru.log /kbd:layout:0x419 -e "frame" -e "key 0x10 0x11 0x12" -e "chord 0x2a 0x10" \
        -e "$CTRL_C" -e "expect-clip $RU_KEYS" || why "the Russian layout went wrong; see ru.log" ||
        return 1
    probe kg.log /kbd:layout:0x440 -e "frame" -e "key 0x0c 0x0d 0x2b" -e "$CTRL_C" \
        -e "expect-clip $RU_KEYS$KG_KEYS" || why "the Kyrgyz layout went wrong; see kg.log"
}

# The long text takes several chunks of the channel, the last one shorter.
case_clipboard() {
    serve || return 1
    long="$(seq -s ' ' 1000 1400) end"
    probe clip.log "" -e "frame" -e "key 0x23 0x17" -e "$CTRL_C" -e "expect-clip hi" \
        -e "clip from the client" -e "wait 300" -e "$CTRL_V" -e "$CTRL_C" \
        -e "expect-clip hifrom the client" -e "clip $long" -e "wait 300" -e "$CTRL_V" \
        -e "$CTRL_C" -e "expect-clip hifrom the client$long" || why "the clipboard went wrong; see clip.log"
}

# case_clipboard_ways: a clipboard that goes one way only, or neither. What
# the desktop types after its own copy shows whose text it then pastes.
case_clipboard_ways() {
    enrol "$PUSER" "$PPASS" || why "rdp-cred cannot enrol $PUSER" || return 1
    for CLIPBOARD in in out off; do
        start_server || return 1
        set -- -e "frame" -e "key 0x23 0x17" -e "$CTRL_C"
        case $CLIPBOARD in
        in) set -- "$@" -e "wait 1000" -e "expect-offer none" -e "clip from the client" -e "clip-read" ;;
        out)
            set -- "$@" -e "expect-clip hi" -e "clip from the client" -e "wait 1000" \
                -e "$CTRL_V" -e "$CTRL_C" -e "expect-clip hihi"
            ;;
        off) set -- "$@" -e "wait 1000" -e "expect-offer none" ;;
        esac
        probe "$CLIPBOARD.log" "" "$@" || why "the way $CLIPBOARD went wrong; see $CLIPBOARD.log" || return 1
        stop_server
    done
}

case_sound() {
    serve || return 1
    probe sound.log /sound:sys:probe -e "frame" -e "key 0x3f" -e "sound" ||
        why "the client heard nothing; see sound.log"
}

case_microphone() {
    serve || return 1
    probe denied.log "/sound:sys:probe /microphone:sys:probe" -e "frame" -e "nomic 3000" ||
        why "the server opened the microphone without the permission; see denied.log" ||
        return 1
    cred allow "$PUSER" microphone || why "rdp-cred cannot allow the microphone" || return 1
    touch "$C/mic.mark"
    probe allowed.log "/sound:sys:probe /microphone:sys:probe" -e "frame" -e "mic" ||
        why "the server did not take the microphone; see allowed.log" || return 1
    fresh_state "$C/mic.mark" || return 1
    grep -q '^microphone [1-9]' "$state" || why "the desktop got no sound from the microphone"
}

case_resize() {
    serve || return 1
    touch "$C/resize.mark"
    probe resize.log "" -e "frame" -e "resize 800 601" -e "size 800 600" -e "wait 500" \
        -e "click 700 500" -e "pixel 700 500 e03030" -e "pixel 790 10 2f4f6f" \
        -e "resize 800 600 150" -e "wait 500" ||
        why "the resize went wrong; see resize.log" || return 1
    fresh_state "$C/resize.mark" || return 1
    grep -q '^scale 150$' "$state" || why "a change of the scale alone did not reach the desktop"
}

case_codecs() {
    serve || return 1
    n=0
    # FreeRDP's client offers no AVC when /gfx names options but no codec,
    # from version 10 on it says AVC420 alone only as a thin client, and a
    # /bpp of its own leaves the graphics pipeline off.
    for spec in "AVC420|" "AVC420|/gfx:AVC444,AVC420,mask:0x7fb" \
        "AVC420|/gfx:AVC420,thin-client" "AVC420|/gfx:AVC420,mask:0x7fd" \
        "progressive|/gfx:progressive" "planar|/gfx:mask:0x7fe" "bitmaps|/bpp:32"; do
        codec=${spec%%|*}
        n=$((n + 1))
        probe "$n-$codec.log" "${spec#*|}" -e "frame" -e "click $((100 * n)) 300" \
            -e "pixel $((100 * n)) 300 e03030" -e "pixel 900 10 2f4f6f" ||
            why "$codec went wrong; see $n-$codec.log" || return 1
        if [ "$codec" = bitmaps ]; then
            logged "the client has no graphics pipeline; bitmaps" ||
                why "rdpd did not choose bitmaps" || return 1
        else
            [ "$(grep -c 'graphics pipeline' "$C/rdpd.log")" -eq "$n" ] &&
                grep 'graphics pipeline' "$C/rdpd.log" | tail -1 | grep -q ", $codec\$" ||
                why "the server did not choose $codec for ${spec#*|}" || return 1
        fi
    done
}

# AVC420 crops the coded padding to the desktop. Check the colour at the
# visible right edge and an odd requested height rounded down at logon.
case_widths() {
    serve || return 1
    n=0
    for size in 1366x768 1360x768 1496x827; do
        width=${size%x*}
        height=${size#*x}
        height=$((height & ~1))
        n=$((n + 1))
        set -- -e "frame" -e "size $width $height"
        for x in 20 12 6 1; do
            set -- "$@" -e "pixel $((width - x)) 400 1d2b3a"
        done
        set -- "$@" -e "click $((200 * n)) 300" -e "pixel $((200 * n)) 300 e03030" \
            -e "pixel $((200 * n + 1)) 301 e03030" -e "click $((width - 4)) $((400 + 100 * n))" \
            -e "pixel $((width - 1)) $((401 + 100 * n)) e03030" -e "pixel $((width - 1)) 400 1d2b3a"
        probe "$size.log" "/size:$size" "$@" ||
            why "the visible desktop at $size went wrong; see $size.log" || return 1
        [ "$(grep -c 'graphics pipeline.*, AVC420$' "$C/rdpd.log")" -eq "$n" ] ||
            why "the server did not choose AVC420 at $size" || return 1
    done
}

case_backlog() {
    serve || return 1
    probe backlog.log "" -e "frame" -e "clicks 200 20 200 4" -e "pixel 816 200 e03030 30000" \
        -e "click 600 600" -e "pixel 600 600 e03030" ||
        why "the picture did not catch up with the input; see backlog.log" || return 1
    ! logged "took no output" || why "the connection gave up on its client"
}

# A link of 60 ms each way and 200 kbit/s, which each frame fills for a
# few hundred milliseconds: the picture still follows the input, and the
# server measures the link's delay.
case_slow_link() {
    serve || return 1
    server_port=$PORT
    slow_link 60 200 || return 1
    probe slow.log "" -e "frame 60000" -e "key 0x1e" -e "wait 1500" -e "key 0x30" -e "wait 1500" \
        -e "clicks 60 20 200 13" -e "pixel 787 200 e03030 60000" \
        -e "resize 1280 800" -e "size 1280 800 60000" -e "clicks 60 20 260 13" \
        -e "pixel 787 260 e03030 60000" -e "resize 1024 768" -e "size 1024 768 60000" \
        -e "clicks 60 20 320 13" -e "pixel 787 320 e03030 60000"
    rc=$?
    PORT=$server_port
    [ "$rc" -eq 0 ] || why "the picture did not follow over the slow link; see slow.log" ||
        return 1
    await ": the connection ends" || why "the connection did not end" || return 1
    rtt=$(sed -n 's/.*: frames: .* rtt \([0-9]*\) ms,.*/\1/p' "$C/rdpd.log")
    [ -n "$rtt" ] || why "the connection logged no figures" || return 1
    [ "$rtt" -ge 120 ] || why "the server measured $rtt ms over a link of 120"
}

# On a link whose delay grows the server lowers its rate as far as it goes,
# and OpenH264 then skips pictures after a pasted block of text. What a
# skipped one changed must still reach the client. Each
# mark is clicked far from the others, so that no later picture draws it again
# in passing, and the client's screen is then what a new connection shows.
case_skipped_frames() {
    serve || return 1
    server_port=$PORT
    slow_link 60 4000 || return 1
    link_port=$PORT
    block=$(seq -s ' ' 1000 1400)
    top=100
    for spec in "default|" "legacy|/gfx:AVC420,mask:0x7fd"; do
        codec=${spec%%|*}
        PORT=$link_port
        set -- -e "frame 60000" -e "run kill -USR1 $RELAY"
        for x in 20 40 60 80 100 120 140 160; do
            set -- "$@" -e "click $x $((top - 50))" -e "wait 650"
        done
        set -- "$@" -e "run kill -USR2 $RELAY" -e "wait 700"
        for y in 0 100 200; do
            set -- "$@" -e "clip $block" -e "wait 400" -e "$CTRL_V" -e "wait 400"
            for x in 40 130 220 310 400 490 580 670 760 850 940; do
                set -- "$@" -e "click $x $((top + y))" -e "wait 160"
            done
        done
        probe "marks-$codec.log" "${spec#*|}" "$@" -e "pixel 940 $((top + y)) e03030 60000" \
            -e "save $C/$codec.ppm" ||
            why "the marks with $codec went wrong; see marks-$codec.log" || return 1
        PORT=$server_port
        probe "new-$codec.log" "${spec#*|}" -e "frame" -e "like $C/$codec.ppm" ||
            why "$codec left the client another picture than the desktop's; see new-$codec.log" ||
            return 1
        top=$((top + 320))
    done
}

# rate N suspended|end: the Nth connection's H.264 rate, in kbit/s, when its
# client suspended its acknowledgements, or at its end; empty when it did
# not log one.
rate() {
    pid=$(connections | sed -n "$1p")
    case $2 in
    suspended) what='the client suspends its frame acknowledgements, at \([0-9]*\) kbit\/s' ;;
    *) what='frames: .* in flight at most, \([0-9]*\) kbit\/s.*' ;;
    esac
    [ -n "$pid" ] && sed -n "s/^rdp-connection: $pid [^:]*: $what\$/\1/p" "$C/rdpd.log"
}

# ended N: wait until N connections have ended.
ended() {
    i=0
    while [ "$(grep -c ': the connection ends$' "$C/rdpd.log")" -lt "$1" ]; do
        kill -0 "$RDPD" 2>/dev/null && tick 300 || return 1
    done
}

# Over a link of 30 ms each way, a round trip that jumps for a moment, as
# over Wi-Fi or a tunnel, leaves the rate no lower than where it starts,
# 2275 kbit/s for the client's 1024x768: four times, while two marks go out,
# the link holds what enters it for 800 ms during a tenth of a second, and the
# line then looks congested for less than half a second. A delay of 200 ms
# each way that lasts three seconds lowers the rate.
case_round_trip_spikes() {
    serve || return 1
    slow_link 30 20000 || return 1
    set -- -e "frame 60000"
    for y in 200 260 320 380; do
        set -- "$@" -e "click 20 $y" -e "wait 20" -e "click 40 $y" -e "run echo delay 800 >$LINK" \
            -e "wait 100" -e "run echo delay 30 >$LINK" -e "wait 750"
        for x in $(seq 60 40 620); do
            set -- "$@" -e "click $x $y" -e "wait 40"
        done
        set -- "$@" -e "wait 600"
    done
    probe spikes.log "" "$@" -e "click 660 380" -e "pixel 660 380 e03030 60000" ||
        why "the picture did not follow through the spikes; see spikes.log" || return 1
    ended 1 || why "the connection did not end" || return 1
    end=$(rate 1 end)
    [ -n "$end" ] && [ "$end" -ge 2275 ] ||
        why "spikes of the round trip took the rate from 2275 to ${end:-none} kbit/s" || return 1
    set -- -e "frame 60000"
    for x in $(seq 40 40 400); do
        set -- "$@" -e "click $x 440" -e "wait 100"
    done
    set -- "$@" -e "run echo delay 200 >$LINK"
    for x in $(seq 40 40 800); do
        set -- "$@" -e "click $x 500" -e "wait 150"
    done
    set -- "$@" -e "run echo delay 30 >$LINK" -e "click 840 500"
    probe lasting.log "" "$@" -e "pixel 840 500 e03030 60000" ||
        why "the picture did not follow through the delay; see lasting.log" || return 1
    ended 2 || why "the connection did not end" || return 1
    end=$(rate 2 end)
    [ -n "$end" ] && [ "$end" -lt 2275 ] ||
        why "a delay that lasted left the rate at ${end:-none} kbit/s" || return 1
}

# A client that suspends its frame acknowledgements, as Windows App does a
# few seconds into a connection, still has the rate follow the link, from
# what TCP says of it: the rate rises over the loopback while frames go, as
# it does for a client that acknowledges them, and falls over a line of
# 100 kbit/s whose small buffer leaves what it cannot carry unsent in the
# server's socket, where the picture still follows the input. The server
# logs each suspension once.
case_suspended_acks() {
    serve || return 1
    server_port=$PORT
    set -- -e "frame 60000"
    for x in $(seq 40 20 800); do
        set -- "$@" -e "click $x 300" -e "wait 200"
    done
    probe suspended.log /gfx:AVC444,frame-ack:off "$@" -e "pixel 800 300 e03030 60000" ||
        why "the picture did not follow over the loopback; see suspended.log" || return 1
    ended 1 || why "the connection did not end" || return 1
    start=$(rate 1 suspended)
    end=$(rate 1 end)
    [ -n "$start" ] && [ -n "$end" ] ||
        why "the server logged no suspension or no figures" || return 1
    [ "$end" -gt "$start" ] ||
        why "over the loopback the rate went from $start to $end kbit/s" || return 1
    set -- -e "frame 60000"
    for x in $(seq 40 20 800); do
        set -- "$@" -e "click $x 340" -e "wait 200"
    done
    probe acked.log /gfx:AVC444 "$@" -e "pixel 800 340 e03030 60000" ||
        why "the picture did not follow an acknowledging client; see acked.log" || return 1
    ended 2 || why "the connection did not end" || return 1
    end=$(rate 2 end)
    [ -z "$(rate 2 suspended)" ] && [ -n "$end" ] && [ "$end" -gt "$start" ] ||
        why "an acknowledging client's rate went from $start to ${end:-none} kbit/s" || return 1
    slow_link 20 100 8192 || return 1
    block=$(seq -s ' ' 1000 1199)
    set -- -e "frame 60000"
    for y in 420 460 500 540 580; do
        set -- "$@" -e "clip $block" -e "wait 200" -e "$CTRL_V"
        for x in 100 300 500 700 900; do
            set -- "$@" -e "wait 200" -e "click $x $y"
        done
    done
    probe slow.log /gfx:AVC444,frame-ack:off "$@" -e "pixel 900 580 e03030 120000"
    rc=$?
    PORT=$server_port
    [ "$rc" -eq 0 ] || why "the picture did not follow over the slow line; see slow.log" ||
        return 1
    ended 3 || why "the connection did not end" || return 1
    start=$(rate 3 suspended)
    end=$(rate 3 end)
    [ -n "$start" ] && [ -n "$end" ] && [ "$end" -lt "$start" ] ||
        why "over the slow line the rate went from ${start:-none} to ${end:-none} kbit/s" ||
        return 1
    if [ "$(grep -c 'suspends its frame acknowledgements' "$C/rdpd.log")" -ne 2 ] ||
        logged "acknowledges its frames again"; then
        why "the server did not log each suspension once"
    fi
}

# The click after the keys shows that the desktop has them: a connection's
# process killed before it read them all would take the rest with it.
case_reconnect_automatic() {
    serve || return 1
    probe auto.log /auto-reconnect -e "frame" -e "key 0x25 0x12 0x12 0x19" \
        -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "run kill -9 \$(sed -n 's/^rdpd: connection \([0-9]*\): from.*/\1/p' $C/rdpd.log | tail -1)" \
        -e "reconnected 30000" -e "frame" -e "$CTRL_C" -e "expect-clip keep" ||
        why "the client did not come back to its work; see auto.log" || return 1
    [ "$(sessions | wc -l)" -eq 1 ] || why "a second session was started"
}

case_reconnect_ordinary() {
    serve || return 1
    # The first client leaves with Ctrl held, which the second does not find.
    probe first.log "" -e "frame" -e "key 0x18 0x13" -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "press 0x1d" || why "the first connection failed; see first.log" || return 1
    probe second.log "" -e "frame" -e "pixel 300 300 e03030" -e "key 0x1f" -e "$CTRL_C" \
        -e "expect-clip ors" ||
        why "the second connection did not find the work as it was; see second.log" || return 1
    [ "$(sessions | wc -l)" -eq 1 ] || why "a second session was started"
}

case_replaced() {
    serve || return 1
    probe first.log "" -e "frame" -e "run touch $C/first.ready" \
        -e "end ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION 60000" &
    first=$!
    ready "$C/first.ready" "$first" || why "the first client did not draw; see first.log" || return 1
    probe second.log "" -e "frame" -e "key 0x30" -e "$CTRL_C" -e "expect-clip b" ||
        why "the second client failed; see second.log" || return 1
    wait "$first" || why "the first client was not told it was replaced; see first.log"
}

case_logout() {
    serve || return 1
    probe out.log "" -e "frame" -e "key 0x2d" -e "$LOGOUT" -e "end ERRINFO_LOGOFF_BY_USER" ||
        why "the logout went wrong; see out.log" || return 1
    old=$(sessions)
    i=0
    while kill -0 "$old" 2>/dev/null; do
        tick 100 || why "the session outlived its logout" || return 1
    done
    probe again.log "" -e "frame" -e "key 0x15" -e "$CTRL_C" -e "expect-clip y" ||
        why "the next logon did not get a fresh desktop; see again.log" || return 1
    [ "$(sessions | wc -l)" -eq 2 ] || why "no second session was started"
}

# The key has reached the desktop before the kill, as in
# case_reconnect_automatic.
case_connection_killed() {
    serve || return 1
    probe killed.log "" -e "frame" -e "key 0x1e" \
        -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "run kill -9 \$(sed -n 's/^rdpd: connection \([0-9]*\): from.*/\1/p' $C/rdpd.log | tail -1)" \
        -e "end" || why "the client did not see its connection end; see killed.log" || return 1
    kill -0 "$RDPD" 2>/dev/null || why "rdpd died with the connection" || return 1
    kill -0 "$(sessions)" 2>/dev/null || why "the session died with the connection" || return 1
    probe back.log "" -e "frame" -e "$CTRL_C" -e "expect-clip a" ||
        why "the work was lost; see back.log"
}

case_wrong_password() {
    serve || return 1
    PPASS=not-$PPASS
    refused wrong.log || why "the client was not refused; see wrong.log" || return 1
    logged "denied $PUSER from .*: a wrong password" || why "rdpd logged no denial" || return 1
    no_desktop || why "a refused client got a desktop"
}

case_unknown_user() {
    serve || return 1
    PUSER=rdp-no-such-user
    refused unknown.log || why "the client was not refused; see unknown.log" || return 1
    logged "denied $PUSER from .*: no credential" || why "rdpd logged no denial" || return 1
    no_desktop || why "a refused client got a desktop"
}

case_revoked() {
    serve || return 1
    probe live.log "" -e "frame" -e "run touch $C/live.ready" -e "end 60000" &
    live=$!
    ready "$C/live.ready" "$live" || why "the client did not draw; see live.log" || return 1
    cred revoke "$PUSER" || why "rdp-cred cannot revoke" || return 1
    wait "$live" || why "the revoked client's connection did not end; see live.log" || return 1
    logged "rdpd: revoke: ending $PUSER's connection" || why "rdpd logged no revocation" ||
        return 1
    refused after.log || why "a revoked user logged in; see after.log" || return 1
    [ "$(grep -c '^rdpd: connection .*: attached to' "$C/rdpd.log")" -eq 1 ] ||
        why "a revoked user got a desktop"
}

case_account_made_again() {
    serve || return 1
    (umask 077 && sed "s/^\($PUSER\):\([0-9]*\):/\1:9\2:/" "$C/creds" >"$C/creds.new") &&
        mv "$C/creds.new" "$C/creds"
    refused remade.log || why "the client was not refused; see remade.log" || return 1
    logged "denied $PUSER from .*: the account was made again" || why "rdpd logged no denial" ||
        return 1
    no_desktop || why "a refused client got a desktop"
}

case_credentials_open() {
    enrol "$PUSER" "$PPASS" || why "rdp-cred cannot enrol $PUSER" || return 1
    chmod 644 "$C/creds"
    start_server || return 1
    refused open.log || why "rdpd took a credentials file others can read; see open.log" || return 1
    logged "open to other users" || why "rdpd did not say why" || return 1
    no_desktop || why "a refused client got a desktop"
}

case_certificate_refused() {
    serve || return 1
    CERT=
    refused refused.log || why "the client took an unknown certificate; see refused.log" || return 1
    ! logged "proved their password" && ! logged "denied" ||
        why "the client sent its credentials to an untrusted server" || return 1
    CERT=/cert:fingerprint:sha256:0000000000000000000000000000000000000000000000000000000000000000
    refused wrongprint.log || why "the client took a certificate of another fingerprint" || return 1
    no_desktop || why "a refused client got a desktop"
}

case_certificate_trusted() {
    serve || return 1
    CERT=/cert:fingerprint:sha256:$FINGERPRINT
    probe trusted.log "" -e "frame" -e "pixel 900 10 2f4f6f" ||
        why "the client did not trust the pinned certificate; see trusted.log"
}

# ntlm_clients: FreeRDP's NTLM server, as rdp-connection sets it up, signs in
# Jump Desktop, which asks for no target name, a client that asks for one and
# FreeRDP's own, each sealing with it under the same keys, and refuses a wrong
# password and a client without NTLM or Unicode. It needs no rdpd.
case_ntlm_clients() {
    "$BIN/ntlm-case" >"$C/ntlm.log" 2>&1 ||
        why "$(sed -n 's/^ntlm-case: fail: //p' "$C/ntlm.log" | head -n 1); see ntlm.log"
}

# encoder_return: the frames of a connection whose encoder fails, once and for
# good, by the server's own gfx.c with encoders that fail as they are told. It
# needs no rdpd.
case_encoder_return() {
    "$BIN/gfx-case" >"$C/gfx.log" 2>"$C/gfx.err" ||
        why "$(sed -n 's/^gfx-case: fail: //p' "$C/gfx.log" | head -n 1); see gfx.log"
}

case_screen_permission() {
    serve || return 1
    ! probe denied.log /shell:screen -e "frame" || why "the client got the machine's screen without the permission" || return 1
    logged "no permission for the machine's screen" || why "rdpd logged no refusal" || return 1
    cred allow "$PUSER" screen || why "rdp-cred cannot allow the screen" || return 1
    ! probe allowed.log /shell:screen -e "frame" || why "this rdpd has no screen to give, yet the client got one" || return 1
    logged "serves no screen of the machine" || why "rdpd logged no refusal"
}

# udp_serve MODE [DELAY KBITS]: serve with rdpd's UDP in that mode, behind a
# relay with that delay and rate.
udp_serve() {
    UDP=$1
    serve || return 1
    slow_link "${2:-5}" "${3:-20000}"
}

# count NAME FIELD: what the relay counted under NAME: the bytes of 1 TCP up,
# 2 TCP down, 3 UDP up and 4 UDP down, the largest datagram 5 up and 6 down.
count() {
    sed -n "s/^rdp-relay: $1: tcp \([0-9 ]*\) udp \([0-9 ]*\) largest \([0-9 ]*\)\$/\1 \2 \3/p" \
        "$C/relay.log" | cut -d ' ' -f "$2"
}

# The pictures, their answers, the keyboard and the pointer each go through
# the tunnel, by the server's account of each channel and by the relay's count
# of the bytes; a client without Core Input keeps its input on TCP.
case_udp_transports() {
    udp_serve on || return 1
    probe udp.log "$TAKE_UDP" -c -e "frame" -e "core-input" \
        -e "until $C/rdpd.log the pictures go by UDP" -e "key 0x23 0x17" -e "wait 500" \
        -e "until $C/rdpd.log the keyboard comes by Core Input over UDP" \
        -e "run echo count before >$LINK" -e "clicks 60 20 200 13" -e "pixel 787 200 e03030" \
        -e "wait 300" -e "run echo count marks >$LINK" -e "wait 100" -e "$CTRL_C" \
        -e "expect-clip hi" || why "the client with a tunnel went wrong; see udp.log" || return 1
    for line in "the pictures' answers come by UDP" "the pointer comes by Core Input over UDP" \
        "protocol version 0x0101"; do
        logged "$line" || why "rdpd did not log: $line" || return 1
    done
    [ "$(count marks 3)" -gt "$(count marks 1)" ] && [ "$(count marks 4)" -gt "$(count marks 2)" ] ||
        why "TCP carried more than the tunnel; see relay.log" || return 1
    probe plain.log "$TAKE_UDP" -e "frame" -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "key 0x1e" -e "wait 300" || why "the client without Core Input failed; see plain.log" || return 1
    logged "the keyboard comes by the main connection" ||
        why "rdpd did not see the main connection's keyboard"
}

# With UDP off no client is offered it, one that cannot move its channels is
# not asked, and one that declines it stays on TCP.
case_udp_declined() {
    udp_serve off || return 1
    probe off.log "$TAKE_UDP" -c -e "frame" -e "run echo count off >$LINK" -e "wait 100" ||
        why "the client failed with UDP off; see off.log" || return 1
    [ "$(count off 3)" -eq 0 ] && ! logged "UDP offered" || why "UDP was offered though it is off" ||
        return 1
    stop_server
    rm -f "$LINK"
    udp_serve on || return 1
    probe unable.log "" -e "frame" || why "the client without Soft-Sync failed; see unable.log" ||
        return 1
    ! logged "UDP offered" || why "a client that cannot move was asked to" || return 1
    probe tcp.log /multitransport:tcp-only -e "frame" -e "click 300 300" -e "pixel 300 300 e03030" ||
        why "the client that declined UDP failed; see tcp.log" || return 1
    ! logged "go by UDP" || why "the pictures went by UDP"
}

# A network that drops every datagram: the client works over TCP, and its
# next connection is not kept waiting for UDP.
case_udp_refused() {
    udp_serve auto || return 1
    echo "udp off" >"$LINK"
    probe refused.log "$TAKE_UDP" -e "frame" -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "until $C/rdpd.log the UDP tunnel failed" ||
        why "the client did not go on over TCP; see refused.log" || return 1
    probe next.log "$TAKE_UDP" -e "frame" || why "the next connection failed; see next.log" ||
        return 1
    logged "TCP alone: a tunnel failed on this path" || why "UDP was offered again at once"
}

# The network starts to drop datagrams while the tunnel is being made: the
# connection goes on over TCP as it was.
case_udp_lost_before() {
    udp_serve on 150 || return 1
    (
        await "the client's first datagram came" && echo "udp off" >"$LINK"
    ) &
    cutter=$!
    probe before.log "$TAKE_UDP" -c -e "frame" -e "click 300 300" -e "pixel 300 300 e03030" \
        -e "until $C/rdpd.log UDP: lost" -e "click 400 300" -e "pixel 400 300 e03030" ||
        why "the client did not go on over TCP; see before.log" || return 1
    wait "$cutter"
    ! logged "the pictures go by UDP" || why "the pictures moved before the loss; nothing was shown" ||
        return 1
    [ "$(connections | wc -l)" -eq 1 ] || why "the client had to connect again"
}

# interrupted LINE: LINE, written to the relay once the pictures go by UDP,
# ends the tunnel; the client comes back by itself, over TCP, to its work.
interrupted() {
    udp_serve auto || return 1
    probe after.log "$TAKE_UDP /auto-reconnect" -c -e "frame" -e "core-input" \
        -e "until $C/rdpd.log the pictures go by UDP" -e "key 0x25 0x12 0x12 0x19" -e "wait 500" \
        -e "run echo $1 >$LINK" -e "reconnected 30000" -e "frame" -e "$CTRL_C" \
        -e "expect-clip keep" -e "click 300 300" -e "pixel 300 300 e03030" ||
        why "the client did not come back to its work; see after.log" || return 1
    logged "TCP alone: a tunnel failed on this path" || why "the client came back to UDP" ||
        return 1
    [ "$(sessions | wc -l)" -eq 1 ] || why "a second session was started"
}

case_udp_lost_after() {
    interrupted "udp off"
}

case_udp_path_change() {
    interrupted "port"
}

# One datagram in twenty is lost each way: what was sent still arrives whole.
case_udp_loss() {
    udp_serve on 20 || return 1
    echo "loss 50" >"$LINK"
    probe loss.log "$TAKE_UDP" -c -e "frame" -e "until $C/rdpd.log the pictures go by UDP" \
        -e "core-input" -e "clicks 60 20 200 13" -e "pixel 787 200 e03030" \
        -e "clicks 60 20 260 13" -e "pixel 787 260 e03030" -e "clicks 60 20 320 13" \
        -e "pixel 787 320 e03030" -e "wait 2000" -e "save $C/loss.ppm" ||
        why "the picture did not follow the input; see loss.log" || return 1
    ! logged "UDP: silent" || why "the tunnel was given up" || return 1
    echo "loss 0" >"$LINK"
    probe new.log "" -e "frame" -e "like $C/loss.ppm" ||
        why "the client had another picture than the desktop's; see new.log"
}

case_udp_avc_declined() {
    udp_serve on || return 1
    probe avc.log "$TAKE_UDP /gfx:progressive" -c -e "frame" \
        -e "until $C/rdpd.log the pictures go by UDP" -e "click 300 300" \
        -e "pixel 300 300 e03030" || why "the client without AVC went wrong; see avc.log" ||
        return 1
    logged "graphics pipeline .*, progressive" || why "the server did not choose progressive"
}

# A still desktop has nothing to send through the tunnel but the questions the
# server asks there. Their answers keep the connection, past the 6 seconds in
# which a silent tunnel ends it, and measure the path.
case_udp_idle() {
    udp_serve on || return 1
    probe idle.log "$TAKE_UDP" -e "frame" -e "until $C/rdpd.log the pictures go by UDP" \
        -e "wait 12000" -e "click 300 300" -e "pixel 300 300 e03030" ||
        why "the still desktop lost its connection; see idle.log" || return 1
    await "path: .* round trip [1-9][0-9]* ms by TCP, [1-9][0-9]* ms by UDP" ||
        why "rdpd measured no round trip through the tunnel"
}

# rdpd tries each transport on a path once, measures it, and then takes the
# better: here UDP, which loses a tenth of its datagrams, after which TCP is.
case_udp_choice() {
    udp_serve auto 10 || return 1
    n=0
    for want in "UDP offered: UDP is not measured" "TCP alone: TCP is not measured" \
        "TCP alone: TCP measured no worse"; do
        n=$((n + 1))
        [ "$n" -ne 1 ] || echo "loss 100" >"$LINK"
        [ "$n" -ne 2 ] || echo "loss 0" >"$LINK"
        set -- -e "frame" -e "wait 1000"
        for x in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 \
            32 33 34 35 36 37 38 39 40; do
            set -- "$@" -e "click $((x * 20)) $((n * 100))" -e "frame"
        done
        probe "$n.log" "$TAKE_UDP" "$@" || why "connection $n failed; see $n.log" || return 1
        i=0
        until [ "$(grep -c ': the connection ends' "$C/rdpd.log")" -eq "$n" ]; do
            tick 100 || why "connection $n did not end" || return 1
        done
        [ "$(grep -c "$want" "$C/rdpd.log")" -eq 1 ] || why "rdpd did not log: $want" || return 1
    done
}

# A link with an MTU of 1280 bytes, as a TUN device of Tailscale has: no
# datagram of either side is more than the 1252 bytes it leaves on IPv4 or the
# 1232 on IPv6, and none is sent in fragments.
case_udp_mtu() {
    [ "$(id -u)" -eq 0 ] || return 2
    SERVER_NS=rdps$$
    CLIENT_NS=rdpc$$
    NETNS="$SERVER_NS $CLIENT_NS"
    ip netns add $SERVER_NS && ip netns add $CLIENT_NS &&
        ip -n $SERVER_NS link add eth0 mtu 1280 type veth peer name eth0 netns $CLIENT_NS mtu 1280 &&
        ip -n $SERVER_NS addr add 192.0.2.1/24 dev eth0 &&
        ip -n $CLIENT_NS addr add 192.0.2.2/24 dev eth0 &&
        ip -n $SERVER_NS addr add 2001:db8::1/64 dev eth0 nodad &&
        ip -n $CLIENT_NS addr add 2001:db8::2/64 dev eth0 nodad &&
        ip -n $SERVER_NS link set eth0 up && ip -n $CLIENT_NS link set eth0 up ||
        why "the network namespaces cannot be made" || return 1
    UDP=on
    for spec in "192.0.2.1 1252" "2001:db8::1 1232"; do
        HOST=${spec% *}
        serve || return 1
        probe "mtu${spec#* }.log" "$TAKE_UDP" -c -e "frame" -e "core-input" \
            -e "until $C/rdpd.log the pictures go by UDP" -e "clicks 60 20 200 13" \
            -e "pixel 787 200 e03030" || why "the client at $HOST went wrong; see mtu${spec#* }.log" ||
            return 1
        await "^rdp-udp: connection .* datagrams in" || why "rdp-udp logged no figures" || return 1
        for way in in out; do
            size=$(sed -n "s/^rdp-udp: .* $way, the largest \([0-9]*\).*/\1/p" "$C/rdpd.log")
            [ "$size" -gt 1000 ] && [ "$size" -le "${spec#* }" ] ||
                why "the largest datagram $way is $size bytes at $HOST" || return 1
        done
        stop_server
    done
    for ns in $NETNS; do
        made=$(ip netns exec "$ns" cat /proc/net/snmp /proc/net/snmp6 | awk '
            $1 == "Ip:" && !n { n = split($0, h); next }
            $1 == "Ip:" { for (i = 1; i <= n; i++) if (h[i] == "FragCreates") s += $i }
            $1 == "Ip6FragCreates" { s += $2 }
            END { print s + 0 }')
        [ "$made" -eq 0 ] || why "$made fragments were sent" || return 1
    done
}

# kept_out REASON: rdpd refused the case's user for REASON with no desktop,
# and lets the same user in now that the account is as it was.
kept_out() {
    logged "denied $PUSER from .*: $1" || why "rdpd did not say: $1" || return 1
    no_desktop || why "a refused client got a desktop" || return 1
    probe restored.log "" -e "frame" || why "the restored account was refused; see restored.log"
}

# ours USER: whether the run made USER, so that a case may change it.
ours() {
    case " $MADE " in
    *" $1 "*) [ -n "$1" ] ;;
    *) return 1 ;;
    esac
}

# The cases that need accounts in a state only root can set, on the run's
# own second account.
case_account_locked() {
    ours "$USER_B" || return 2
    PUSER=$USER_B
    serve || return 1
    # shellcheck disable=SC2016
    usermod -p '$6$x$x' "$PUSER" && usermod -L "$PUSER" || why "usermod failed" || return 1
    refused locked.log
    rc=$?
    usermod -U "$PUSER"
    [ "$rc" -eq 0 ] || why "a locked account logged in" || return 1
    kept_out "the account is locked"
}

case_account_expired() {
    ours "$USER_B" || return 2
    PUSER=$USER_B
    serve || return 1
    chage -E 0 "$PUSER" || why "chage failed" || return 1
    refused expired.log
    rc=$?
    chage -E -1 "$PUSER"
    [ "$rc" -eq 0 ] || why "an expired account logged in" || return 1
    kept_out "the account has expired"
}

case_account_nologin() {
    ours "$USER_B" || return 2
    PUSER=$USER_B
    serve || return 1
    usermod -s /usr/sbin/nologin "$PUSER" || why "usermod failed" || return 1
    refused nologin.log
    rc=$?
    usermod -s /bin/sh "$PUSER"
    [ "$rc" -eq 0 ] || why "an account whose shell refuses logins logged in" || return 1
    kept_out "the account's shell refuses logins"
}

ALL="login keyboard_pointer unicode layouts clipboard clipboard_ways sound microphone resize codecs encoder_return widths backlog \
slow_link skipped_frames round_trip_spikes suspended_acks reconnect_automatic reconnect_ordinary replaced logout connection_killed wrong_password \
unknown_user revoked account_made_again credentials_open certificate_refused \
certificate_trusted ntlm_clients screen_permission udp_transports udp_declined udp_refused udp_lost_before \
udp_lost_after udp_path_change udp_loss udp_avc_declined udp_idle udp_choice udp_mtu account_locked account_expired account_nologin"

if [ $# -eq 0 ]; then
    # shellcheck disable=SC2086
    set -- $ALL
fi

# rdpd binds a session's socket at RUN/sessions/UID, which with its NUL must
# fit the 108 bytes of a socket's address. When the path in the scratch of a
# case, /NAME/run/sessions/ and a UID of up to ten digits, would not, as in a
# tree checked out deep, rdpd reaches the cases' directories by a link in a
# private directory under /tmp, as etude reaches QEMU's sockets.
CASES=$W
for name in "$@"; do
    if [ $((${#W} + 1 + ${#name} + 14 + 10)) -gt 107 ]; then
        LINKS=$(mktemp -d /tmp/rdp-tcp.XXXXXX) && ln -s "$W" "$LINKS/w" || exit 1
        CASES=$LINKS/w
        break
    fi
done

for name in "$@"; do
    case " $ALL " in
    *" $name "*) ;;
    *)
        echo "rdp-tcp: $name: no such case" >&2
        exit 2
        ;;
    esac
    C=$W/$name
    RUN=$CASES/$name/run
    mkdir -p "$C/run"
    PUSER=$USER_A
    PPASS=$PASS_A
    CERT=/cert:ignore
    HOST=127.0.0.1
    UDP=off
    CLIPBOARD=both
    SERVER_NS=
    CLIENT_NS=
    REASON=
    "case_$name"
    rc=$?
    stop_server
    if [ $rc -eq 0 ]; then
        echo "rdp-tcp: pass: $name"
        rm -rf "$C"
    elif [ $rc -eq 2 ] && [ -z "$REASON" ]; then
        echo "rdp-tcp: skip: $name: it needs root"
        rm -rf "$C"
    else
        echo "rdp-tcp: fail: $name: ${REASON:-exit $rc}"
        FAILS=$((FAILS + 1))
        KEEP=1
    fi
done
[ "$FAILS" -eq 0 ]
