#!/bin/sh
#
# first-start.sh: check Wi-Fi at the installed system's first start, as root:
# the radio and its driver, the join, the cable's route and the Wi-Fi
# window's helper.
#
# Usage: sh first-start.sh
#
# It prints one line for each check, `ok - CHECK: detail` or
# `not ok - CHECK: why`, and exits 0 even when a check fails: a failure is
# reported and changes nothing. It prints no network's name, no passphrase
# and no address: it reads no passphrase, and its last check withholds any
# line that would name a network wpa_supplicant knows or sees, or hold an
# address. A machine without a radio gets `not ok - radio` and a line for
# each other check.
#
# The window asks the helper for the list as the account at the screen, which
# the helper serves only from the active, local session on seat0. Over SSH
# there is none, so this script asks as root, which the helper serves too,
# and then asks as an ordinary account from its own session, which the helper
# must refuse. Neither the helper nor its policy is changed.
#
# RACH2_WIFI_WAIT, 90 by default, is the seconds it waits for the join and
# the address, and RACH2_WIFI_CABLE, eth0 by default, names the cable's card.

wait=${RACH2_WIFI_WAIT:-90}
cable=${RACH2_WIFI_CABLE:-eth0}
ctrl=/run/wpa_supplicant
gnu=/run/rach2-wifi/gnu/etc/wpa_supplicant/wlan0.conf
own=/var/lib/rach2-wifi/wlan0.conf

umask 077
tmp=$(mktemp -d /run/rach2-wifi-check.XXXXXX) || {
    echo "not ok - check: no scratch directory in /run"
    exit 0
}
trap 'rm -rf "$tmp"' EXIT
trap 'exit 0' HUP INT TERM
out=$tmp/out

# say LINE: keep LINE for the report, which the last check filters.
say()
{
    printf '%s\n' "$1" >> "$out"
}

# ask SECONDS METHOD: call METHOD of the window's helper, waiting up to
# SECONDS, and print busctl's answer and its errors.
ask()
{
    busctl --system --timeout="$1" call \
        org.rach2.Desktop /org/rach2/Desktop org.rach2.Desktop.Wifi "$2" 2>&1
}

# wpa COMMAND: ask wlan0's wpa_supplicant, and print its answer.
wpa()
{
    wpa_cli -p "$ctrl" -i wlan0 "$@" 2> /dev/null
}

# field NAME: print field NAME of the wpa_supplicant status in $status.
field()
{
    printf '%s\n' "$status" | sed -n "s/^$1=//p"
}

# networks FILE: print how many networks FILE names, 0 when it is unreadable.
networks()
{
    if [ -r "$1" ]; then
        grep -c '^[[:space:]]*network=' "$1"
    else
        echo 0
    fi
}

# addresses: print how many global IPv4 addresses wlan0 has.
addresses()
{
    ip -4 -o addr show dev wlan0 scope global 2> /dev/null | grep -c ' inet '
}

# The radio and its driver.
radio=no
if [ ! -e /sys/class/net/wlan0 ]; then
    say "not ok - radio: this machine has no wlan0"
