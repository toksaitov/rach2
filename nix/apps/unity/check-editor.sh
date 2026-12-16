#!/bin/sh
# Check the editor, download and project directories before opening the Hub.
set -eu

# Refuse an installation that would use the root or the remaining reserve.
fail()
{
    printf 'unity-editor-check: %s\n' "$*" >&2
    exit 1
}

[ "$#" -eq 3 ] || fail "name the editor, download and project directories"
mountpoint -q /data || fail "the data partition is not mounted at /data"
data=$(stat -c %d /data)
# A link is judged by the directory it leads to.
for dir; do
    [ -d "$dir" ] && [ -w "$dir" ] || fail "$dir is not a writable directory"
    [ "$(stat -L -c %d -- "$dir")" = "$data" ] || fail "$dir is off the data partition"
done

# The archive and expanded editor together take about 12.4 GiB.
have=$(LC_ALL=C df -Pk /data | awk 'NR == 2 { print $4; exit }')
case $have in
    ""|*[!0-9]*) fail "cannot read the available blocks on /data" ;;
esac
[ "$have" -ge "$((19 * 1024 * 1024))" ] ||
    fail "$((have / 1024)) MiB free on /data, 19456 MiB needed"
printf 'unity-editor-check: %s MiB free on /data\n' "$((have / 1024))"
glxinfo -B
