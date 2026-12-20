#!/bin/sh
# run.sh: task 6696's run on the testing host: the installed system of a
# commit in QEMU, an account of the run's own with the fixture home beside
# this file, and every program of owner-apps.md started from its menu entry
# in the machine's session and in the remote one.
#
#   sh run.sh start            boot the machine
#   sh run.sh prepare          the GNU root, the account, the home, no route
#   sh run.sh machine          log the account in at the login window
#   sh run.sh remote           connect the remote desktop's client as it
#   sh run.sh starts SESSION [NAME...]
#                              start the programs of programs.list, or NAMEs,
#                              each with the network when MENU_NET is set
#   sh run.sh in COMMAND       run COMMAND in the account's session
#   sh run.sh shot FILE        a picture of the account's session
#   sh run.sh keys CHORD...    press keys at the machine
#   sh run.sh type TEXT        type TEXT at the machine
#   sh run.sh reset            end the account's sessions, restore its home
#   sh run.sh ssh [COMMAND]    a root shell or COMMAND in the machine
#   sh run.sh stop             stop the client and the machine
#
# MENU_TREE is a tree at the commit, in which `make ARCH=x86_64 rach2
# nix-init nix-system NIX_MODULES='[ TREE/nix/system/lenovo.nix ]'` has run
# and MENU_TREE/build/menu holds installed.disk, which
# tests/system/systemd/mkdisk.sh wrote from that generation, and gnu.ext2, a
# GNU root image with the apps layer. The machine has 16 GiB of memory and 4
# processors, as the LENOVO has, a swap disk of 8 GiB labelled `swap` for
# nix/memory, and the GNU root as its third disk, read only, which `prepare`
# mounts at /run/rach2-gnu as rach2-gnu.service mounts the LENOVO's third
# partition. Its state is in MENU_TREE/build/menu/machine, and the pictures
# and each start's output in MENU_PICTURES/SESSION, where SESSION is
# rach2-xfce or rdp-xfce.
#
# `prepare` makes the account apprun, uid 1500, in the groups of the system's
# desktop account, with a password of the run's own in the state directory,
# enrolled for the remote desktop, and gives it the fixture home and
# Blender's preferences, made by Blender itself in the background with no
# splash screen. It has rdpd draw the remote session in software, since the
# render node of the LENOVO's module is QEMU's virtio-gpu here, which cannot
# give the compositor buffers. It removes the default route, so that no
# program reaches beyond the machine but Steam, whose start has the route back
# (NET `net`).
# `in` and `shot` act in the session of the account's oldest panel, as
# start.sh does; `keys` and `type` are the installed desktop's.
# `reset` ends every session of the account and gives it the fixture home
# again, so that each session starts from the same files. It waits until
# logind has let the account go, about 10 s after its last session: a login
# at the window before then fails, task 6701.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
tree=${MENU_TREE:?MENU_TREE names the built tree}
tree=$(cd "$tree" && pwd)
state=$tree/build/menu
pictures=${MENU_PICTURES:-$state/pictures}
account=apprun
desktop=$tree/tests/system/installed-desktop/run.sh
client=$state/client
bin=${MENU_CLIENT:-$state/rdp-desktop}/bin

RACH2_DESKTOP=$state/machine
RACH2_DESKTOP_DISK=$state/installed.disk
RACH2_DESKTOP_KERNEL=$tree/build/x86_64/rach2/kernel
RACH2_DESKTOP_MEMORY=16G
RACH2_DESKTOP_DEVICES="-drive file=$state/swap.disk,format=raw,if=virtio
    -drive file=$state/gnu.ext2,format=raw,if=virtio,readonly=on"
export RACH2_DESKTOP RACH2_DESKTOP_DISK RACH2_DESKTOP_KERNEL RACH2_DESKTOP_MEMORY
export RACH2_DESKTOP_DEVICES

fail()
{
    echo "menu: $*" >&2
    exit 1
}

# machine COMMAND...: run.sh's COMMAND for this machine.
machine()
{
    RACH2_DESKTOP_NET="hostfwd=tcp:127.0.0.1:$(cat "$RACH2_DESKTOP/rdp-port")-:3389" \
        sh "$desktop" "$@"
}

# on SCRIPT: run SCRIPT as root in the machine.
on()
{
    machine ssh "$1" < /dev/null
}

