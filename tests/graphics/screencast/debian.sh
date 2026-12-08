#!/bin/sh
# Run the ScreenCast check in the Debian guest, in Xfce on labwc and in Sway.
#
#   debian.sh OUT
#
# Boots the graphics tests' Debian 13 guest on the virgl profile with 8
# processors and 8 GiB, installs from its snapshot, for that boot alone, the
# headers cc.sh needs and the two desktops' packages, compiles the client and
# the consumer there, and runs session.sh for each desktop twice: the client
# in a window and full screen. It prints the transcript, keeps every log in
# OUT/screencast-debian.tar and exits 0 when all four runs passed.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/deps.sh"
out=$1
desktops='labwc xfce4-session xfce4-panel xfdesktop4 xfce4-settings xfconf thunar
xfce4-terminal xfce4-whiskermenu-plugin xfce4-notifyd sway swaybg foot seatd
pipewire wireplumber xdg-desktop-portal xdg-desktop-portal-wlr
xdg-desktop-portal-gtk dbus-bin'
desktops=$(printf '%s' "$desktops" | tr '\n' ' ')
mkdir -p "$out"
sh "$here/../debian-ref/debian-ref.sh" prepare -n
sh "$here/../debian-ref/debian-ref.sh" run -p virgl -c 8 -m 8192 \
    -i "$here/pattern.c" -i "$here/consumer.c" -i "$here/pattern.h" \
    -i "$here/cc.sh" -i "$here/run.sh" -i "$here/session.sh" \
    -o "$out/screencast-debian.tar" \
    "sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y --no-install-recommends install $SCREENCAST_DEPS $desktops > /tmp/screencast-deps.log 2>&1 ||
     { tail -n 40 /tmp/screencast-deps.log; exit 1; };
     mkdir -p /tmp/src /tmp/out && mv /tmp/pattern.c /tmp/consumer.c /tmp/pattern.h /tmp/cc.sh /tmp/run.sh /tmp/session.sh /tmp/src/ &&
     sh /tmp/src/cc.sh /tmp/src /tmp/bin || exit 1;
     id; dpkg-query -W labwc sway pipewire wireplumber xdg-desktop-portal xdg-desktop-portal-wlr;
     st=0;
     for d in xfce sway; do
         for mode in window full; do
             f=; [ \$mode = full ] && f=-f;
             echo \"screencast: run \$d \$mode\";
             sh /tmp/src/session.sh \$d /tmp/bin /tmp/out/\$d-\$mode -t 300 \$f || { st=1; echo \"screencast: run \$d \$mode failed\"; };
         done;
     done;
     echo \$st > /tmp/out/status;
     tar -C /tmp -cf /tmp/screencast-debian.tar out; exit 0"
st=$(tar -xOf "$out/screencast-debian.tar" out/status)
echo "screencast: debian: status $st"
exit "$st"
