#!/bin/sh
# editor.sh: open a project in Unity's editor as an account, on a desktop of
# its own that no screen shows, drawn on a GPU's render node, and keep the
# editor's log, pictures of that desktop and what drew it.
#
#   sh -s -- [-n NODE] [-u EDITOR] [-g WxH] [-H | -h] [-e NAME=VALUE]... [-a ARG]... [-c TITLE]... ACCOUNT PROJECT OUT SECONDS < editor.sh
#   sh -s -- -x OUT COMMAND [ARG...] < editor.sh
#
# Run as root on the machine. ACCOUNT is the account, numbered 1000 or above,
# whose project and Unity it is. PROJECT is the project's directory, which
# holds ProjectSettings. OUT is a directory to make, which must not exist.
# SECONDS bounds the editor's run, and a picture is taken every 15 s of it and
# once more at its end.
#
# NODE is the render node the desktop draws on, /dev/dri/renderD128 unless
# given, or `pixman` for a desktop drawn by the processor. EDITOR is the
# editor's program; without it, the version that the project's
# ProjectVersion.txt names is looked for where the Hub installs editors, in
# ~/Unity/Hub/Editor and the directory that the Hub's secondaryInstallPath.json
# names, Hub 4's in unityhub/ of the configuration directory or Hub 3's in
# UnityHub/. WxH is the desktop's size, 1920x1080 unless given. The editor
# gets the account's ~/.config and ~/.cache, where Unity keeps its settings and
# licence, at the machine and over the remote desktop alike
# (nix/rdp-server/xfce.nix). -H starts Unity Hub on the desktop first,
# when no Hub of the account runs, gives it 30 s, and stops it afterwards. -h
# has the Hub open the project in place of the run, as its user opens it from
# the Hub's list: the run starts `unityhub --projectPath PROJECT`, which must
# find the project in the Hub's registry and no Hub of the account running,
# and the Hub starts the editor with its own options and the project's
# command-line arguments. -e puts NAME=VALUE in the editor's environment, or
# with -h the Hub's, which the editor inherits. -a adds ARG to the editor's
# command line, after its own options, as `-a -force-vulkan` has it draw
# with Vulkan in place of OpenGL; with -h the project's arguments in the Hub
# do that. -c closes each window titled TITLE as it opens, such as a New Scene
# dialog that the project's saved layout opens over the Scene view; nobody is
# at the desktop to close it.
#
# The desktop is labwc's headless output with Xwayland, as a remote session's
# is: wlroots draws with GLES2 on NODE, Xwayland gets glamor on it, and the
# editor's OpenGL, which is GLX, runs on that GPU. The editor gets the
# environment a session of the system gives every program, /etc/set-environment
# and /etc/rach2/session.d, which hold nix-ld's variables, a runtime directory
# and a D-Bus of its own, and none of the account's sessions. Its sound goes
# to a null sink of a PulseAudio of its own, as a remote session's does, so
# that nothing reaches the speakers. It is started as
# `EDITOR -projectPath PROJECT -logFile OUT/Editor.log ARG...`, so that the
# account's own Editor.log and Editor-prev.log stay as they are; the home and
# the project are written only by Unity itself. With -h the editor writes the
# account's own Editor.log, as the Hub has it, and the run copies it to OUT.
#
# -x runs COMMAND as the account on the running desktop of OUT, with its
# DISPLAY, WAYLAND_DISPLAY, runtime directory and D-Bus, and LIBX11 and
# LIBXTST set for nix/apps/rider/xtest.py, which presses keys and clicks
# there, such as Ctrl+P for the editor's Play mode.
#
# OUT gets `Editor.log`; `editor.out`, what the editor printed, or with -h
# what the Hub printed; `cmdline.txt`, with -h the editor's command line as
# the Hub gave it; `env`, the desktop's variables for -x, while the run
# lasts; `glxinfo.txt`,
# `glxinfo -B` through the desktop's X; `renderer.txt`, the log's lines that
# name the renderer, OpenGL's or Vulkan's device and driver; `licence.txt`, its
# lines on the licence and sign-in; `nodes.txt`, the files under /dev/dri that
# labwc, Xwayland and the editor hold, read a minute into the run and at its
# end; `shot-N.png` and `shot-end.png`, or `shot-keyring.png` when the
# keyring asked; `labwc.log`; `pulse.log`; `kernel.log`, the kernel's lines of
# the run; and `status`. OUT is the account's.
#
# A new remote session of the account, one that loginctl lists as remote and
# that was not there at the start, is its owner connecting: the run is stopped
# at once and leaves the machine to them. The status is 0 when the editor ran
# for SECONDS and was then stopped, the editor's own when it ended sooner, 3
# when the account's owner connected, 4 when the account's keyring asked for
# its password, which nobody types here, 1 when the run could not start, and
# with -h also when the Hub started no editor within 180 s or the editor ended
# sooner, whose status only the Hub sees, and 2 for a wrong usage. The scratch
# directory and every process of the run, the editor's licensing client,
# import workers and shader compilers among them, and with -H or -h the Hub's
# processes that the run started, are removed on every exit, and the editor
# dumps no core.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
desktop=''
pulse=''

