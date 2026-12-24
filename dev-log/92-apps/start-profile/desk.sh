#!/bin/sh
#
# desk.sh: a desktop for the start measurement alone, with nothing on the
# panel and nothing on the speakers.
#
# Usage: desk.sh up|down
#
# `up` makes the account startbench if it is missing and starts labwc on the
# GPU with a headless output of 1366x768, a session bus, an unlocked keyring
# and a sound server with a null sink, all in the cgroup start6858/desk. A
# process there holds a network namespace that has the loopback alone, which
# start.py -n puts a program in. START_SOFTWARE=1 has labwc draw
# by pixman, for a guest whose render node is not a GPU's, and START_DEBUG=1 has
# it log all that it does. START_LIBS names a directory whose libraries labwc
# takes before its own. `down` ends every process of both cgroups.
# Runs as root on NixOS over Rach2 or Linux.
set -u
R=/run/start6858 T=$(cd "$(dirname "$0")" && pwd) C=/sys/fs/cgroup/start6858
case ${1:-} in
up)
    id startbench > /dev/null 2>&1 ||
        useradd -m -u 1622 -g users -G video,render -s /run/current-system/sw/bin/bash startbench || exit 1
    mkdir -p $R/x "$T/out" $C/desk $C/run
    chown startbench:users $R $R/x
    chmod 700 $R/x
    gpu=WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128
    [ -z "${START_SOFTWARE:-}" ] || gpu=WLR_RENDERER=pixman
    pa=$(ls -d /nix/store/*-pulseaudio-*/bin/pulseaudio | head -n 1)
    printf '%s\n' "load-module module-native-protocol-unix socket=$R/sound" \
        'load-module module-null-sink sink_name=none rate=48000 channels=2' 'set-default-sink none' > $R/pulse.pa
    cat > $R/session <<X
#!/bin/sh
export HOME=/home/startbench USER=startbench LOGNAME=startbench SHELL=/run/current-system/sw/bin/bash TERM=dumb
. /etc/set-environment
export MESA_DISK_CACHE_DATABASE=true XDG_RUNTIME_DIR=$R/x XDG_STATE_HOME=\$HOME/.local/state XDG_CONFIG_HOME=\$HOME/.config XDG_CACHE_HOME=\$HOME/.cache
export XDG_CONFIG_DIRS=/etc/xdg/rach2-xfce:\${XDG_CONFIG_DIRS:-/etc/xdg}
export XDG_CURRENT_DESKTOP=XFCE XDG_SESSION_TYPE=wayland XDG_MENU_PREFIX=xfce- DESKTOP_SESSION=xfce GDK_BACKEND=wayland,x11 QT_QPA_PLATFORM=wayland CLUTTER_BACKEND=gdk MOZ_ENABLE_WAYLAND=1
export PULSE_SERVER=unix:$R/sound
cd \$HOME
HOME=$R/x $pa -nF $R/pulse.pa --daemonize=no --use-pid-file=no --exit-idle-time=-1 > $R/x/pulse.log 2>&1 &
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 $gpu LABWC_UPDATE_ACTIVATION_ENV=0
exec dbus-run-session -- env ${START_LIBS:+LD_LIBRARY_PATH=$START_LIBS} labwc ${START_DEBUG:+-d} --config-dir /etc/xdg/rach2-xfce/labwc --session $R/ready > $R/x/labwc.log 2>&1
X
    cat > $R/ready <<X
#!/bin/sh
unset WLR_BACKENDS WLR_HEADLESS_OUTPUTS WLR_RENDER_DRM_DEVICE WLR_RENDERER LABWC_UPDATE_ACTIVATION_ENV
wlr-randr --output HEADLESS-1 --custom-mode 1366x768
dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP
printf start6858 | gnome-keyring-daemon --unlock --components=secrets > /dev/null 2>&1
cat /proc/self/environ > $R/x/env
exec sleep infinity
X
    chmod 755 $R $R/session $R/ready
    (
        echo 0 > $C/desk/cgroup.procs
        setsid unshare -n sh -c "ip link set lo up; echo \$\$ > $R/net; exec sleep infinity" > /dev/null 2>&1 < /dev/null &
        exec setsid runuser -u startbench -- env -i PATH=/run/current-system/sw/bin $R/session > /dev/null 2>&1 < /dev/null
    ) &
    i=0
    until [ -s $R/x/env ] && [ -s $R/net ]; do
        i=$((i + 1))
        [ $i -lt 300 ] || { tail -n 20 $R/x/labwc.log; exit 1; }
        sleep 0.1
    done
    sleep 1
    cp $R/x/env $R/env
    ;;
down)
    for g in run desk; do [ ! -d $C/$g ] || echo 1 > $C/$g/cgroup.kill; done
    sleep 1
    for m in gvfs doc; do umount -l $R/x/$m 2> /dev/null; done
    [ ! -d $C ] || rmdir $C/run $C/desk $C
    rm -rf $R
    ;;
*)
    sed -n 's/^# Usage: /usage: /p' "$0" >&2
    exit 2
    ;;
esac
