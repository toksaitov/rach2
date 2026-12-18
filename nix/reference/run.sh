#!/bin/sh
#
# run.sh: build the reference system from the lock and run it in QEMU.
#
# Usage: run.sh start [MODULE.nix...]
#        run.sh ssh [COMMAND...]
#        run.sh app COMMAND...
#        run.sh shot FILE.png
#        run.sh keys CHORD...
#        run.sh type TEXT
#        run.sh click X Y
#        run.sh move X Y
#        run.sh stop
#        run.sh reset
#
# `start` builds the guest, with each MODULE added to it, boots it and returns
# once ssh answers and the graphical session has its compositor, or, for a
# MODULE that sets no automatic login, once the login window runs. `ssh` runs
# COMMAND, or a shell, as root. `app` starts COMMAND in the graphical session
# as the account `desktop` and returns, and its output goes to that account's
# journal. `shot` writes a picture of the screen. `keys` presses each CHORD on
# the guest's keyboard in turn, its keys joined by `+` and named as QEMU's
# qcodes, such as `ctrl+alt+t`, `shift+a` or `ret`; `type` presses the keys of
# TEXT, which is ASCII, on a US keyboard; `click` moves the pointer to pixel X,
# Y of the 1366x768 screen and clicks its left button; `move` moves it there
# and clicks nothing. `stop` shuts the guest down and keeps its disk; `reset`
# removes the disk too, so that the next start is a first boot.
#
# The guest reads the host's /nix/store through virtiofs, and writes to a disk
# of its own. Its first boot takes this host's time zone, as an installed
# system takes the GNU root's. Its state is in `build/reference`, or the
# directory RACH2_REFERENCE names, so that two guests run side by side with
# two of them; a file put in its `shared` is in the guest's /tmp/shared.
# Beside it are the sockets: `serial`, with a root login on the guest's serial
# line and `serial.log` as its record, `vnc` and `qmp`.
# RACH2_REFERENCE_VM=vm-novt starts the guest whose kernel was built without
# virtual terminals.
#
# It needs Nix and /dev/kvm, and python3 for QMP. The exit status is 0 when
# the command did its work, 1 when it failed and 2 for a wrong usage; `ssh`
# gives the guest's own.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
state=${RACH2_REFERENCE:-$here/../../build/reference}
patience=${RACH2_REFERENCE_PATIENCE:-60}

# fail TEXT: say why the command ends, and end it.
fail()
{
    echo "reference: $*" >&2
    exit 1
}

# qmp COMMAND [NAME=VALUE...]: give the guest's QEMU one command, and fail
# when it refuses or when no QEMU listens.
qmp()
{
    (cd "$state" && python3 - "$@" << 'EOF'
import json, socket, sys
s = socket.socket(socket.AF_UNIX)
try:
    s.connect("qmp")
except OSError:
    sys.exit(1)
f = s.makefile("rw")
f.readline()
args = dict(a.split("=", 1) for a in sys.argv[2:])
# A value in brackets is JSON, as the keys of send-key and the events of
# input-send-event are.
args = {k: json.loads(v) if v[:1] in "[{" else v for k, v in args.items()}
for command in ({"execute": "qmp_capabilities"},
                {"execute": sys.argv[1], "arguments": args}):
    f.write(json.dumps(command) + "\n")
    f.flush()
    answer = {"event": ""}
    while "event" in answer:
        answer = json.loads(f.readline() or '{"error": {"desc": "QEMU ended"}}')
    if "error" in answer:
        sys.exit("reference: qemu: " + answer["error"]["desc"])
EOF
    )
}

# press CHORD: press the keys of CHORD, joined by `+`, together.
press()
{
    keys=$(printf '%s\n' "$1" | tr '+' '\n' | sed 's/.*/{"type": "qcode", "data": "&"}/' | paste -sd, -)
    qmp send-key "keys=[$keys]" || fail "QEMU refused the keys $1"
}

