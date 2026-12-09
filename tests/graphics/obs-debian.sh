#!/bin/sh
# obs-debian.sh: record the screen with OBS Studio in the Debian guest, as the
# obs suite's Xfce case does on Rach2, for the suite's reference on Linux.
#
#   obs-debian.sh [-b BOOTS] [-n RUNS] [-w SECONDS] [-p DEB] OUT
#
# Boots the graphics tests' Debian 13 guest BOOTS times (6), one boot after
# another, each as the case's machine: the virgl-llvmpipe profile with HD
# Audio, 4 processors and 4 GiB. Each boot installs from the guest's
# snapshot, for that boot alone, Xfce on labwc, PipeWire with its PulseAudio
# server, OBS Studio 30.2.3 with the two packages Rach2's apps layer adds to
# it, and the pattern client's headers, and puts Rach2's rebuild of
# portal-wlr, DEB, in place of Debian's. Then, RUNS times (1), it empties the
# guest's page cache and Mesa's shader cache, the directory guest-env.sh
# names in MESA_SHADER_CACHE_DIR, starts a session of its own
# with screencast/session.sh, starts PipeWire's PulseAudio server in it and
# runs `obs.py here SECONDS` there: OBS started by the probe, set up through
# its WebSocket server, SECONDS (0) recorded and removed first, so that by
# default the recording kept is the first of OBS's session, and 10 s
# recorded with the pattern and the tone. A boot's first run is the case's
# own: the first OBS of a fresh boot, as each case on Rach2 is; a later run
# of the same boot finds QEMU and the guest warm, and its first conversions
# and readbacks are shorter. The host judges each recording with `obs.py
# judge` at the case's thresholds. OUT gets boot-B/ for each boot, with the
# guest's record and run-N/ for each run, which holds the probe's output,
# OBS's log with its profiler, the recording and the judge's output; the
# status is 0 when every run's rows and judge held.
#
# DEB is xdg-desktop-portal-wlr_0.7.1-2+rach2.1_amd64.deb, by default the
# one `make ARCH=x86_64 gnu-portal-wlr` made in this tree, or else the one in
# vendor/gnu/downloads/; it must have the SHA-256 that
# vendor/gnu/portal-wlr/debs.sha256 pins. QEMU's accelerator is chosen as
# qemu_devices.sh says; the case runs under KVM, RACH2_QEMU_ACCEL=kvm.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../.." && pwd)
# shellcheck source=screencast/deps.sh
. "$here/screencast/deps.sh"

die()
{
    echo "obs-debian: $*" >&2
    exit 1
}

boots=6 runs=1 warmup=0 deb=''
while getopts b:n:w:p: o; do
    case $o in
        b) boots=$OPTARG ;;
        n) runs=$OPTARG ;;
        w) warmup=$OPTARG ;;
        p) deb=$OPTARG ;;
        *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || { echo "usage: obs-debian.sh [-b BOOTS] [-n RUNS] [-w SECONDS] [-p DEB] OUT" >&2; exit 2; }
out=$1

name=xdg-desktop-portal-wlr_0.7.1-2+rach2.1_amd64.deb
if [ -z "$deb" ]; then
    for deb in "$tree/build/x86_64/vendor/gnu/work/portal-wlr/debs/$name" "$tree/vendor/gnu/downloads/$name"; do
        [ ! -f "$deb" ] || break
    done
fi
[ -f "$deb" ] || die "no $name; run make ARCH=x86_64 gnu-portal-wlr or give -p"
want=$(awk -v n="$name" '$2 == n { print $1 }' "$tree/vendor/gnu/portal-wlr/debs.sha256")
got=$(sha256sum < "$deb" | awk '{ print $1 }')
[ "$got" = "$want" ] || die "$deb: sha256 $got, debs.sha256 has $want"

work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "${TMPDIR:-$tree/build/tmp}" "$out"
work=$(mktemp -d "${TMPDIR:-$tree/build/tmp}/rach2-obs-debian.XXXXXX")
cp "$deb" "$work/portal-wlr.deb"

# The session's run.sh, which session.sh, beside it in the guest's /tmp,
# runs in the session with the warm-up, BIN and OUT.
cat > "$work/run.sh" << 'EOF'
warmup=$1 out=$3
pipewire-pulse > "$out/pipewire-pulse.log" 2>&1 &
pulse=$!
n=100
until [ -S "$XDG_RUNTIME_DIR/pulse/native" ] || [ "$n" -eq 0 ]; do
    n=$((n - 1))
    sleep 0.1
