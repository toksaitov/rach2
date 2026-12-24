#!/bin/sh
# setup.sh: what the other scripts here need, from nothing: these files in build/tmp/overlay, where
# send.sh, put.sh and on.sh run, and in /tmp/6921 on the testing host, where the rest run, each
# program under the name its script uses, with a clone there to build the trees in
set -e
D=$(dirname "$0") T=build/tmp/overlay
mkdir -p $T
cp "$D"/* $T/
mv $T/overlay-mappings.c $T/omap.c
mv $T/overlay-listing.c $T/olist.c
mv $T/overlay-write-race.c $T/orace.c
mv $T/overlay-write-hold.py $T/orace-hold.py
mv $T/overlay-writes.c $T/ovwrites.c
cat > $T/clone.sh <<'E'
mkdir -p /tmp/6921 && cd /tmp/6921 || exit 1
[ -d git ] || git -c safe.directory='*' clone -q --shared --no-checkout /home/testing/rach2 git
E
sh $T/on.sh $T/clone.sh
cd $T
sh ./put.sh /tmp/6921 *.c *.py *.sh
