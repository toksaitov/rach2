#!/bin/sh
# zoomrun.sh BIN OUT: the run.sh of zoom.sh's session, as gfx inside it.
# Starts PulseAudio with BIN/probe.pa, a null sink and its monitor remapped as
# the default source, and runs zoomref.py's meeting case as root, bounded at
# 15 minutes; ends PulseAudio. The status is zoomref.py's.
set -eu
bin=$1 out=$2
pulseaudio -n -F "$bin/probe.pa" --daemonize=no --exit-idle-time=-1 \
	--log-target=stderr > "$out/pulseaudio.log" 2>&1 &
pa=$!
finished=''
rc=0
trap 'rc=$?; kill $pa 2> /dev/null || true; wait $pa 2> /dev/null || true; [ -n "$finished" ] || [ "$rc" -ne 0 ] || rc=1; exit "$rc"' EXIT
trap 'exit 1' HUP INT TERM
tries=0
until pactl info > /dev/null 2>&1; do
	tries=$((tries + 1))
	if ! kill -0 $pa 2> /dev/null || [ $tries -ge 100 ]; then
		cat "$out/pulseaudio.log"
		echo "zoom: pulseaudio does not answer" >&2
		exit 1
	fi
	sleep 0.2
done
echo "zoom: pulseaudio: $(pactl info | grep -E '^Default (Sink|Source)' | tr '\n' ' ')"
sudo -n timeout -k 10 900 python3 "$bin/zoomref.py" "$bin/zoom.py" "$out"
finished=1
