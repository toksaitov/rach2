#!/bin/sh
#
# check.sh: prove nix/network/nm-import.nix in the reference of check.nix, run
# there as root: `sh nix/reference/run.sh ssh sh -s < check.sh`.
#
# It imports the made-up networks of check.nix twice, once with the GNU
# root's volume unmounted and once with it mounted where rach2-gnu mounts it,
# and judges the keyfiles, the joins of the four access points from them, the
# pin of rach2-uni's certificate, which must refuse another and last through
# a change that NetworkManager saves, a second run, a network removed in
# NetworkManager, and the logs, which must hold none of the secrets. It
# prints `ok` or `not ok` for each check and the count of failures last, and
# exits 1 when one failed.

made=/etc/rach2-nm-import-check
conn=/etc/NetworkManager/system-connections
certs=/etc/NetworkManager/certs
state=/var/lib/rach2-wifi
fails=0

ok()
{
    echo "ok - $*"
}

no()
{
    echo "not ok - $*"
    fails=$((fails + 1))
}

# file NAME: print the keyfile of connection NAME.
file()
{
    grep -lx "id=$1" "$conn"/* 2> /dev/null | head -n 1
}

# fresh: stop NetworkManager and start again from nothing imported, with
# this system's own file of check.nix.
fresh()
{
    systemctl stop NetworkManager.service
    umount /run/rach2-gnu 2> /dev/null
    rm -rf "$conn"/* "$certs" "$state"
    install -d -m 0700 "$state"
    install -m 0600 "$made/own.conf" "$state/wlan0.conf"
}

# result: print the import's last summary in this boot's journal.
result()
{
    journalctl -b -u rach2-wifi-import -o cat | grep 'nm-import: result:' | tail -n 1
}

# snapshot: print every file of the import with its size, time, mode, owner
# and contents' hash.
snapshot()
{
    find "$conn" "$certs" "$state" -exec stat -c '%n %s %Y %a %U' {} + | sort
    find "$conn" "$certs" "$state" -type f -exec sha256sum {} + | sort
}

# join NAME: bring connection NAME up, and print what wlan0 then has.
join()
{
    nmcli --wait 90 connection up "$1" > /dev/null 2>&1 || return 1
    nmcli -g GENERAL.CONNECTION,IP4.ADDRESS device show wlan0
}

# The made-up GNU root as /dev/disk0p3, a node of that name, as on Rach2, so
# that /proc/mounts names it so.
for d in /sys/block/vd*; do
    [ "$(cat "$d/size")" = 16384 ] && disk=$d
done
[ -b /dev/disk0p3 ] || mknod /dev/disk0p3 b $(tr : ' ' < "$disk/dev")

for round in unmounted mounted; do
    fresh
    if [ $round = mounted ]; then
        install -d -m 0755 /run/rach2-gnu
        mount -t ext2 -o ro,nosuid,nodev /dev/disk0p3 /run/rach2-gnu
    fi
    systemctl start NetworkManager.service
    got=$(result)
    case $got in
        *"result: 4 imported, 0 imported before, 1 not imported") ok "$round: $got" ;;
        *) no "$round: the import said: $got" ;;
    esac
    if grep -q ' /run/rach2-wifi-import/gnu ' /proc/mounts; then
        no "$round: the import left the GNU root mounted"
    else
        ok "$round: the import left no mount of its own"
    fi
    if [ $round = mounted ]; then
        if grep -q '^/dev/disk0p3 /run/rach2-gnu ' /proc/mounts; then
            ok "$round: rach2-gnu's mount stays"
        else
            no "$round: rach2-gnu's mount is gone"
        fi
    fi
done
journalctl -b -u rach2-wifi-import -o cat | grep 'not imported:' | tail -n 1

# The keyfiles, as NetworkManager loaded them.
names=$(nmcli -g NAME,TYPE connection show | sort | tr '\n' ' ')
case $names in
    *"rach2-cafe:802-11-wireless rach2-net:802-11-wireless rach2-ttls:802-11-wireless rach2-uni:802-11-wireless "*)
        ok "loaded: $names" ;;
    *) no "loaded: $names" ;;
esac
for name in rach2-cafe rach2-net rach2-ttls rach2-uni; do
    f=$(file $name)
    modes=$(stat -c '%a %U %G' "$f" 2> /dev/null)
    if [ "$modes" = "600 root root" ]; then
        ok "$name: ${f##*/}, $modes"
    else
        no "$name: ${f:-no keyfile}, ${modes:-no modes}"
    fi