free_port()
{
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

do_start()
{
    mkdir -p "$RACH2_DESKTOP"
    if [ ! -f "$state/swap.disk" ]; then
        truncate -s 8G "$state/swap.disk"
        printf 'label: dos\nstart=2048, type=82\n' | sfdisk -q "$state/swap.disk"
        mkswap -L swap -o 1048576 "$state/swap.disk" > /dev/null 2>&1
    fi
    free_port > "$RACH2_DESKTOP/rdp-port"
    machine start
    on 'uname -v; swapon --show --noheadings; free -m | sed -n 2p'
}

# home: put the fixture home in place of the account's, with what prepare made.
home()
{
    tar -C "$here/home" -cf - . |
        machine ssh "set -e; rm -rf /home/$account; mkdir -m 700 /home/$account
            tar -C /home/$account -xf -
            mkdir -p /home/$account/.config/blender/4.5/config
            cp /tmp/menu/userpref.blend /home/$account/.config/blender/4.5/config/
            chown -R $account:users /home/$account; chmod 700 /home/$account"
}

do_prepare()
{
    [ -s "$state/password" ] || (umask 077 && head -c 12 /dev/urandom | base64 | tr -d '/+=' > "$state/password")
    tar -C "$here" -cf - start.sh spawn.py -C "$here/../install-proof" wl.py \
        -C "$tree/tests/graphics" zoom.py |
        machine ssh 'rm -rf /tmp/menu && mkdir -p /tmp/menu && tar -C /tmp/menu -xf - && chmod 755 /tmp/menu'
    on 'set -e; mkdir -p /run/rach2-gnu
        grep -q " /run/rach2-gnu " /proc/mounts || mount -t ext2 -o ro,nosuid,nodev /dev/disk2 /run/rach2-gnu
        test -x /run/rach2-gnu/usr/bin/obs && echo "menu: the GNU root at /run/rach2-gnu"'
    on "id $account > /dev/null 2>&1 || useradd -m -u 1500 -g users -G audio,video,input,render \
        -s /run/current-system/sw/bin/bash $account; id $account"
    printf '%s:%s\n' "$account" "$(cat "$state/password")" | machine ssh chpasswd
    # The LENOVO's render node is its HD 4400; QEMU's is virtio-gpu, on which
    # Mesa falls back to kms_swrast, whose dumb buffers a render node refuses,
    # so the remote session's output never comes. rdpd draws in software, as
    # on a machine whose module names no node.
    on 'mkdir -p /run/systemd/system/rdpd.service.d &&
        printf "[Service]\nEnvironment=RDP_RENDER_NODE=/dev/null\n" > /run/systemd/system/rdpd.service.d/menu-6696.conf &&
        systemctl daemon-reload'
    machine ssh "rdp-cred add -s $account && systemctl restart rdpd && systemctl is-active rdpd" < "$state/password"
    # Blender's preferences, saved by Blender in a scratch home, with its
    # splash screen off, which a first start without preferences shows.
    on "set -e; rm -rf /tmp/menu/bl; mkdir -p /tmp/menu/bl
        HOME=/tmp/menu/bl blender -b --factory-startup --python-expr \
            'import bpy; bpy.context.preferences.view.show_splash = False; bpy.ops.wm.save_userpref()' \
            > /tmp/menu/bl.log 2>&1 || { tail -n 20 /tmp/menu/bl.log; exit 1; }
        cp /tmp/menu/bl/.config/blender/4.5/config/userpref.blend /tmp/menu/userpref.blend
        rm -rf /tmp/menu/bl; ls -l /tmp/menu/userpref.blend"
    home
    noroute
}

# noroute: remove every default route, the kernel's and DHCP's.
noroute()
{
    on 'while ip route del default 2> /dev/null; do :; done; echo "menu: routes:"; ip route'
}

# panel: wait until the account's panel runs.
panel()
{
    on "for i in \$(seq 120); do pgrep -o -u $account xfce4-panel > /dev/null && exit 0; sleep 1; done; exit 1" ||
        fail "no panel of $account after 120 s"
    sleep 10
}

running()
{
    [ -s "$client/$1.pid" ] && kill -0 "$(cat "$client/$1.pid")" 2> /dev/null
}

spawn()
{
    name=$1
    shift
    setsid nohup "$@" > "$client/$name.log" 2>&1 < /dev/null &
    echo $! > "$client/$name.pid"
}

do_remote()
{
    mkdir -p "$client/home"
    if ! running xvfb; then
        rm -f "$client/display"
        spawn xvfb "$bin/Xvfb" -displayfd 3 -screen 0 1400x800x24 -nolisten tcp 3> "$client/display"
        until [ -s "$client/display" ]; do
            running xvfb || fail "Xvfb ended; see $client/xvfb.log"
            sleep 1
        done
    fi
    DISPLAY=:$(cat "$client/display") HOME=$client/home
    export DISPLAY HOME
    running openbox || spawn openbox "$bin/openbox"
    if ! running freerdp; then
        setsid nohup "$bin/xfreerdp" "/v:127.0.0.1:$(cat "$RACH2_DESKTOP/rdp-port")" "/u:$account" \
            /size:1366x768 /cert:tofu -multitransport /from-stdin:force \
            < "$state/password" > "$client/freerdp.log" 2>&1 &
        echo $! > "$client/freerdp.pid"
    fi
    panel
    on "loginctl list-sessions --no-legend; pgrep -u $account -a labwc"
}

do_client_stop()
{
    for name in freerdp openbox xvfb; do
        ! running "$name" || kill "$(cat "$client/$name.pid")"
        rm -f "$client/$name.pid"
    done
}

do_starts()
{
    session=$1
    shift
    mkdir -p "$pictures/$session"
    grep -v '^#' "$here/programs.list" | while read -r name wait settle net title entry; do
        [ -n "$name" ] || continue
        if [ $# -gt 0 ]; then
            case " $* " in
                *" $name "*) ;;
                *) continue ;;
            esac
        fi
        [ "$title" != - ] || title=
        [ -z "${MENU_NET:-}" ] || net=net
        [ "$net" != net ] || on 'ip route add default via 10.0.2.2'
        quoted=$(printf '%s' "$entry" | sed "s/'/'\\\\''/g")
        machine ssh "MENU_OUT=/tmp/menu/shots/$session sh /tmp/menu/start.sh $name '$quoted' $wait $settle '$title'" \
            < /dev/null 2>&1 | tee "$pictures/$session/$name.out" || :
        [ "$net" != net ] || noroute
        on "cat /tmp/menu/shots/$session/$name.png" > "$pictures/$session/$name.png" 2> /dev/null ||
            rm -f "$pictures/$session/$name.png"
        on "cat /tmp/menu/shots/$session/$name.log" > "$pictures/$session/$name.log" 2> /dev/null || :
    done
}

