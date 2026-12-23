#!/bin/sh
#
# memory.sh: repeat five starts with Steam's runtime in one tmpfs. Run as
# root in the disposable benchmark guest with desk.sh up, start.py and
# remove.py in /data/bench, and Steam already updated and closed. Pass PYTHON
# in the environment when python3 is outside PATH. Run the disk starts first.
set -eu
cd /data/bench
py=${PYTHON:-python3}
home=/home/startbench
runtime=$home/.local/share/Steam/steamrt64/pv-runtime/steam-runtime-steamrt
memory=$home/.cache/pv-6872
bind= mounted= made=
trap 'if [ "$bind" ]; then umount "$runtime"; fi; if [ "$mounted" ]; then umount "$memory"; fi; if [ "$made" ]; then rmdir "$memory"; fi' EXIT
trap 'exit 130' INT HUP TERM
mkdir "$memory"
made=1
mount -t tmpfs -o size=2G,mode=0700 tmpfs "$memory"
mounted=1
chown startbench:users "$memory"
source=$(find "$runtime/var" -mindepth 1 -maxdepth 1 -type d -name 'tmp-*' | sort | tail -1)
[ -n "$source" ] && [ -d "$source" ]
for mode in synced unsynced; do
    runuser -u startbench -- "$py" /data/bench/remove.py "$source" "$home" "$mode" > "out/remove-disk-$mode.json"
    cat "out/remove-disk-$mode.json"
done
# Test the public environment variable with the source still on disk.
mkdir "$memory/var"
chown startbench:users "$memory/var"
"$py" start.py -w 180 -s 8 -t 'Sign in' var-only "env PRESSURE_VESSEL_VARIABLE_DIR=$memory/var steam" || :
printf 'var-only memory:\n'; df -B1 "$memory"; df -i "$memory"
find "$memory/var" -maxdepth 1 -type d -printf '%f\n'
# Remove only the var tree made for the experiment.
rm -rf "$memory/var"
# The second comparison has source and copies on the same mount.
grep -E '^(MemAvailable|Shmem|Slab|SReclaimable|SUnreclaim):' /proc/meminfo
mkdir "$memory/runtime"
printf 'disk runtime before the bind:\n'; ls -d "$runtime/var"/tmp-*
start=$(date +%s)
cp -a "$runtime/." "$memory/runtime/"
echo "runtime copy seconds: $(($(date +%s)-start))"
df -B1 "$memory"; df -i "$memory"
mount --bind "$memory/runtime" "$runtime"
bind=1
for i in 1 2 3 4 5; do
    "$py" start.py -w 300 -s 8 -t 'Sign in' memory-$i steam
    df -B1 "$memory"; df -i "$memory"
done
grep -E '^(MemAvailable|Shmem|Slab|SReclaimable|SUnreclaim):' /proc/meminfo
printf 'memory runtime after the starts:\n'; ls -d "$memory/runtime/var"/tmp-*
source=$(find "$memory/runtime/var" -mindepth 1 -maxdepth 1 -type d -name 'tmp-*' | sort | tail -1)
[ -n "$source" ] && [ -d "$source" ]
for mode in synced unsynced; do
    runuser -u startbench -- "$py" /data/bench/remove.py "$source" "$memory" "$mode" > "out/remove-memory-$mode.json"
    cat "out/remove-memory-$mode.json"
done
