#!/bin/sh
# session.sh: ready a session of task 6689's desk.sh, the remote desktop's own
# Xfce session on copies of the owner's files, for the user test's scenarios
# that need the camera, the microphone or the test's files.
#
#   sh session.sh devices OUT
#   sh session.sh files OUT
#   sh session.sh undo
#
# Run as root on the installed Lenovo, beside desk.sh and `files/`. desk.sh
# hides each /dev/video* behind /dev/null in its namespace; `devices` takes
# that away again in the namespace of the session OUT, lets the session's
# account open the camera and /dev/dsp by an ACL entry of its own when its
# groups do not, which `undo` removes, and loads the microphone, /dev/dsp
# through ALSA's OSS plugin (nix/system/sound.nix), as the source
# `microphone` of the session's own PulseAudio, the default one. Its sink
# stays the session's null sink, so nothing reaches the speakers. `files`
# copies `files/` into the session's home as ~/user-test.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
dir=$(cd "$(dirname "$0")" && pwd)
acl=$dir/session.acl

fail()
{
    echo "session: $*" >&2
    exit 1
}

case ${1:-}:$# in
    devices:2 | files:2) out=$2 ;;
    undo:1) out='' ;;
    *) fail "usage: session.sh devices OUT | files OUT | undo" ;;
esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
if [ -n "$out" ]; then
    [ -s "$out/ns" ] && [ -s "$out/env" ] || fail "no session runs for $out"
    account=$(stat -c %U "$out") || exit 1
    uid=$(id -u "$account") || exit 1
fi

case $1 in
    devices)
        ns=$(cat "$out/ns")
        for v in /dev/video*; do
            [ -c "$v" ] || continue
            nsenter -t "$ns" -m -- sh -c 'while mountpoint -q "$1"; do umount "$1" || exit 1; done' sh "$v" ||
                fail "cannot show $v in the session"
        done
        for d in /dev/video* /dev/dsp; do
            [ -c "$d" ] || continue
            if ! runuser -u "$account" -- sh -c 'exec 3<> "$1"' sh "$d" 2> /dev/null; then
                setfacl -m "u:$uid:rw" "$d" || fail "cannot let $account open $d"
                echo "$d $uid" >> "$acl"
                echo "session: $account may open $d by an ACL entry until undo"
            fi
        done
        sh "$dir/desk.sh" -x "$out" sh -c '
            pactl load-module module-alsa-source device=rach2 source_name=microphone tsched=0 \
                source_properties=device.description=Microphone > /dev/null || exit 1
            pactl set-default-source microphone
            pactl list sources short
            pactl list sinks short' || fail "no microphone in the session"
        nsenter -t "$ns" -m -- ls -l /dev/video* 2> /dev/null
        ;;
    files)
        sh "$dir/desk.sh" -x "$out" sh -c 'rm -rf "$HOME/user-test" && cp -R "$1" "$HOME/user-test" &&
            ls "$HOME/user-test"' sh "$dir/files" || fail "cannot copy the test's files"
        ;;
    undo)
        [ -f "$acl" ] || exit 0
        while read -r d u; do
            setfacl -x "u:$u" "$d" && echo "session: removed $u's ACL entry from $d"
        done < "$acl"
        rm -f "$acl"
        ;;
esac
