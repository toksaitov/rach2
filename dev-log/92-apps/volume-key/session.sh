#!/usr/bin/env bash
# session.sh PRESSES: the session that lenovo.sh starts, as its account.
#
# It starts PipeWire as the system configures it, with the card as its sink,
# and labwc with the system's own bindings on a headless output, drawn by the
# machine's GPU. Each pass plays silence by `tone` with a buffer of 1024
# frames and prints the player's underruns, the sink's changes and PipeWire's error counts: `base`
# with no key, `key` with PRESSES presses a second apart by a virtual keyboard,
# `busy` with no key beside a busy loop for each processor, `loaded` the keys
# beside those loops, and `watched` the
# keys once more with no tone, for the figures that lenovo.sh reads meanwhile.
if [ -z "${VOLUME_BUS:-}" ]; then
    . /etc/set-environment
    export HOME=$RUNTIME_DIRECTORY XDG_RUNTIME_DIR=$RUNTIME_DIRECTORY VOLUME_BUS=1
    unset DISPLAY WAYLAND_DISPLAY
    cd "$HOME" || exit 1
    exec dbus-run-session -- bash "$0" "$@"
fi
presses=$1
dir=/run/volume-key
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_HEADLESS_OUTPUTS=1
[ ! -w /dev/dri/renderD128 ] || export WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128
trap 'kill $(jobs -p) 2> /dev/null' EXIT

pipewire > pipewire.log 2>&1 &
sleep 1
wireplumber > wireplumber.log 2>&1 &
pipewire-pulse > pulse.log 2>&1 &
for _ in $(seq 20); do
    [ "$(pactl get-default-sink 2> /dev/null)" = rach2-output ] && break
    sleep 0.5
done
[ "$(pactl get-default-sink)" = rach2-output ] || { echo "no sink: $(cat pipewire.log)"; exit 1; }
sleep 1
pactl set-sink-volume @DEFAULT_SINK@ 50%
pactl subscribe > events 2> /dev/null &
labwc --config-dir /etc/xdg/rach2-xfce/labwc > labwc.log 2>&1 &
labwc=$!
for _ in $(seq 40); do
    WAYLAND_DISPLAY=$(cd "$XDG_RUNTIME_DIR" && ls -d wayland-[0-9] 2> /dev/null | head -n 1)
    [ -z "$WAYLAND_DISPLAY" ] || break
    sleep 0.25
done
export WAYLAND_DISPLAY
[ -n "$WAYLAND_DISPLAY" ] || { echo "no labwc: $(tail -n 3 labwc.log)"; exit 1; }
sleep 2
echo "labwc $labwc: $(grep -E 'RssAnon|RssFile|RssShmem' /proc/$labwc/status | tr -s '\t\n ' ' ')"

# The keys in one connection, so that no new keyboard comes with each.
press()
{
    local args=() i
    for i in $(seq "$presses"); do
        if [ $((i % 2)) = 1 ]; then args+=(-k XF86AudioRaiseVolume); else args+=(-k XF86AudioLowerVolume); fi
        args+=(-s 1000)
    done
    $dir/wtype "${args[@]}"
}

changes() { grep -c "'change' on sink " events; }

pass()
{
    echo "pass $1 at $(cut -d' ' -f1 /proc/uptime), volume $(pactl get-sink-volume @DEFAULT_SINK@ | grep -o '[0-9]*%' | head -n 1)"
    $dir/tone 1024 $((presses + 4)) 0 &
    local tone=$! before=$(changes)
    (sleep 1; exec pw-top -b -n $((presses + 2)) > top) &
    local top=$!
    sleep 2
    if [ "$1" = base ] || [ "$1" = busy ]; then sleep "$presses"; else press; fi
    echo "changes $(($(changes) - before))"
    wait $tone $top
    awk '/rach2-output$/ || /tone$/ {e[$NF] = $9} END {for (k in e) print "errors " k " " e[k]}' top
    grep '^service' /proc/audio
}

pass base
pass key
for _ in $(seq "$(nproc)"); do (while :; do :; done) & hogs+=($!); done
pass busy
pass loaded
kill "${hogs[@]}"
echo "pass watched at $(cut -d' ' -f1 /proc/uptime)"
sleep 1.5
before=$(changes)
press
echo "changes $(($(changes) - before))"
echo end