# panel_env: the shell words that set e to the environ file of the account's
# oldest panel.
panel_env="pid=\$(pgrep -o -u $account xfce4-panel) && e=/proc/\$pid/environ"

do_in()
{
    quoted=$(printf '%s' "$1" | sed "s/'/'\\\\''/g")
    on "$panel_env && cp \$e /tmp/menu/in.env && : > /tmp/menu/in.log &&
        chown $account /tmp/menu/in.env /tmp/menu/in.log && chmod 600 /tmp/menu/in.env &&
        systemd-run -q --user -M $account@ --collect -p ExitType=cgroup -- \
            /run/current-system/sw/bin/python3 /tmp/menu/spawn.py /tmp/menu/in.env /tmp/menu/in.log '$quoted'"
}

do_shot()
{
    on "$panel_env && XDG_RUNTIME_DIR=\$(tr '\0' '\n' < \$e | sed -n 's/^XDG_RUNTIME_DIR=//p') \
        WAYLAND_DISPLAY=\$(tr '\0' '\n' < \$e | sed -n 's/^WAYLAND_DISPLAY=//p') \
        python3 /tmp/menu/wl.py shot /tmp/menu/in.png" &&
        on 'cat /tmp/menu/in.png' > "$1"
}

do_reset()
{
    on "loginctl terminate-user $account 2> /dev/null || :
        for i in \$(seq 60); do pgrep -u $account > /dev/null || break; sleep 1; done
        pgrep -u $account -a || echo 'menu: no process of $account left'
        for i in \$(seq 30); do loginctl show-user $account > /dev/null 2>&1 || break; sleep 1; done"
    do_client_stop
    home
}

command=${1:-}
[ $# -eq 0 ] || shift
case $command in
    start) do_start ;;
    prepare) do_prepare ;;
    machine)
        machine login "$account" "$(cat "$state/password")"
        panel
        ;;
    remote) do_remote ;;
    starts)
        [ $# -ge 1 ] || fail "starts SESSION [NAME...]"
        do_starts "$@"
        ;;
    in)
        [ $# -eq 1 ] || fail "in COMMAND"
        do_in "$1"
        ;;
    shot)
        [ $# -eq 1 ] || fail "shot FILE"
        do_shot "$1"
        ;;
    keys | type) machine "$command" "$@" ;;
    reset) do_reset ;;
    ssh) machine ssh "$@" ;;
    stop)
        do_client_stop
        machine stop
        ;;
    *)
        sed -n '2,/^$/s/^# \{0,1\}//p' "$0" >&2
        exit 2
        ;;
esac
