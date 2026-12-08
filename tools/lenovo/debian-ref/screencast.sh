#!/bin/sh
# shellcheck disable=SC2086 # no path or word list here has a space
# screencast.sh prep | run NAME [RUN_OPTION...]: task 88-9a's ScreenCast
# reference on the Lenovo's Debian, Xfce on labwc on the panel.
#   prep   installs the Xfce session, PipeWire, the portal and the headers of
#          tests/graphics/screencast/deps.sh, with Mesa, the kernel and the
#          browsers held as setup.sh holds them, and compiles the pattern
#          client and the consumer from /srv/ref80/screencast/src, where
#          gfx can read them, into /srv/ref80/screencast/bin
#   run    as gfx, session.sh xfce with RUN_OPTIONs (run.sh's: -f, -n, -t),
#          into $OUT/screencast/NAME, with the panel's modes and the
#          packages' versions beside it
# Run as root; output under $OUT/screencast.
set -eu
. /root/ref80/lib.sh
O=$OUT/screencast
SRC=$S80/screencast/src
BIN=$S80/screencast/bin
HOLD="libgl1-mesa-dri libegl-mesa0 libgbm1 libglx-mesa0 mesa-vulkan-drivers
mesa-va-drivers mesa-libgallium libdrm2 libdrm-intel1 linux-image-6.12.115+deb13.1-amd64
chromium firefox-esr qemu-system-x86 libvirglrenderer1 weston cage xwayland"
# debian.sh's Xfce half, as 88-6c ran it in the Debian guest.
PKGS="labwc xfce4-session xfce4-panel xfdesktop4 xfce4-settings xfconf thunar
xfce4-terminal xfce4-whiskermenu-plugin xfce4-notifyd seatd pipewire wireplumber
xdg-desktop-portal xdg-desktop-portal-wlr xdg-desktop-portal-gtk dbus-bin"
mkdir -p $O
case ${1:-} in
prep)
	. $SRC/deps.sh
	A=/dev/shm/apt-screencast; mkdir -p $A/partial
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-before.txt
	apt-get update > $O/apt-update.log 2>&1
	held=""
	for p in $HOLD; do dpkg-query -W "$p" > /dev/null 2>&1 && held="$held $p"; done
	apt-mark hold $held > $O/hold.log
	# run2-no-sound-server pins every sound server to -1. PipeWire carries
	# the screen here, so this install alone lifts the pin for trixie's
	# PipeWire and WirePlumber, the versions Rach2's GNU root has, and their
	# user units are masked, so that only session.sh starts them;
	# snd_hda_intel stays blacklisted on Debian's command line.
	P=/etc/apt/preferences.d/00-screencast
	printf 'Package: pipewire pipewire-bin libpipewire* libspa-0.2-modules wireplumber libwireplumber*\nPin: release n=trixie\nPin-Priority: 500\n' > $P
	rc=0
	DEBIAN_FRONTEND=noninteractive apt-get install -y -o Dir::Cache::Archives=$A \
		--no-install-recommends $PKGS $SCREENCAST_DEPS > $O/apt.log 2>&1 || rc=$?
	rm -f $P
	systemctl --global mask pipewire.socket pipewire.service wireplumber.service \
		pipewire-pulse.socket pipewire-pulse.service > $O/mask.log 2>&1 || true
	apt-mark unhold $held >> $O/hold.log
	apt-get clean; rm -rf $A
	[ $rc -eq 0 ] || { tail -n 30 $O/apt.log; exit $rc; }
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-after.txt
	diff $O/packages-before.txt $O/packages-after.txt > $O/packages-diff.txt || true
	say "screencast: packages added or changed: $(grep -c '^>' $O/packages-diff.txt)"
	rm -rf $BIN; mkdir -p $BIN
	sh $SRC/cc.sh $SRC $BIN
	chmod -R a+rX $S80/screencast
	say "screencast: built: $(cd $BIN && echo *)"
	;;
run)
	shift; n=$1; shift
	d=$O/$n; rm -rf $d; mkdir -p $d; chown gfx:gfx $d
	echo 1 > /sys/class/backlight/intel_backlight/brightness
	{
		uname -r
		for m in /sys/class/drm/card*-eDP-*/modes; do echo "$m: $(tr '\n' ' ' < $m)"; done
		dpkg-query -W labwc xfce4-session pipewire wireplumber xdg-desktop-portal \
			xdg-desktop-portal-wlr libgbm1 mesa-libgallium libdrm2
		quiet_check
	} > $d/facts.txt 2>&1
	cat $d/facts.txt
	say "screencast: run $n: $*"
	rc=0
	gfx sh $SRC/session.sh xfce $BIN $d "$@" > $d/transcript.txt 2>&1 || rc=$?
	cat $d/transcript.txt
	say "screencast: run $n: status $rc"
	;;
*) sed -n '2,12p' "$0" >&2; exit 2 ;;
esac
