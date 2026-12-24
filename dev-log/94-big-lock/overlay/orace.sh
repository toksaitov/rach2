# orace.sh: overlay-write-race.c, named orace.c on the testing host, on the tree that send.sh sent,
# with the sleeps of overlay-write-hold.py, named orace-hold.py there, in its kernel
cd /tmp/6921 && export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'
./prog.sh x86_64 orace64 orace.c || exit 1
for t in rnew:ovl-wip; do
    d=${t%%:*} r=${t#*:}
    [ -d $d ] || git -C git worktree add -q --detach /tmp/6921/$d $r || exit 1
    git -C $d checkout -q -f --detach $r || exit 1
    (cd $d && python3 ../orace-hold.py && make -j16 ARCH=x86_64 rach2 > ../$d.log 2>&1; echo "$d $(git log -1 --format=%h): build status $?")
    BUS=ide MACHINE=pc ./og.sh race-$d $d/build/x86_64/rach2/kernel orace64 60 x86_64 32M
    grep "^ORACE\|orace: stop" race-$d.log
done
