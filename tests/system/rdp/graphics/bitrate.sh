#!/bin/sh
# Check the first H.264 packet at the rates that grow the VA-API SPS with HRD.
set -eu

if [ "$#" != 5 ]; then
    echo 'usage: bitrate.sh source arg rdp-encodebench encoder codec' >&2
    exit 2
fi

source=$1
arg=$2
bench=$3
encoder=$4
codec=$5

for rate in 2000000 5000000 9000000 20000000; do
    printf 'rdp-graphics: bitrate: %s %s %s\n' "$encoder" "$codec" "$rate"
    rows=$("$bench" "$source" "$arg" "$encoder" "$codec" 30 4 -b "$rate")
    printf '%s\n' "$rows" | awk -F, -v encoder="$encoder" '
        NR > 1 && ($2 != encoder || $12 <= 0 || (NR == 2 && $13 != 1)) { bad = 1 }
        END { exit (bad || NR != 5) }
    '
done
printf 'rdp-graphics: bitrate: %s %s pass\n' "$encoder" "$codec"