fail()
{
    echo "editor: $*" >&2
    exit 1
}

# stop_editor: end the editor's process group, by TERM and after 30 s by KILL.
stop_editor()
{
    [ -n "$work" ] && [ -s "$work/editor.pid" ] || return 0
    kill -TERM -- -"$(cat "$work/editor.pid")" 2> /dev/null || return 0
    i=0
    while kill -0 -- -"$(cat "$work/editor.pid")" 2> /dev/null && [ $i -lt 30 ]; do
        i=$((i + 1))
        sleep 1
    done
    kill -KILL -- -"$(cat "$work/editor.pid")" 2> /dev/null
}

# pids PATH: the account's processes whose program or command line holds
# PATH, a path no other process holds. The program counts too, since the
# editor starts its import workers as a bare `Unity` in sessions of their own.
pids()
{
    for p in $(pgrep -u "$uid"); do
        case "$(readlink "/proc/$p/exe" 2> /dev/null) $(tr '\0' ' ' < "/proc/$p/cmdline" 2> /dev/null)" in
            *"$1"*) echo "$p" ;;
        esac
    done
}

# left PATH [KEEP]: the processes that pids PATH lists, but those in KEEP, a
# list of pids one a line.
left()
{
    pids "$1" | grep -v -x -F -e "${2:-}"
}

