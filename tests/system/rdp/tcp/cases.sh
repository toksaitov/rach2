#!/bin/sh
#
# cases.sh: the RDP server's cases over TCP on Linux. Each case starts rdpd
# from build/rdp/ on the loopback, with a certificate and a credentials file
# of the run's own, drives it with rdp-probe, a FreeRDP client, and judges
# what the client saw and what rdpd logged.
#
# Usage: tests/system/rdp/tcp/cases.sh [CASE...]
#
# With no CASE it runs every case. Unprivileged, the cases log in as the
# account that runs them, with a password made for the run, since such an
# rdpd serves only its own user; as root they make the accounts rdptest1 and
# rdptest2, and add the cases of a locked, an expired and a nologin account.
# A case prints `rdp-tcp: pass: CASE` or `rdp-tcp: fail: CASE: DETAIL`, and a
# failed case keeps its directory, which the last line names. The exit
# status is 0 when every case passed, 1 when one failed and 2 for a CASE
# not known. Scratch is under TMPDIR, or build/tmp. With RDP_PATIENT set, as
# `tests/run rdp` sets it, no wait has a time limit of its own: each ends with
# what it waits for or with the process it waits on.
#

set -u

ROOT=$(cd "$(dirname "$0")/../../../.." && pwd)
BIN=${RDP_BIN:-$ROOT/build/rdp}
SCRATCH=${TMPDIR:-$ROOT/build/tmp}

W=
RDPD=
RELAY=
MADE=
KEEP=
FAILS=0

# The texts the cases type, in UTF-8: "Privet, mir" in Russian, the Kyrgyz
# capitals En with descender, straight U and barred O, the Russian keys Q, W
# and E with Shift+Q after them, and the three Kyrgyz keys, minus, equals and
# backslash.
HELLO=$(printf '\320\237\321\200\320\270\320\262\320\265\321\202, \320\274\320\270\321\200')
KG_CAPITALS=$(printf '\322\242\322\256\323\250')
RU_KEYS=$(printf '\320\271\321\206\321\203\320\231')
KG_KEYS=$(printf '\323\251\322\243\322\257')

# The probe's keys, as scan codes.
CTRL_C="chord 0x1d 0x2e"
CTRL_V="chord 0x1d 0x2f"
LOGOUT="chord 0x1d 0x2a 0x10"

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
    if [ -n "$W" ] && [ -z "$KEEP" ]; then
        rm -rf "$W"
    elif [ -n "$W" ]; then
        echo "rdp-tcp: kept $W" >&2
    fi
}

trap cleanup EXIT
trap 'exit 130' INT TERM

for prog in rdpd rdp-cred rdp-connection rdp-session rdp-probe rdp-relay; do
    if [ ! -x "$BIN/$prog" ]; then
        echo "rdp-tcp: $BIN/$prog is missing; run make -C rdp" >&2
        exit 1
    fi
done
mkdir -p "$SCRATCH" && W=$(mktemp -d "$SCRATCH/rdp-tcp.XXXXXX") || exit 1
mkdir -p "$W/home"
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=rach2-rdp-test -days 2 \
    -keyout "$W/key.pem" -out "$W/cert.pem" 2>/dev/null || {
    echo "rdp-tcp: openssl cannot make the test certificate" >&2
    exit 1
}
FINGERPRINT=$(openssl x509 -noout -fingerprint -sha256 -in "$W/cert.pem" | sed 's/.*=//')

# The accounts: a root run makes its own, an unprivileged one has only itself.
if [ "$(id -u)" -eq 0 ]; then
    for u in rdptest1 rdptest2; do
        if ! id "$u" >/dev/null 2>&1; then
            useradd -m -s /bin/sh "$u" || exit 1
            MADE="$MADE $u"
        fi
    done
    USER_A=rdptest1
    CONN_USER="-u nobody"
else
    USER_A=$(id -un)
    CONN_USER=
fi
PASS_A=rdp-test-$$-$(od -An -N6 -tx1 /dev/urandom | tr -d ' \n')

# sessions: the sessions rdpd started, by PID, from its log.
sessions() {
    [ -n "${C:-}" ] && [ -f "$C/rdpd.log" ] &&
        sed -n 's/^rdpd: session \([0-9]*\): started.*/\1/p' "$C/rdpd.log"
}

