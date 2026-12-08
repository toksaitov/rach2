#!/bin/sh
# shellcheck disable=SC2086,SC2046 # no path or word list here has a space
# obs.sh prep | va NAME | nonfree | rec NAME ENCODER SECONDS: task 91-2a's
# VA-API encode and OBS references on the Lenovo's Debian, Xfce on labwc.
#   prep     installs vainfo, the free i965 VA driver, OBS Studio and Qt's
#            Wayland platform, held as setup.sh holds Mesa and the kernel,
#            and copies this script and obsctl.py to $SHARE for gfx
#   va NAME  as gfx: vainfo on the render node, then 600 frames of
#            testsrc2 at 1366x768 and 60 fps encoded by FFmpeg's h264_vaapi,
#            into $OUT/obs/va-NAME
#   nonfree  replaces the free driver with i965-va-driver-shaders from
#            trixie's non-free component, whose source it adds for the
#            install alone
#   rec NAME ENCODER SECONDS   as gfx, in Xfce on labwc on the panel: OBS
#            with a screen capture through the portal, the pattern client
#            full screen above it, one recording of SECONDS with ENCODER
#            (an OBS encoder id: ffmpeg_vaapi_tex or obs_x264), its
#            statistics, its file's frames and the CPU load, into
#            $OUT/obs/NAME
# Run as root; nothing plays sound and OBS streams nowhere.
set -eu
if [ "${1:-}" != inner ]; then
	. /root/ref80/lib.sh
fi
SHARE=/srv/ref80/obs
NODE=/dev/dri/renderD128
HOLD="libgl1-mesa-dri libegl-mesa0 libgbm1 libglx-mesa0 mesa-vulkan-drivers
mesa-va-drivers mesa-libgallium libdrm2 libdrm-intel1 linux-image-6.12.115+deb13.1-amd64
chromium firefox-esr qemu-system-x86 libvirglrenderer1 weston cage xwayland
pipewire pipewire-bin wireplumber labwc xfce4-session ffmpeg"

# install PKG...: apt-get install with the configuration held.
install_held() {
	A=/dev/shm/apt-obs; mkdir -p $A/partial
	held=""
	for p in $HOLD; do dpkg-query -W "$p" > /dev/null 2>&1 && held="$held $p"; done
	apt-mark hold $held > /dev/null
	rc=0
	DEBIAN_FRONTEND=noninteractive apt-get install -y -o Dir::Cache::Archives=$A \
		--no-install-recommends "$@" >> $O/apt.log 2>&1 || rc=$?
	apt-mark unhold $held > /dev/null
	apt-get clean; rm -rf $A
	[ $rc -eq 0 ] || { tail -n 30 $O/apt.log; exit $rc; }
}

# cpu: the system's busy and total jiffies.
cpu() { awk '/^cpu / { t = 0; for (i = 2; i <= NF; i++) t += $i; print t - $5 - $6, t }' /proc/stat; }