done
pin=$(cat $made/uni.pin)
got=$(sed -n 's/^ca-cert=//p' "$(file rach2-uni)")
if [ "$got" = "file://hash://server/sha256/$pin" ]; then
    ok "rach2-uni: ca-cert is the pin of the server's certificate"
else
    no "rach2-uni: ca-cert is $got"
fi
ca=$(nmcli -g 802-1x.ca-cert connection show rach2-ttls)
ca=${ca#file://}
if [ -f "$ca" ] && cmp -s "$ca" $made/ca.pem && [ "$(stat -c '%a %U' "$ca")" = "644 root" ]; then
    ok "rach2-ttls: ca-cert $ca, the test CA, 644 root"
else
    no "rach2-ttls: ca-cert ${ca:-none}"
fi
for name in rach2-net rach2-cafe; do
    if [ -z "$(sed -n '/^\[802-1x\]/p' "$(file $name)")" ]; then
        ok "$name: no 802-1x"
    else
        no "$name: an 802-1x section"
    fi
done

# The joins from the imported keyfiles, each with an address of its access
# point's DHCP.
nmcli device wifi rescan > /dev/null 2>&1
sleep 5
for name in rach2-net rach2-cafe rach2-uni rach2-ttls; do
    if got=$(join $name); then
        case $got in
            "$name"*192.168.7*) ok "$name: joined: $(echo $got)" ;;
            *) no "$name: joined, but wlan0 has $(echo $got)" ;;
        esac
    else
        no "$name: not joined"
    fi
done

# The pin is checked: the same keyfile with another certificate's pin fails.
f=$(file rach2-uni)
cp -p "$f" /run/check-uni
sed -i "s|^ca-cert=.*|ca-cert=file://hash://server/sha256/$(printf '%064d' 0)|" "$f"
nmcli connection reload
since=$(date '+%Y-%m-%d %H:%M:%S')
if join rach2-uni > /dev/null; then
    no "rach2-uni: joined with a pin of another certificate"
else
    why=$(journalctl --since "$since" -o cat | grep -m 1 -o 'CTRL-EVENT-EAP-TLS-CERT-ERROR.*reason=[0-9]*\|Server certificate mismatch\|certificate mismatch')
    ok "rach2-uni: refused with a pin of another certificate: ${why:-no reason in the journal}"
fi
cp -p /run/check-uni "$f"
rm -f /run/check-uni
nmcli connection reload

# A change that NetworkManager saves to the keyfile keeps the pin.
nmcli connection modify rach2-uni connection.autoconnect-priority 7
got=$(sed -n 's/^ca-cert=//p' "$f")
if [ "$got" = "file://hash://server/sha256/$pin" ] && join rach2-uni > /dev/null; then
    ok "rach2-uni: a change saved by NetworkManager keeps the pin, and it joins"
else
    no "rach2-uni: after a change saved by NetworkManager, ca-cert is $got"
fi

# A second run changes nothing.
snapshot > /run/check-before
systemctl restart rach2-wifi-import.service
snapshot > /run/check-after
got=$(result)
if cmp -s /run/check-before /run/check-after; then
    ok "second run: nothing changed in $(wc -l < /run/check-after) lines; $got"
else
    no "second run: changed: $(diff /run/check-before /run/check-after | head -n 4)"
fi
rm -f /run/check-before /run/check-after

# A network removed in NetworkManager does not come back.
nmcli connection delete rach2-cafe > /dev/null
systemctl restart rach2-wifi-import.service
systemctl restart NetworkManager.service
sleep 3
if nmcli -g NAME connection show | grep -qx rach2-cafe || [ -n "$(file rach2-cafe)" ]; then
    no "removed: rach2-cafe came back"
else
    ok "removed: rach2-cafe stays removed; $(result)"
fi

# No secret in the logs or in scratch, but for the GNU root's own file in
# rach2-gnu's mount of it.
umount /run/rach2-gnu
leaks=0
for secret in rach2-net-psk made-up-secret ttls-made-up rach2wep13key; do
    if journalctl -b -o cat | grep -qF "$secret"; then
        no "the journal holds a secret: $secret"
        leaks=$((leaks + 1))
    fi
    if grep -rlF "$secret" /var/log /run /tmp 2> /dev/null | grep -v '^/run/current-system' | head -n 1 | grep -q .; then
        no "a file of /var/log, /run or /tmp holds a secret: $secret"
        leaks=$((leaks + 1))
    fi
done
[ "$leaks" -eq 0 ] && ok "quiet: no secret in the journal, /var/log, /run or /tmp"

echo "check: $fails failed"
[ "$fails" -eq 0 ]