# slow_link DELAY KBITS: put a relay with that delay each way and that rate
# between the clients and rdpd, until the case ends; PORT is then its port.
slow_link() {
    "$BIN/rdp-relay" "$PORT" "$1" "$2" 2>"$C/relay.log" &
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

# start_server: rdpd on the loopback at a port the kernel chooses.
start_server() {
    # shellcheck disable=SC2086
    env -u HOME "$BIN/rdpd" -c "$W/cert.pem" -k "$W/key.pem" -a 127.0.0.1 -p 0 -f "$C/creds" \
        -r "$C/run" -P "$C/rdpd.pid" $CONN_USER 2>"$C/rdpd.log" &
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
    shift 2
    # shellcheck disable=SC2086
    HOME=$W/home "$BIN/rdp-probe" ${RDP_PATIENT:+-p} "$@" -- /v:127.0.0.1 /port:"$PORT" /u:"$PUSER" \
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

# no_desktop: rdpd started no session and attached no connection.
no_desktop() {
    ! logged ': started for ' && ! logged 'attached to'
}

case_login() {
    serve || return 1
    probe login.log "" -e "frame" -e "pixel 900 10 2f4f6f" -e "pixel 500 400 1d2b3a" ||
        why "the client did not reach the desktop; see login.log"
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
        -e "unicode $KG_CAPITALS" -e "$CTRL_C" -e "expect-clip $HELLO
$KG_CAPITALS" ||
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
    probe allowed.log "/sound:sys:probe /microphone:sys:probe" -e "frame" -e "mic" ||
        why "the server did not take the microphone; see allowed.log" || return 1
    state=$(find "$C/run" -name rdp-memory.state 2>/dev/null | head -1)
    if [ -n "$state" ]; then
        grep -q '^microphone [1-9]' "$state" || why "the desktop got no sound from the microphone"
    fi
}

case_resize() {
    serve || return 1
    probe resize.log "" -e "frame" -e "resize 800 600" -e "size 800 600" -e "wait 500" \
        -e "click 700 500" -e "pixel 700 500 e03030" -e "pixel 790 10 2f4f6f" ||
        why "the resize went wrong; see resize.log"
}

case_codecs() {
    serve || return 1
    n=0
    # FreeRDP's client offers no AVC when /gfx names options but no codec,
    # from version 10 on it says AVC420 alone only as a thin client, and a
    # /bpp of its own leaves the graphics pipeline off.
    for spec in "AVC444v2|" "AVC444|/gfx:AVC444,AVC420,mask:0x7fb" \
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

# AVC444v2 lays its second picture out by the width rounded up to 32, which
# 1366 and 1360 are not a multiple of. A server that takes the width itself
# has the client read the red of a pixel some columns to its right: the page's
# last columns take a wrong colour, and so do the odd columns of a mark, which
# is 8 pixels wide, anywhere on the screen.
case_widths() {
    serve || return 1
    n=0
    for width in 1366 1360; do
        n=$((n + 1))
        set -- -e "frame" -e "size $width 768"
        for x in 20 12 6 1; do
            set -- "$@" -e "pixel $((width - x)) 400 1d2b3a"
        done
        set -- "$@" -e "click $((200 * n)) 300" -e "pixel $((200 * n)) 300 e03030" \
            -e "pixel $((200 * n + 1)) 301 e03030" -e "click $((width - 4)) $((400 + 100 * n))" \
            -e "pixel $((width - 1)) $((401 + 100 * n)) e03030" -e "pixel $((width - 1)) 400 1d2b3a"
        probe "$width.log" "/size:${width}x768" "$@" ||
            why "the colours at a width of $width went wrong; see $width.log" || return 1
        [ "$(grep -c 'graphics pipeline.*, AVC444v2$' "$C/rdpd.log")" -eq "$n" ] ||
            why "the server did not choose AVC444v2 at a width of $width" || return 1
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
# and OpenH264 then skips pictures: after a pasted block of text, and with
# AVC444v2 often. What a skipped one changed must still reach the client. Each
# mark is clicked far from the others, so that no later picture draws it again
# in passing, and the client's screen is then what a new connection shows.
case_skipped_frames() {
    serve || return 1
    server_port=$PORT
    slow_link 60 4000 || return 1
    link_port=$PORT
    block=$(seq -s ' ' 1000 1400)
    top=100
    for spec in "AVC444v2|" "AVC420|/gfx:AVC420,thin-client"; do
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

case_reconnect_automatic() {
    serve || return 1
    probe auto.log /auto-reconnect -e "frame" -e "key 0x25 0x12 0x12 0x19" \
        -e "run kill -9 \$(sed -n 's/^rdpd: connection \([0-9]*\): from.*/\1/p' $C/rdpd.log | tail -1)" \
        -e "reconnected 30000" -e "frame" -e "$CTRL_C" -e "expect-clip keep" ||
        why "the client did not come back to its work; see auto.log" || return 1
    [ "$(sessions | wc -l)" -eq 1 ] || why "a second session was started"
}

case_reconnect_ordinary() {
    serve || return 1
    probe first.log "" -e "frame" -e "key 0x18 0x13" -e "click 300 300" -e "pixel 300 300 e03030" ||
        why "the first connection failed; see first.log" || return 1
    probe second.log "" -e "frame" -e "pixel 300 300 e03030" -e "$CTRL_C" -e "expect-clip or" ||
        why "the second connection did not find the work; see second.log" || return 1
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

case_connection_killed() {
    serve || return 1
    probe killed.log "" -e "frame" -e "key 0x1e" \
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

case_screen_permission() {
    serve || return 1
    ! probe denied.log /shell:screen -e "frame" || why "the client got the machine's screen without the permission" || return 1
    logged "no permission for the machine's screen" || why "rdpd logged no refusal" || return 1
    cred allow "$PUSER" screen || why "rdp-cred cannot allow the screen" || return 1
    ! probe allowed.log /shell:screen -e "frame" || why "this rdpd has no screen to give, yet the client got one" || return 1
    logged "serves no screen of the machine" || why "rdpd logged no refusal"
}

# kept_out REASON: rdpd refused the case's user for REASON with no desktop,
# and lets the same user in now that the account is as it was.
kept_out() {
    logged "denied $PUSER from .*: $1" || why "rdpd did not say: $1" || return 1
    no_desktop || why "a refused client got a desktop" || return 1
    probe restored.log "" -e "frame" || why "the restored account was refused; see restored.log"
}

# The cases that need accounts in a state only root can set.
case_account_locked() {
    [ -n "$MADE" ] || return 2
    PUSER=rdptest2
    serve || return 1
    # shellcheck disable=SC2016
    usermod -p '$6$x$x' rdptest2 && usermod -L rdptest2 || why "usermod failed" || return 1
    refused locked.log
    rc=$?
    usermod -U rdptest2
    [ "$rc" -eq 0 ] || why "a locked account logged in" || return 1
    kept_out "the account is locked"
}

case_account_expired() {
    [ -n "$MADE" ] || return 2
    PUSER=rdptest2
    serve || return 1
    chage -E 0 rdptest2 || why "chage failed" || return 1
    refused expired.log
    rc=$?
    chage -E -1 rdptest2
    [ "$rc" -eq 0 ] || why "an expired account logged in" || return 1
    kept_out "the account has expired"
}

case_account_nologin() {
    [ -n "$MADE" ] || return 2
    PUSER=rdptest2
    serve || return 1
    usermod -s /usr/sbin/nologin rdptest2 || why "usermod failed" || return 1
    refused nologin.log
    rc=$?
    usermod -s /bin/sh rdptest2
    [ "$rc" -eq 0 ] || why "an account whose shell refuses logins logged in" || return 1
    kept_out "the account's shell refuses logins"
}

ALL="login keyboard_pointer unicode layouts clipboard sound microphone resize codecs widths backlog \
slow_link skipped_frames reconnect_automatic reconnect_ordinary replaced logout connection_killed wrong_password \
unknown_user revoked account_made_again credentials_open certificate_refused \
certificate_trusted screen_permission account_locked account_expired account_nologin"

if [ $# -eq 0 ]; then
    # shellcheck disable=SC2086
    set -- $ALL
fi
for name in "$@"; do
    case " $ALL " in
    *" $name "*) ;;
    *)
        echo "rdp-tcp: $name: no such case" >&2
        exit 2
        ;;
    esac
    C=$W/$name
    mkdir -p "$C/run"
    PUSER=$USER_A
    PPASS=$PASS_A
    CERT=/cert:ignore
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
