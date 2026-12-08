#!/bin/sh
# Build the pattern client and the ScreenCast consumer in the Debian guest.
#
#   build.sh OUT
#
# Boots the graphics tests' Debian 13 guest, installs the headers the two
# programs need from its snapshot for that boot alone, compiles them with
# cc.sh and puts `pattern` and `consumer` in the directory OUT. They run in
# the Debian guest and in Rach2's GNU root, whose libraries are Debian's.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/deps.sh"
out=$1
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$out" "${TMPDIR:-$here/../../../build/tmp}"
work=$(mktemp -d "${TMPDIR:-$here/../../../build/tmp}/rach2-screencast.XXXXXX")
sh "$here/../debian-ref/debian-ref.sh" prepare -n
sh "$here/../debian-ref/debian-ref.sh" run -c 2 -m 2048 -l \
    -i "$here/pattern.c" -i "$here/consumer.c" -i "$here/pattern.h" \
    -i "$here/cc.sh" -o "$work/screencast.tar" \
    "sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y --no-install-recommends install $SCREENCAST_DEPS > /tmp/screencast-deps.log 2>&1 ||
     { cat /tmp/screencast-deps.log; exit 1; };
     mkdir /tmp/src && mv /tmp/pattern.c /tmp/consumer.c /tmp/pattern.h /tmp/src/ &&
     sh /tmp/cc.sh /tmp/src /tmp/bin && tar -C /tmp/bin -cf /tmp/screencast.tar pattern consumer"
tar -C "$out" -xf "$work/screencast.tar"