# inner NAME ENCODER SECONDS OUT: as gfx under the session's bus.
inner() {
	n=$1 enc=$2 secs=$3 d=$4
	comp='' pw='' wp='' obs='' pat='' finished=''
	# shellcheck disable=SC2329 # the trap below calls it
	stop_all() {
		for pid in $pat $obs $comp $wp $pw; do
			kill "$pid" 2>/dev/null || true
			wait "$pid" 2>/dev/null || true
		done
	}
	trap 'rc=$?; stop_all; [ -n "$finished" ] || [ "$rc" -ne 0 ] || rc=1; exit "$rc"' EXIT
	trap 'exit 143' HUP INT TERM
	export LIBSEAT_BACKEND=seatd XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=XFCE
	pipewire > $d/pipewire.log 2>&1 & pw=$!
	wireplumber > $d/wireplumber.log 2>&1 & wp=$!
	labwc --session xfce4-session > $d/compositor.log 2>&1 & comp=$!
	i=0
	until [ -S $XDG_RUNTIME_DIR/wayland-0 ]; do
		i=$((i + 1)); [ $i -lt 300 ] || { echo "obs: no wayland-0" >&2; exit 1; }
		sleep 0.2
	done
	export WAYLAND_DISPLAY=wayland-0
	dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE
	sleep 5
	xdpw=/usr/libexec/xdg-desktop-portal-wlr
	"$xdpw" -l DEBUG -r > $d/xdpw.log 2>&1 &
	sleep 1
	QT_QPA_PLATFORM=wayland obs --disable-shutdown-check --profile Rach2 \
		--collection Rach2 > $d/obs-stdout.log 2>&1 & obs=$!
	python3 $SHARE/obsctl.py wait 60
	sleep 5
	/srv/ref80/screencast/bin/pattern -f > $d/pattern.log 2>&1 & pat=$!
	i=0
	until grep -q '^pattern: drawing ' $d/pattern.log; do
		i=$((i + 1)); [ $i -lt 300 ] || { echo "obs: no pattern" >&2; exit 1; }
		sleep 0.2
	done
	cat $d/pattern.log
	sleep 2
	set -- $(cpu); b0=$1 t0=$2
	o0=$(awk '{ print $14 + $15 }' /proc/$obs/stat)
	python3 $SHARE/obsctl.py start
	echo "obs: recording $secs s with $enc"
	sleep "$secs"
	python3 $SHARE/obsctl.py stats > $d/stats.txt
	set -- $(cpu); b1=$1 t1=$2
	o1=$(awk '{ print $14 + $15 }' /proc/$obs/stat)
	python3 $SHARE/obsctl.py stop > $d/stop.txt
	hz=$(getconf CLK_TCK)
	{
		echo "cpus=$(nproc)"
		awk -v b=$((b1 - b0)) -v t=$((t1 - t0)) 'BEGIN { printf "system_busy_pct=%.1f\n", 100 * b / t }'
		awk -v o=$((o1 - o0)) -v t=$((t1 - t0)) -v n="$(nproc)" -v hz=$hz \
			'BEGIN { printf "obs_cpu_pct_of_one=%.1f\nobs_cpu_s=%.2f\n", 100 * o * n / t, o / hz }'
	} > $d/cpu.txt
	cat $d/stats.txt $d/cpu.txt $d/stop.txt
	sleep 2
	kill $pat; wait $pat 2>/dev/null || true; pat=''
	grep '^pattern: result:' $d/pattern.log || true
	kill -INT $obs
	i=0
	while kill -0 $obs 2>/dev/null; do
		i=$((i + 1)); [ $i -lt 150 ] || { kill -9 $obs; echo "obs: killed"; break; }
		sleep 0.2
	done
	wait $obs 2>/dev/null || true; obs=''
	# The logs are named by their start time, so the last name is the newest.
	for log in "$HOME"/.config/obs-studio/logs/*.txt; do :; done
	cp "$log" $d/obs.log
	finished=1
}

# profile ENCODER OUT SOURCE: OBS's global settings, a profile Rach2
# recording with ENCODER into OUT at the panel's 1366x768 and 60 fps, a
# scene collection Rach2 with one screen capture of SOURCE, and
# obs-websocket on 127.0.0.1:4455 without a password.
profile() {
	c=/home/gfx/.config/obs-studio
	rm -rf $c; mkdir -p $c/basic/profiles/Rach2 $c/basic/scenes $c/plugin_config/obs-websocket
	# LastVersion is 30.2.3 as libobs packs it, so no first-run wizard runs.
	printf '[General]\nFirstRun=true\nLastVersion=%d\nConfirmOnExit=false\n[BasicWindow]\nWarnBeforeStoppingRecord=false\nWarnBeforeStartingStream=false\n' \
		$(((30 << 24) | (2 << 16) | 3)) > $c/global.ini
	printf '[General]\nName=Rach2\n[Video]\nBaseCX=1366\nBaseCY=768\nOutputCX=1366\nOutputCY=768\nFPSType=0\nFPSCommon=60\nColorFormat=NV12\n[Output]\nMode=Advanced\n[AdvOut]\nRecType=Standard\nRecFilePath=%s\nRecFormat2=mkv\nRecEncoder=%s\nRecTracks=1\n[Audio]\nSampleRate=48000\n' \
		$2 $1 > $c/basic/profiles/Rach2/basic.ini
	case $1 in
	ffmpeg_vaapi_tex) printf '{"vaapi_device":"%s","profile":100,"rate_control":"CBR","bitrate":6000,"keyint_sec":2}\n' $NODE ;;
	*) printf '{"rate_control":"CBR","bitrate":6000,"preset":"veryfast","keyint_sec":2}\n' ;;
	esac > $c/basic/profiles/Rach2/recordEncoder.json
	printf '{"name":"Rach2","current_scene":"Scene","current_program_scene":"Scene","scene_order":[{"name":"Scene"}],"sources":[{"id":"scene","versioned_id":"scene","name":"Scene","settings":{"id_counter":1,"items":[{"name":"Screen","id":1,"visible":true,"pos":{"x":0,"y":0},"scale":{"x":1,"y":1},"bounds_type":0,"align":5}]}},{"id":"%s","versioned_id":"%s","name":"Screen","settings":{"ShowCursor":true}}]}\n' \
		$3 $3 > $c/basic/scenes/Rach2.json
	printf '{"alerts_enabled":false,"auth_required":false,"first_load":false,"server_enabled":true,"server_password":"","server_port":4455}\n' \
		> $c/plugin_config/obs-websocket/config.json
	chown -R gfx:gfx /home/gfx/.config/obs-studio
}

case ${1:-} in
prep)
	O=$OUT/obs; mkdir -p $O
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-before.txt
	apt-get update > $O/apt-update.log 2>&1
	install_held vainfo i965-va-driver obs-studio obs-plugins qt6-wayland
	dpkg-query -W -f '${Package} ${Version}\n' > $O/packages-after.txt
	diff $O/packages-before.txt $O/packages-after.txt > $O/packages-diff.txt || true
	say "obs: packages added or changed: $(grep -c '^>' $O/packages-diff.txt)"
	dpkg-query -W obs-studio obs-plugins i965-va-driver vainfo libva2 ffmpeg libavcodec61 libx264-164 2>&1 | tee $O/versions.txt
	ls /usr/lib/x86_64-linux-gnu/obs-plugins/ > $O/plugins.txt
	for f in obs-ffmpeg linux-pipewire; do
		strings /usr/lib/x86_64-linux-gnu/obs-plugins/$f.so | grep -oE '(ffmpeg_vaapi[a-z_]*|pipewire-[a-z-]*source)$' | sort -u
	done | tee $O/ids.txt
	grep -q obs-websocket $O/plugins.txt && echo "obs: obs-websocket present"
	mkdir -p $SHARE; cp /root/ref80/obs.sh /root/ref80/obsctl.py $SHARE/
	chmod -R a+rX $SHARE
	id gfx
	;;
va)
	n=$2; d=$OUT/obs/va-$n; rm -rf $d; mkdir -p $d; chown gfx:gfx $d
	dpkg-query -W 'i965-va-driver*' > $d/driver.txt 2>&1 || true
	cat $d/driver.txt
	gfx vainfo --display drm --device $NODE > $d/vainfo.txt 2>&1 || echo "vainfo: status $?" >> $d/vainfo.txt
	grep -E 'Driver version|VAProfileH264|VAEntrypointEnc|status' $d/vainfo.txt || true
	rc=0
	gfx ffmpeg -hide_banner -nostdin -benchmark -vaapi_device $NODE \
		-f lavfi -i testsrc2=size=1366x768:rate=60 -frames:v 600 \
		-vf format=nv12,hwupload -c:v h264_vaapi -b:v 6M -y /dev/shm/va-$n.mkv \
		> $d/ffmpeg.log 2>&1 || rc=$?
	echo "ffmpeg: status $rc" >> $d/ffmpeg.log
	tr '\r' '\n' < $d/ffmpeg.log | grep -E '^frame=|bench:|Error|error|failed|status' | tail -n 8
	if [ -s /dev/shm/va-$n.mkv ]; then
		ffprobe -v error -count_frames -select_streams v:0 -show_entries \
			stream=codec_name,profile,width,height,nb_read_frames -of default=nw=1 \
			/dev/shm/va-$n.mkv | tee $d/ffprobe.txt
	fi
	rm -f /dev/shm/va-$n.mkv
	;;
nonfree)
	O=$OUT/obs; mkdir -p $O
	S=/etc/apt/sources.list.d/91-nonfree.sources
	printf 'Types: deb\nURIs: http://deb.debian.org/debian\nSuites: trixie\nComponents: non-free\nSigned-By: /usr/share/keyrings/debian-archive-keyring.gpg\n' > $S
	apt-get update >> $O/apt-update.log 2>&1
	rc=0; (install_held i965-va-driver-shaders) || rc=$?
	rm -f $S
	apt-get update >> $O/apt-update.log 2>&1
	[ $rc -eq 0 ] || exit $rc
	dpkg-query -W 'i965-va-driver*'
	;;
rec)
	n=$2 enc=$3 secs=$4; d=$OUT/obs/$n; rm -rf $d; mkdir -p $d/rec; chown -R gfx:gfx $d
	src=$(grep -m1 -E '^pipewire-screen-capture-source$' $OUT/obs/ids.txt || echo pipewire-desktop-capture-source)
	profile $enc $d/rec $src
	echo 1 > /sys/class/backlight/intel_backlight/brightness
	if [ ! -S /run/seatd.sock ]; then
		env SEATD_VTBOUND=0 seatd -u gfx -g gfx > $d/seatd.log 2>&1 &
		until [ -S /run/seatd.sock ]; do sleep 0.2; done
	fi
	install -d -o gfx -g gfx -m 700 $RUN
	rm -rf $RUN/wayland-*
	su=/home/gfx/.config
	install -d -o gfx -g gfx $su/xdg-desktop-portal-wlr $su/xdg-desktop-portal
	printf '[screencast]\nchooser_type=none\n' > $su/xdg-desktop-portal-wlr/config
	printf '[preferred]\ndefault=gtk;\norg.freedesktop.impl.portal.ScreenCast=wlr;\norg.freedesktop.impl.portal.Screenshot=wlr;\n' \
		> $su/xdg-desktop-portal/xfce-portals.conf
	chown gfx:gfx $su/xdg-desktop-portal-wlr/config $su/xdg-desktop-portal/xfce-portals.conf
	say "obs: run $n: $enc for $secs s with $src"
	rc=0
	gfx env SHARE=$SHARE dbus-run-session -- sh $SHARE/obs.sh inner $n $enc $secs $d > $d/transcript.txt 2>&1 || rc=$?
	cat $d/transcript.txt
	f=$(sed -n 's/^path=//p' $d/stop.txt 2>/dev/null || true)
	if [ -n "$f" ] && [ -s "$f" ]; then
		ffprobe -v error -count_frames -select_streams v:0 -show_entries \
			stream=codec_name,profile,width,height,nb_read_frames,avg_frame_rate -of default=nw=1 "$f" | tee $d/ffprobe.txt
		ls -l "$f" >> $d/ffprobe.txt
		rm -f "$f"
	fi
	grep -iE 'vaapi|x264|texture|fallback|dma-?buf|modifier|pipewire|skipped frames|lagged frames|Total frames|drawn frames|error|fail' $d/obs.log | tee $d/obs-lines.txt
	say "obs: run $n: status $rc"
	;;
inner) shift; inner "$@" ;;
*) sed -n '2,20p' "$0" >&2; exit 2 ;;
esac