# chord CHARACTER: print the chord that types CHARACTER on a US keyboard.
chord()
{
    case $1 in
        [a-z0-9]) echo "$1" ;;
        [A-Z]) echo "shift+$(printf '%s' "$1" | tr A-Z a-z)" ;;
        ' ') echo spc ;;
        -) echo minus ;;
        _) echo shift+minus ;;
        .) echo dot ;;
        ,) echo comma ;;
        /) echo slash ;;
        :) echo shift+semicolon ;;
        \>) echo shift+dot ;;
        \<) echo shift+comma ;;
        \|) echo shift+backslash ;;
        \&) echo shift+7 ;;
        \") echo shift+apostrophe ;;
        \;) echo semicolon ;;
        =) echo equal ;;
        \') echo apostrophe ;;
        '!') echo shift+1 ;;
        @) echo shift+2 ;;
        '#') echo shift+3 ;;
        '$') echo shift+4 ;;
        %) echo shift+5 ;;
        ^) echo shift+6 ;;
        '*') echo shift+8 ;;
        '(') echo shift+9 ;;
        ')') echo shift+0 ;;
        +) echo shift+equal ;;
        '[') echo bracket_left ;;
        ']') echo bracket_right ;;
        '{') echo shift+bracket_left ;;
        '}') echo shift+bracket_right ;;
        '?') echo shift+slash ;;
        '~') echo shift+grave_accent ;;
        '`') echo grave_accent ;;
        \\) echo backslash ;;
        *) fail "type: no key for '$1'" ;;
    esac
}

# running: whether the guest's QEMU answers.
running()
{
    qmp query-status
}

# guest COMMAND...: run COMMAND in the guest as root, or a login shell. It
# reads standard input, so a caller whose command wants none gives /dev/null.
# A host may stop all its guests for some ten seconds, as WSL does, so it
# gives up only after RACH2_REFERENCE_PATIENCE seconds, 60 by default, with
# no answer; `start`, which asks until there is one, gives up after 5.
guest()
{
    ssh -F /dev/null -i "$state/key" -p "$(cat "$state/port")" \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o LogLevel=ERROR -o ConnectTimeout="$patience" root@127.0.0.1 "$@"
}

start()
{
    modules=
    for module; do
        [ -f "$module" ] || fail "no module $module"
        modules="$modules $(cd "$(dirname "$module")" && pwd)/$(basename "$module")"
    done
    ! running || fail "the guest already runs; stop it first"

    mkdir -p "$state/shared"
    nix-build "$here" -A "${RACH2_REFERENCE_VM:-vm}" --arg modules "[$modules ]" \
        -o "$state/vm" > /dev/null

    [ -f "$state/key" ] || ssh-keygen -q -t ed25519 -N '' -C reference -f "$state/key"
    {
        echo "f+ /etc/ssh/reference_keys 0644 root root - $(cat "$state/key.pub")"
        zone=$(readlink /etc/localtime) || zone=
        case $zone in
            */zoneinfo/?*) echo "L /etc/localtime - - - - /etc/zoneinfo/${zone##*/zoneinfo/}" ;;
        esac
    } > "$state/tmpfiles"
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$state/port"
    rm -f "$state/qmp" "$state/serial" "$state/vnc"

    # The script that starts QEMU keeps its sockets where TMPDIR says.
    TMPDIR=$state USE_TMPDIR=1 SHARED_DIR=$state/shared \
        NIX_DISK_IMAGE=$state/disk.qcow2 \
        QEMU_NET_OPTS="hostfwd=tcp:127.0.0.1:$(cat "$state/port")-:22" \
        setsid nohup "$state"/vm/bin/run-*-vm > "$state/qemu.log" 2>&1 < /dev/null &
    vm=$!

    # A boot that has stopped shows in the serial log, so the wait ends with
    # QEMU or with the guest's answer.
    until (patience=5 && guest true) < /dev/null 2> /dev/null; do
        kill -0 "$vm" 2> /dev/null || {
            cat "$state/qemu.log" >&2
            fail "QEMU ended; see $state/serial.log"
        }
        sleep 1
    done
    guest 'systemctl is-system-running --wait > /dev/null || systemctl --failed --no-legend
        until [ -S /run/user/1001/wayland-0 ] || systemctl is-active -q desktop-greeter ||
            systemctl is-failed -q desktop-session@desktop; do sleep 1; done
        ! systemctl is-failed -q desktop-session@desktop' < /dev/null || fail "the graphical session did not start"
    echo "reference: started: ssh on 127.0.0.1 port $(cat "$state/port"), the rest in $state"
}