# sweep PATH [KEEP]: end the processes that left PATH KEEP lists, by TERM and
# after 30 s by KILL.
sweep()
{
    p=$(left "$1" "${2:-}")
    [ -n "$p" ] || return 0
    # shellcheck disable=SC2086 # p is a list of pids
    kill -TERM $p 2> /dev/null
    i=0
    while [ -n "$(left "$1" "${2:-}")" ] && [ $i -lt 30 ]; do
        i=$((i + 1))
        sleep 1
    done
    p=$(left "$1" "${2:-}")
    # shellcheck disable=SC2086 # p is a list of pids
    [ -z "$p" ] || kill -KILL $p 2> /dev/null
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    stop_editor
    if [ -n "$work" ] && [ -s "$work/labwc.pid" ]; then
        kill "$(cat "$work/labwc.pid")" 2> /dev/null
    fi
    [ -z "$desktop" ] || kill "$desktop" 2> /dev/null
    [ -z "${editordir:-}" ] || sweep "$editordir/"
    if [ -n "$pulse" ]; then
        kill "$pulse" 2> /dev/null
        wait "$pulse" 2> /dev/null
    fi
    [ -z "${hub_up:-}" ] || sweep '/usr/lib/unityhub/' "$hub_before"
    [ -z "${out:-}" ] || rm -f "$out/env"
    # gvfsd-fuse and the document portal, which the desktop's bus started,
    # mount in the runtime directory, and a mount outlives a daemon that was
    # killed; until it is gone it holds the scratch.
    i=0
    until [ -z "$work" ] || {
        awk -v w="$work/" 'index($2, w) == 1 { print $2 }' /proc/mounts | sort -r |
            while read -r m; do umount -l "$m" 2> /dev/null; done
        rm -rf --one-file-system "$work" 2> /dev/null
    } || [ "$i" -ge 15 ]; do
        i=$((i + 1))
        sleep 1
    done
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

usage()
{
    echo 'usage: editor.sh [-n NODE] [-u EDITOR] [-g WxH] [-H | -h] [-e NAME=VALUE]... [-a ARG]... [-c TITLE]... ACCOUNT PROJECT OUT SECONDS' >&2
    echo '       editor.sh -x OUT COMMAND [ARG...]' >&2
    exit 2
}

# library PATTERN: the first 64-bit library that the glob PATTERN finds in the
# store, for xtest.py, since the store holds i686 builds of the same names.
library()
{
    for f in $1; do
        [ "$(od -An -tx1 -j4 -N1 "$f" 2> /dev/null | tr -d ' ')" = 02 ] && echo "$f" && return
    done
}

# quote WORD: WORD as one word of sh.
quote()
{
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

# remote_sessions: the account's sessions that loginctl lists as remote.
remote_sessions()
{
    loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$uid" '$2 == u { print $1 }' |
        while read -r s; do
            [ "$(loginctl show-session "$s" -p Remote --value 2> /dev/null)" = yes ] && echo "$s"
        done
}

# -x: COMMAND as OUT's account on OUT's running desktop.
if [ "${1:-}" = -x ]; then
    [ $# -ge 3 ] || usage
    [ -s "$2/env" ] || fail "no desktop runs for $2"
    owner=$(stat -c %U "$2") || exit 1
    env=$2/env
    shift 2
    # shellcheck disable=SC2046 # env holds NAME=VALUE words without spaces
    exec runuser -u "$owner" -- env -i HOME="$(getent passwd "$owner" | cut -d: -f6)" \
        PATH="$PATH" $(cat "$env") "$@"
fi

node=/dev/dri/renderD128 editor='' size=1920x1080 hub='' opens='' environment='' rules='' arguments=''
while [ $# -gt 0 ]; do
    case $1 in
        -n | -u | -g | -e | -a | -c) [ $# -ge 2 ] || usage ;;
    esac
    case $1 in
        -n)
            node=$2
            shift
            ;;
        -u)
            editor=$2
            shift
            ;;
        -g)
            case $2 in [1-9]*x[1-9]*) ;; *) usage ;; esac
            size=$2
            shift
            ;;
        -e)
            case $2 in [A-Za-z_]*=*) ;; *) usage ;; esac
            environment="$environment export $(quote "$2");"
            shift
            ;;
        -a)
            arguments="$arguments $(quote "$2")"
            shift
            ;;
        -c)
            title=$(printf '%s' "$2" | sed 's/&/\&amp;/g; s/</\&lt;/g; s/>/\&gt;/g; s/"/\&quot;/g')
            rules="$rules<windowRule title=\"$title\"><action name=\"Close\"/></windowRule>"
            shift
            ;;
        -H) hub=1 ;;
        -h) opens=1 ;;
        --)
            shift
            break
            ;;
        -*) usage ;;
        *) break ;;
    esac
    shift
done
[ $# -eq 4 ] || usage
[ -z "$opens" ] || [ -z "$hub$arguments" ] || usage
account=$1 project=$2 out=$3 seconds=$4
case $seconds in '' | *[!0-9]*) usage ;; esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
[ -d "$project/ProjectSettings" ] || fail "$project is no Unity project: it has no ProjectSettings"
project=$(cd "$project" && pwd)
config=$home/.config cache=$home/.cache

# The editor: the one named, or the project's version where the Hub put it.
if [ -z "$editor" ]; then
    version=$(sed -n 's/^m_EditorVersion: *//p' "$project/ProjectSettings/ProjectVersion.txt" 2> /dev/null | tr -d '\r')
    [ -n "$version" ] || fail "$project/ProjectSettings/ProjectVersion.txt names no editor version"
    for dir in "$home/Unity/Hub/Editor" \
        "$(sed 's/^"//; s/"$//; s,\\/,/,g' "$config/unityhub/secondaryInstallPath.json" 2> /dev/null)" \
        "$(sed 's/^"//; s/"$//; s,\\/,/,g' "$config/UnityHub/secondaryInstallPath.json" 2> /dev/null)"; do
        [ -n "$dir" ] && [ -x "$dir/$version/Editor/Unity" ] && editor=$dir/$version/Editor/Unity && break
    done
    [ -n "$editor" ] || fail "no editor $version in $home/Unity/Hub/Editor or the Hub's secondary install path"
fi
[ -f "$editor" ] && [ -x "$editor" ] || fail "$editor is no program"
editordir=$(cd "$(dirname "$editor")" && pwd)
editor=$editordir/$(basename "$editor")
if [ -n "$(pids "$editordir/")" ]; then
    editordir=''
    fail "a Unity of $account already runs from that directory; it is left alone"
fi