else
    radio=yes
    driver=$(readlink /sys/class/net/wlan0/device/driver 2> /dev/null)
    driver=${driver##*/}
    flags=$(cat /sys/class/net/wlan0/flags 2> /dev/null)
    if [ -z "$driver" ]; then
        say "not ok - radio: wlan0 has no driver"
    elif [ -z "$flags" ] || [ $((flags & 1)) -eq 0 ]; then
        say "not ok - radio: wlan0 ($driver) is down"
    else
        say "ok - radio: wlan0, driver $driver, up"
    fi
fi

# The join of a known network and its address, which may take a while at the
# first start.
if [ $radio = no ]; then
    say "not ok - joined: no radio"
elif [ "$(wpa ping)" != PONG ]; then
    say "not ok - joined: wpa_supplicant does not answer on wlan0; rach2-wifi is $(systemctl is-active rach2-wifi 2> /dev/null)"
else
    waited=0
    while :; do
        status=$(wpa status)
        state=$(field wpa_state)
        id=$(field id)
        have=$(addresses)
        [ "$state" = COMPLETED ] && [ -n "$id" ] && [ "$have" -gt 0 ] && break
        [ "$waited" -ge "$wait" ] && break
        sleep 3
        waited=$((waited + 3))
    done
    # wpa_supplicant numbers its own file's networks first, then the GNU
    # root's, which it reads second (-I).
    k=$(networks "$own")
    m=$(networks "$gnu")
    if [ "$k" -gt 0 ] && [ "$id" -lt "$k" ] 2> /dev/null; then
        from="this system's file"
    elif [ -n "$id" ] && [ "$id" -lt $((k + m)) ] 2> /dev/null; then
        from="the GNU root's file"
    else
        from="a network added since the start"
    fi
    known="$m known from the GNU root's file, $k from this system's"
    if [ ! -r "$gnu" ]; then
        known="$known; the GNU root's file is not readable"
    fi
    if [ "$state" != COMPLETED ] || [ -z "$id" ]; then
        say "not ok - joined: no network joined after ${waited}s (state $state; $known)"
    elif [ "$have" -eq 0 ]; then
        say "not ok - joined: a network of $from is joined, but wlan0 has no address after ${waited}s"
    else
        say "ok - joined: a network of $from by itself ($known), with an address"
    fi
fi

# The cable's default route comes first: the lowest metric among the default
# routes of /proc/net/route, whose Destination and Mask are both 0.
route=$(awk -v cable="$cable" '
    NR > 1 && $2 == "00000000" && $8 == "00000000" {
        if (best == "" || $7 + 0 < bestm) { best = $1; bestm = $7 + 0 }
        if ($1 == cable && (cm == "" || $7 + 0 < cm)) cm = $7 + 0
        if ($1 == "wlan0" && (wm == "" || $7 + 0 < wm)) wm = $7 + 0
    }
    END {
        w = wm == "" ? "wlan0 has no default route" : "wlan0 metric " wm
        if (best == "")
            print "not ok - cable: there is no default route"
        else if (cm == "")
            print "not ok - cable: " cable " has no default route; " w
        else if (best != cable)
            print "not ok - cable: " best " metric " bestm " comes before " cable " metric " cm
        else
            print "ok - cable: " cable " metric " cm " is first; " w
    }' /proc/net/route 2> /dev/null)
say "${route:-not ok - cable: /proc/net/route is not readable}"

# The window's list, as its helper gives it: Scan answers whether wifi(1)
# succeeded and what it printed, a heading and a line for each network, each
# with its signal in dBm. busctl writes the text as one quoted line.
answer=$(ask 90 Scan)
none=
[ $radio = yes ] || none="no radio; "
case $answer in
"bs true "*)
    n=$(printf '%s' "$answer" | grep -o ' dBm ' | wc -l)
    if [ "$n" -gt 0 ]; then
        say "ok - list: the helper gave root the window's list, $n networks"
    else
        say "not ok - list: the helper answered, with no network in range"
    fi
    ;;
"bs false "*)
    say "not ok - list: ${none}the helper answered that wifi failed: $(printf '%s' "$answer" | sed 's/^bs false "//; s/"$//; s/\\n/; /g')"
    ;;
*)
    say "not ok - list: ${none}the helper did not answer: $(printf '%s' "$answer" | head -n 1)"
    ;;
esac

# The helper still refuses an account outside the screen: the tree's ordinary
# account test asks from this script's own session, which has no seat. It is
# named, since number 1000 belongs to the machine's owner, who may have none.
user=test
if ! getent passwd "$user" > /dev/null; then
    say "not ok - refusal: there is no account $user to ask as"
else
    # dbus-send, since busctl shows every AccessDenied as "Access denied" and
    # so hides whether the bus or the helper refused.
    answer=$(setpriv --reuid="$user" --regid="$(id -g "$user")" --clear-groups \
        dbus-send --system --print-reply --reply-timeout=30000 \
        --dest=org.rach2.Desktop /org/rach2/Desktop org.rach2.Desktop.Wifi.Status 2>&1)
    case $answer in
    *"not at the screen"*) say "ok - refusal: the helper refused $user outside the screen" ;;
    *"method return"*) say "not ok - refusal: the helper served $user outside the screen" ;;
    *) say "not ok - refusal: the helper did not answer $user: $(printf '%s' "$answer" | head -n 1)" ;;
    esac
fi

# No line names a network or holds an address. The names are those of the
# networks wpa_supplicant knows and of those its last scan saw; they stay in
# this script's directory in /run, which it removes.
: > "$tmp/names"
if [ $radio = yes ]; then
    wpa list_networks | awk -F '\t' 'NR > 1 && $2 != "" { print $2 }' >> "$tmp/names"
    wpa scan_results | awk -F '\t' 'NR > 1 && $5 != "" { print $5 }' >> "$tmp/names"
fi
held=0
while IFS= read -r line; do
    if { [ -s "$tmp/names" ] && printf '%s\n' "$line" | grep -qF -f "$tmp/names"; } ||
        printf '%s\n' "$line" |
        grep -qiE '[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+|([0-9a-f]{1,4}:){2,}[0-9a-f]{1,4}|::[0-9a-f]'; then
        line="${line%%:*}: withheld, since it named a network or held an address"
        case $line in
        "ok - "*) line="not ${line}" ;;
        esac
        held=$((held + 1))
    fi
    printf '%s\n' "$line"
done < "$out"
if [ "$held" -eq 0 ]; then
    echo "ok - quiet: no network name, passphrase or address printed"
else
    echo "not ok - quiet: $held lines withheld"
fi
exit 0