done
mkdir -p /tmp/obs-probe/screencast
cp /tmp/pattern.c /tmp/pattern.h /tmp/obs-probe/screencast/
st=0
python3 /tmp/obs.py here "$warmup" > "$out/probe.log" 2>&1 || st=$?
cp /tmp/obs-probe/obs.log /tmp/obs-probe/obs.out /tmp/obs-probe/pattern.log \
    /tmp/obs-probe/recording.mkv "$out/" 2>/dev/null || true
kill "$pulse" 2>/dev/null || true
wait "$pulse" 2>/dev/null || true
exit "$st"
EOF

desktops='labwc xfce4-session xfce4-panel xfdesktop4 xfce4-settings xfconf thunar
xfce4-terminal xfce4-whiskermenu-plugin xfce4-notifyd seatd pipewire pipewire-pulse
wireplumber pulseaudio-utils xdg-desktop-portal xdg-desktop-portal-wlr
xdg-desktop-portal-gtk dbus-bin obs-studio=30.2.3+dfsg-3 obs-plugins=30.2.3+dfsg-3
qt6-svg-plugins qt6-gtk-platformtheme'
desktops=$(printf '%s' "$desktops" | tr '\n' ' ')
guest="sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y --no-install-recommends install $SCREENCAST_DEPS $desktops > /tmp/obs-deps.log 2>&1 &&
     sudo dpkg -i /tmp/portal-wlr.deb >> /tmp/obs-deps.log 2>&1 ||
     { tail -n 40 /tmp/obs-deps.log; exit 1; };
     mkdir -p /tmp/out;
     dpkg-query -W labwc pipewire wireplumber xdg-desktop-portal xdg-desktop-portal-wlr obs-studio > /tmp/out/packages;
     for i in \$(seq 1 $runs); do
         sudo sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches';
         if [ -n \"\${MESA_SHADER_CACHE_DIR:-}\" ]; then rm -rf \"\$MESA_SHADER_CACHE_DIR\"/*;
         else rm -rf \$HOME/.cache/mesa_shader_cache*; fi;
         rm -rf /tmp/obs-probe /tmp/obs-rec;
         echo \"obs-debian: run \$i\";
         s=0; sh /tmp/session.sh xfce /tmp /tmp/out/run-\$i $warmup || s=\$?;
         echo \$s > /tmp/out/run-\$i/status;
         grep -h '^obs: \\(result\\|failed\\): ' /tmp/out/run-\$i/probe.log || true;
     done;
     tar -C /tmp -cf /tmp/obs-debian.tar out; exit 0"
sh "$here/debian-ref/debian-ref.sh" prepare -n
st=0
b=1
while [ "$b" -le "$boots" ]; do
    dir=$out/boot-$b
    mkdir -p "$dir"
    echo "obs-debian: boot $b"
    s=0
    sh "$here/debian-ref/debian-ref.sh" run -p virgl-llvmpipe -a -c 4 -m 4096 -r "$dir/record" \
        -i "$here/obs.py" -i "$here/screencast/pattern.c" -i "$here/screencast/pattern.h" \
        -i "$here/screencast/session.sh" -i "$work/run.sh" -i "$work/portal-wlr.deb" \
        -o "$dir/obs-debian.tar" "$guest" || s=$?
    if [ "$s" -ne 0 ]; then
        echo "obs-debian: boot $b: failed: the guest's command, status $s"
        st=1
    else
        tar -xf "$dir/obs-debian.tar" -C "$dir" --strip-components=1
        rm -f "$dir/obs-debian.tar"
    fi
    b=$((b + 1))
done
b=1
while [ "$b" -le "$boots" ]; do
    i=1
    while [ "$i" -le "$runs" ]; do
        dir=$out/boot-$b/run-$i
        if [ "$(cat "$dir/status" 2>/dev/null)" != 0 ] || [ ! -f "$dir/recording.mkv" ]; then
            echo "obs-debian: boot $b run $i: failed: the guest's rows, status $(cat "$dir/status" 2>/dev/null || echo none)"
            st=1
        elif python3 "$here/obs.py" judge "$dir/recording.mkv" 1280 800 272 270 > "$dir/judge.log" 2>&1; then
            echo "obs-debian: boot $b run $i: result: $(grep '^obs: result: steps: ' "$dir/judge.log" | sed 's/^obs: result: //')"
        else
            echo "obs-debian: boot $b run $i: failed: $(grep '^obs: failed: ' "$dir/judge.log" | sed 's/^obs: failed: //' | tr '\n' ';')"
            st=1
        fi
        i=$((i + 1))
    done
    b=$((b + 1))
done
exit "$st"