# The node, which the account must open as wlroots will.
case $node in
    pixman) ;;
    /dev/dri/*)
        [ -c "$node" ] || fail "$node is no device"
        runuser -u "$account" -- test -r "$node" -a -w "$node" || fail "$account cannot open $node"
        ;;
    *) usage ;;
esac
hub_up=''
[ -z "$hub" ] || pgrep -u "$uid" -f '/usr/lib/unityhub/unityhub' > /dev/null || hub_up=1
if [ -n "$opens" ]; then
    # A Hub of the account that runs would open the project on its own desktop.
    ! pgrep -u "$uid" -f '/usr/lib/unityhub/unityhub' > /dev/null ||
        fail "a Unity Hub of $account runs, and -h needs none"
    hub_up=1
fi
# The Hub's helpers, such as its licensing client, may outlive a Hub of the
# account; the run stops only those it started.
hub_before=$(pids '/usr/lib/unityhub/')
x11=$(library '/nix/store/*-libx11-*/lib/libX11.so.6')
xtst=$(library '/nix/store/*-libxtst-*/lib/libXtst.so.6')
before=$(remote_sessions)

mkdir "$out" || exit 1
out=$(cd "$out" && pwd)
work=$(mktemp -d /run/rach2-unity.XXXXXX) || exit 1
mkdir -m 0700 "$work/config" "$work/run" "$work/pa"
# labwc runs a window rule's actions when its window first maps.
[ -z "$rules" ] || echo "<labwc_config><windowRules>$rules</windowRules></labwc_config>" > "$work/config/rc.xml"
chown -R "$account:" "$work" "$out" || fail "the scratch directory could not be given to $account"
kernel_lines=$(dmesg | wc -l)

# The sound server, the PulseAudio the remote desktop runs, with a null sink.
pa=''
for f in /nix/store/*-pulseaudio-*/bin/pulseaudio; do
    [ -e "$f" ] || continue
    pa=$f
    break
done
[ -n "$pa" ] || fail "no PulseAudio in the store for a null sink, and the editor could play aloud"
printf '%s\n' "load-module module-native-protocol-unix socket=$work/sound" \
    'load-module module-null-sink sink_name=editor rate=48000 channels=2' \
    'set-default-sink editor' > "$work/pulse.pa"
chown "$account:" "$work/pulse.pa"
runuser -u "$account" -- env -i HOME="$work/pa" XDG_RUNTIME_DIR="$work/pa" \
    "$pa" -nF "$work/pulse.pa" --daemonize=no --use-pid-file=no \
    --exit-idle-time=-1 > "$out/pulse.log" 2>&1 &
pulse=$!
i=0
until [ -S "$work/sound" ]; do
    i=$((i + 1))
    { [ $i -lt 100 ] && kill -0 "$pulse" 2> /dev/null; } || fail "the null sink did not start: $(tail -n 1 "$out/pulse.log")"
    sleep 0.1
done

# The editor's command, with the session's environment, in a file that the
# desktop runs in a process group of its own, so that all of it can be stopped.
{
    echo "echo \$\$ > $(quote "$work/editor.pid")"
    echo "echo \$\$ > $(quote "$out/program.pid")"
    echo "export XDG_CONFIG_HOME=$(quote "$config") XDG_CACHE_HOME=$(quote "$cache")"
    echo "export PULSE_SERVER=unix:$work/sound"
    # A crash would otherwise leave a core of some 20 GiB in the project.
    echo "ulimit -c 0"
    [ -z "$environment" ] || echo "$environment"
    if [ -n "$opens" ]; then
        printf 'exec unityhub --projectPath %s\n' "$(quote "$project")"
    else
        printf 'exec %s -projectPath %s -logFile %s%s\n' "$(quote "$editor")" "$(quote "$project")" \
            "$(quote "$out/Editor.log")" "$arguments"
    fi
} > "$work/editor.sh"