stop()
{
    running || return 0
    # ssh fails when the guest drops it on the way down, and QEMU may be gone
    # by the time it is asked again.
    guest poweroff < /dev/null 2> /dev/null || qmp system_powerdown || ! running
    while running; do
        sleep 1
    done
}

command=${1:-}
[ "$#" -eq 0 ] || shift
case $command in
    start)
        command -v nix-build > /dev/null || fail "Nix is not installed"
        mkdir -p "$state"
        state=$(cd "$state" && pwd)
        start "$@"
        ;;
    ssh)
        guest "$@"
        ;;
    app)
        [ "$#" -gt 0 ] || fail "app needs a command"
        line=
        for word; do
            line="$line '$(printf '%s' "$word" | sed "s/'/'\\\\''/g")'"
        done
        # The unit lasts while any of its processes do, so that a launcher
        # that exits once its program has started, as Code's does, does not
        # take the program down with it. The login shell puts the system's
        # language in place of the session's, which the user's systemd has.
        guest "systemd-run -q --user --machine=desktop@ --collect \
            -p ExitType=cgroup -- \
            /run/current-system/sw/bin/bash -lc 'export \"\$(systemctl --user show-environment |
            grep ^LANG=)\"; exec \"\$@\"' app $line" < /dev/null
        ;;
    shot)
        [ "$#" -eq 1 ] || fail "shot needs a file"
        qmp screendump filename=shot.png format=png || fail "no picture"
        mv "$state/shot.png" "$1"
        ;;
    keys)
        [ "$#" -gt 0 ] || fail "keys needs a chord"
        for c; do
            press "$c"
        done
        ;;
    type)
        [ "$#" -eq 1 ] || fail "type needs one text"
        text=$1
        while [ -n "$text" ]; do
            rest=${text#?}
            c=$(chord "${text%"$rest"}")
            press "$c"
            text=$rest
        done
        ;;
    click)
        [ "$#" -eq 2 ] || fail "click needs X and Y"
        # The tablet's axes run from 0 to 32767 across the screen. The pointer
        # comes from a point beside the place, since a guest started anew
        # drops a place equal to the one it read from the tablet at first.
        y=$(($2 * 32767 / 767))
        for x in $((($1 > 8 ? $1 - 8 : $1 + 8) * 32767 / 1365)) $(($1 * 32767 / 1365)); do
            move='{"type": "abs", "data": {"axis": "x", "value": '$x'}}, {"type": "abs", "data": {"axis": "y", "value": '$y'}}'
            qmp input-send-event "events=[$move]" || fail "QEMU refused the pointer"
        done
        for down in true false; do
            qmp input-send-event "events=[{\"type\": \"btn\", \"data\": {\"down\": $down, \"button\": \"left\"}}]" ||
                fail "QEMU refused the button"
        done
        ;;
    move)
        [ "$#" -eq 2 ] || fail "move needs X and Y"
        move='{"type": "abs", "data": {"axis": "x", "value": '$(($1 * 32767 / 1365))'}}, {"type": "abs", "data": {"axis": "y", "value": '$(($2 * 32767 / 767))'}}'
        qmp input-send-event "events=[$move]" || fail "QEMU refused the pointer"
        ;;
    stop)
        stop
        ;;
    reset)
        stop
        rm -f "$state/disk.qcow2"
        ;;
    *)
        echo "usage: run.sh start [MODULE.nix...] | ssh [COMMAND...] | app COMMAND... |" \
            "shot FILE.png | keys CHORD... | type TEXT | click X Y | move X Y | stop | reset" >&2
        exit 2
        ;;
esac
