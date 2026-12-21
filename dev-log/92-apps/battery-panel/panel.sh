#!/bin/sh
#
# panel.sh: print the panels' plugins as the xfconf of the account desktop
# has them, the notes beside them and the commands of their launchers. Run as
# root in the reference, from /tmp/shared.

# q ARG...: run xfconf-query on the panel's channel on the account's bus.
q()
{
    su desktop -c "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1001/bus xfconf-query -c xfce4-panel $*"
}

q -l -v | grep -E "plugin-ids|^/plugins/plugin-[0-9]+ |^/plugins/plugin-[0-9]+/items"
ls /home/desktop/.config/xfce4/panel/
for d in /home/desktop/.config/xfce4/panel/launcher-*; do
    grep -H '^Exec=' "$d"/*.desktop
done
