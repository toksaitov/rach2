#!/bin/sh
# shellcheck disable=SC2086 # no path or word list here has a space
# zoom.sh prep | meeting NAME: task 88-9c's reference of Zoom in its public
# test meeting on the Lenovo's Debian, Xfce on labwc on the panel.
#   prep     installs /srv/ref80/zoom/zoom_amd64-7.2.5.6661.deb, checked
#            against the pin, by apt, which resolves its Depends, and
#            PulseAudio, holding what screencast.sh holds; needs 88-9a's
#            session in /srv/ref80/screencast
#   meeting  as gfx, the screencast directory's session.sh with zoomrun.sh
#            as its run.sh, PulseAudio playing into a null sink whose
#            monitor is Zoom's microphone, and beside it as root zoomref.py's
#            meeting case, bounded at 15 minutes, into $OUT/zoom/NAME; once
#            Zoom joins, before its video, it waits up to 5 min for
#            $S80/zoom/go, or $S80/zoom/stop, which ends Zoom
# Run as root; output under $OUT/zoom. zoom.py, from tests/graphics, goes to
# /root/ref80 beside this script.
set -eu
. /root/ref80/lib.sh
O=$OUT/zoom
Z=$S80/zoom
DEB=$Z/zoom_amd64-7.2.5.6661.deb
SUM=5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444
HOLD="libgl1-mesa-dri libegl-mesa0 libgbm1 libglx-mesa0 mesa-vulkan-drivers
mesa-va-drivers mesa-libgallium libdrm2 libdrm-intel1 linux-image-6.12.115+deb13.1-amd64
chromium firefox-esr qemu-system-x86 libvirglrenderer1 weston cage xwayland
labwc pipewire wireplumber"
mkdir -p $O
case ${1:-} in
prep)
	[ "$(sha256sum < $DEB | cut -d' ' -f1)" = $SUM ] || { echo "zoom: $DEB: wrong SHA-256" >&2; exit 1; }
	A=/dev/shm/apt-zoom; mkdir -p $A/partial
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-before.txt
	apt-get update > $O/apt-update.log 2>&1
	held=""
	for p in $HOLD; do dpkg-query -W "$p" > /dev/null 2>&1 && held="$held $p"; done
	apt-mark hold $held > $O/hold.log
	# run2-no-sound-server pins every sound server to -1. Zoom speaks
	# PulseAudio's protocol, so this install alone lifts the pin for
	# trixie's PulseAudio, the version Rach2's GNU root has, and its user
	# units are masked, so that only zoomrun.sh starts it; snd_hda_intel
	# stays blacklisted on Debian's command line.
	P=/etc/apt/preferences.d/00-zoom
	printf 'Package: pulseaudio pulseaudio-utils libpulse* pulseaudio-module-*\nPin: release n=trixie\nPin-Priority: 500\n' > $P
	rc=0
	DEBIAN_FRONTEND=noninteractive apt-get install -y -o Dir::Cache::Archives=$A \
		--no-install-recommends $DEB pulseaudio pulseaudio-utils > $O/apt.log 2>&1 || rc=$?
	rm -f $P
	systemctl --global mask pulseaudio.socket pulseaudio.service > $O/mask.log 2>&1 || true
	apt-mark unhold $held >> $O/hold.log
	apt-get clean; rm -rf $A
	[ $rc -eq 0 ] || { tail -n 30 $O/apt.log; exit $rc; }
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-after.txt
	diff $O/packages-before.txt $O/packages-after.txt > $O/packages-diff.txt || true
	id gfx | grep -q '(video)' || usermod -aG video gfx
	say "zoom: packages added or changed: $(grep -c '^>' $O/packages-diff.txt); zoom $(cat /opt/zoom/version.txt); $(id gfx)"
	;;
meeting)
	n=$2
	d=$O/$n; rm -rf $d; mkdir -p $d; chown gfx:gfx $d
	echo 1 > /sys/class/backlight/intel_backlight/brightness
	B=$Z/bin; rm -rf $B $Z/go $Z/stop; mkdir -p $B
	cp $S80/screencast/src/session.sh $B/session.sh
	cp $R80/zoomrun.sh $B/run.sh
	cp $R80/zoom.py $R80/zoomref.py $B/
	cat > $B/probe.pa <<'PA'
load-module module-native-protocol-unix
load-module module-null-sink sink_name=probe sink_properties=device.description=Probe
load-module module-remap-source master=probe.monitor source_name=probe_mic source_properties=device.description=Probe_microphone
set-default-sink probe
set-default-source probe_mic
PA
	chmod -R a+rX $Z
	c=/home/gfx/.config
	install -d -o gfx -g gfx $c
	[ -e $c/zoomus.conf ] || { printf '[General]\nenableWaylandShare=true\nxwayland=false\n' > $c/zoomus.conf; chown gfx:gfx $c/zoomus.conf; }
	{
		uname -r
		for m in /sys/class/drm/card*-eDP-*/modes; do echo "$m: $(tr '\n' ' ' < $m)"; done
		dpkg-query -W zoom labwc xfce4-session pipewire wireplumber pulseaudio
		echo "zoom version: $(cat /opt/zoom/version.txt)"
		for v in /sys/class/video4linux/video*; do echo "$v: $(cat $v/name) index $(cat $v/index)"; done
		echo "zoomus.conf: $(tr '\n' ' ' < $c/zoomus.conf)"
		quiet_check
	} > $d/facts.txt 2>&1
	cat $d/facts.txt
	say "zoom: meeting $n"
	gfx sh $B/session.sh xfce $B $d > $d/transcript.txt 2>&1 &
	s=$!
	i=0
	until [ -e $d/ready ] || ! kill -0 $s 2> /dev/null || [ $i -ge 120 ]; do i=$((i + 1)); sleep 1; done
	rc=1
	[ -e $d/ready ] && { rc=0; timeout -k 10 900 python3 $B/zoomref.py $B/zoom.py $d > $d/probe.txt 2>&1 || rc=$?; }
	: > $d/done
	wait $s || true
	pkill -u gfx -f '^/opt/zoom/' || true
	pkill -u gfx -x pulseaudio || true
	cat $d/transcript.txt $d/probe.txt
	say "zoom: meeting $n: status $rc"
	;;
*) sed -n '2,16p' "$0" >&2; exit 2 ;;
esac
