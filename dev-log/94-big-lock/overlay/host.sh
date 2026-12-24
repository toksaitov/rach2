#!/bin/bash
# host.sh TREE NAME...: build and run host tests of /tmp/6921/TREE one at a time
cd /tmp/6921/$1 || exit 1; shift
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'
E=/home/testing/rach2/build/worktrees/prepare/build/tools/etude/etude
mkdir -p build/tmp
$E prepare -H --print-commands tests build/tmp/inv.json > build/tmp/printed 2> build/tmp/prepare.log
for n in "$@"; do
    c=$(grep -m1 " tests/host/${n}_hosttest.c" build/tmp/printed | sed "s# -o [^ ]* # -o build/tmp/$n #")
    [ -n "$c" ] || { echo "$n: no command"; continue; }
    if $c > build/tmp/$n.build 2>&1; then
        timeout 600 build/tmp/$n > build/tmp/$n.run 2>&1; echo "$n: exit $? $(tail -1 build/tmp/$n.run | cut -c1-120)"
    else echo "$n: did not build"; grep -m8 "error\|undefined" build/tmp/$n.build | cut -c1-200; fi
done