# What runs inside the desktop: its size, its variables for -x, glxinfo, the
# Hub with -H, then the editor, or with -h the Hub and the editor it starts, a
# picture every 15 s, the nodes held a minute in and at the end, and the
# editor's end. The desktop as a whole is bounded by SECONDS and 10 minutes.
cat > "$work/inside" << EOF
. /etc/set-environment
for fragment in /etc/rach2/session.d/*; do
    [ -r "\$fragment" ] && . "\$fragment"
done
echo \$LABWC_PID > '$work/labwc.pid'
cd $(quote "$project") || exit 1
nodes()
{
    echo "\$1:"
    x=\$(pgrep -u $uid -f "^[^ ]*Xwayland \$DISPLAY( |\\\$)")
    for p in \$LABWC_PID \$x \$(pgrep -g "\$(cat '$work/editor.pid' 2> /dev/null)" 2> /dev/null) \$hubbed; do
        echo "\$p \$(cat /proc/\$p/comm 2> /dev/null): \$(ls -l /proc/\$p/fd 2> /dev/null | grep -o '/dev/dri/.*' | sort | uniq -c | tr -s ' \n' ' ')"
    done
}
if command -v wlr-randr > /dev/null; then
    wlr-randr --output "\$(wlr-randr | awk 'NR == 1 { print \$1 }')" --custom-mode $size
else
    echo "editor: no wlr-randr, so the desktop keeps wlroots' 1280x720" >&2
fi
echo "DISPLAY=\$DISPLAY WAYLAND_DISPLAY=\$WAYLAND_DISPLAY XDG_RUNTIME_DIR=\$XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS=\$DBUS_SESSION_BUS_ADDRESS LIBX11=$x11 LIBXTST=$xtst" > '$out/env'
timeout -k 5 60 glxinfo -B > '$out/glxinfo.txt' 2>&1
if [ -z '$opens' ] && [ -n '$hub_up' ]; then
    PULSE_SERVER=unix:$work/sound XDG_CONFIG_HOME=$(quote "$config") XDG_CACHE_HOME=$(quote "$cache") \\
        unityhub > '$out/hub.log' 2>&1 &
    sleep 30
fi
begin=\$(date +%s)
touch '$work/begin'
setsid sh '$work/editor.sh' > '$out/editor.out' 2>&1 &
editor=\$!
hubbed=''
# The keyring's prompt asks for the account's password: picture it and stop.
asked()
{
    pgrep -u $uid -x gcr-prompter > /dev/null || return 1
    timeout -k 5 30 xfce4-screenshooter -f -s '$out/shot-keyring.png' > /dev/null 2>&1
    echo "editor: the keyring asks for $account's password, which nobody types here" >> '$out/editor.out'
    echo 4 > '$work/status'
    kill -TERM -- -\$(cat '$work/editor.pid' 2> /dev/null) 2> /dev/null
    labwc --exit
}
if [ -n '$opens' ]; then
    # The Hub starts the editor in a group of its own; the oldest of the
    # account's processes that run the editor's program is its main one.
    while kill -0 \$editor 2> /dev/null && [ \$((\$(date +%s) - begin)) -lt 180 ]; do
        for p in \$(pgrep -u $uid -x Unity); do
            case \$(readlink /proc/\$p/exe 2> /dev/null) in
                $(quote "$editordir")/*)
                    hubbed=\$p
                    break
                    ;;
            esac
        done
        [ -z "\$hubbed" ] || break
        ! asked || exit
        sleep 1
    done
    if [ -z "\$hubbed" ]; then
        echo "editor: the Hub started no editor" >> '$out/editor.out'
        echo 1 > '$work/status'
        labwc --exit
        exit
    fi
    tr '\\0' ' ' < /proc/\$hubbed/cmdline > '$out/cmdline.txt'
    echo >> '$out/cmdline.txt'
    begin=\$(date +%s)
fi
watched=\${hubbed:-\$editor}
n=0 held=''
while kill -0 \$watched 2> /dev/null && [ \$((\$(date +%s) - begin)) -lt $seconds ]; do
    sleep 1
    ! asked || exit
    if [ \$(((\$(date +%s) - begin) / 15)) -gt \$n ]; then
        n=\$((n + 1))
        timeout -k 5 30 xfce4-screenshooter -f -s '$out/shot-'\$n.png > /dev/null 2>&1
    fi
    if [ -z "\$held" ] && [ \$((\$(date +%s) - begin)) -ge 60 ]; then
        nodes 'a minute in' >> '$out/nodes.txt'
        held=1
    fi
done
if kill -0 \$watched 2> /dev/null; then
    nodes 'at the end' >> '$out/nodes.txt'
    timeout -k 5 30 xfce4-screenshooter -f -s '$out/shot-end.png' > /dev/null 2>&1
    if [ -n "\$hubbed" ]; then
        kill -TERM \$hubbed
        i=0
        while kill -0 \$hubbed 2> /dev/null && [ \$i -lt 30 ]; do
            i=\$((i + 1))
            sleep 1
        done
    fi
    kill -TERM -- -\$(cat '$work/editor.pid') 2> /dev/null
    i=0
    while kill -0 \$editor 2> /dev/null && [ \$i -lt 30 ]; do
        i=\$((i + 1))
        sleep 1
    done
    kill -KILL -- -\$(cat '$work/editor.pid') 2> /dev/null
    wait \$editor
    status=0
else
    timeout -k 5 30 xfce4-screenshooter -f -s '$out/shot-end.png' > /dev/null 2>&1
    if [ -n "\$hubbed" ]; then
        kill -TERM -- -\$(cat '$work/editor.pid') 2> /dev/null
        status=1
    else
        wait \$editor
        status=\$?
    fi
fi
echo "editor: the editor's status: \$status" >> '$out/editor.out'
echo \$status > '$work/status'
labwc --exit
EOF
chown "$account:" "$work/inside" "$work/editor.sh"

renderer=''
[ "$node" = pixman ] && renderer=WLR_RENDERER=pixman || renderer=WLR_RENDER_DRM_DEVICE=$node
bus=''
command -v dbus-run-session > /dev/null && bus='dbus-run-session --'
echo "editor: starting $editor on $project as $account for at most $seconds s, drawn on $node"
cd "$work" || exit 1
# shellcheck disable=SC2086 # bus is a command of two words or none
runuser -u "$account" -- env -i HOME="$home" USER="$account" LOGNAME="$account" PATH="$PATH" \
    XDG_RUNTIME_DIR="$work/run" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 "$renderer" \
    WLR_LIBINPUT_NO_DEVICES=1 LABWC_UPDATE_ACTIVATION_ENV=0 \
    $bus timeout -k 10 $((seconds + 600)) labwc --config-dir "$work/config" -s "sh $work/inside" \
    > "$out/labwc.log" 2>&1 &
desktop=$!

# The run ends with the desktop, or as soon as the account's owner connects.
connected=''
while kill -0 "$desktop" 2> /dev/null; do
    sleep 5
    for s in $(remote_sessions); do
        case " $(echo "$before" | tr '\n' ' ') " in *" $s "*) continue ;; esac
        connected=$s
    done
    [ -z "$connected" ] || break
done
if [ -n "$connected" ]; then
    echo "editor: $account connected, in session $connected; the run stops and leaves the machine to them" >&2
    stop_editor
    kill "$(cat "$work/labwc.pid" 2> /dev/null)" 2> /dev/null
fi
wait "$desktop"
desktop=''
# The pids end with the desktop, and are not to be signalled again.
rm -f "$work/labwc.pid" "$work/editor.pid"
[ -z "$connected" ] || echo 3 > "$work/status"
sweep "$editordir/"
[ -z "$hub_up" ] || sweep '/usr/lib/unityhub/' "$hub_before"

dmesg | tail -n +$((kernel_lines + 1)) > "$out/kernel.log"
# With -h the editor wrote the account's own log, under the configuration
# directory it was given, or ~/.config when it reads no XDG_CONFIG_HOME.
if [ -n "$opens" ]; then
    for log in "$config/unity3d/Editor.log" "$home/.config/unity3d/Editor.log"; do
        if [ -e "$work/begin" ] && [ "$log" -nt "$work/begin" ]; then
            cp "$log" "$out/Editor.log"
            break
        fi
    done
fi
# Vulkan's start lists every extension and function it loads; leave them out.
grep -E 'Renderer:|Vendor:|Version:|GfxDevice|OpenGL|Vulkan' "$out/Editor.log" 2> /dev/null |
    grep -v -E 'extensions: name=|Loaded (instance|device) function' | head -n 40 > "$out/renderer.txt"
grep -i -E 'licen[cs]|entitlement|sign.?in|activat' "$out/Editor.log" 2> /dev/null | head -n 40 > "$out/licence.txt"
status=$(cat "$work/status" 2> /dev/null || echo 1)
echo "$status" > "$out/status"
chown -R "$account:" "$out"

grep -E 'OpenGL renderer|Accelerated' "$out/glxinfo.txt"
cat "$out/nodes.txt" 2> /dev/null
cat "$out/renderer.txt"
tail -n 5 "$out/licence.txt"
tail -n 5 "$out/editor.out"
echo "editor: result: status $status, output in $out"
exit "$status"
