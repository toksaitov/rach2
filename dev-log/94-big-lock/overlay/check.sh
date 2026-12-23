# check.sh: the overlay's own check, tests/system/containers/overlay/check.c of the tree ovl, on
# tmpfs and ext2 layers with that tree's kernels
cd /tmp/6921 && C=ovl/tests/system/containers/overlay/check.c || exit 1
./prog.sh x86_64 ovcheck64 $C && ./prog.sh i686 ovcheck32 $C || exit 1
for a in x86_64 i686; do
    [ $a = x86_64 ] && K=ovl/build/x86_64/rach2/kernel P=ovcheck64 || { K=ovl/build/rach2/kernel P=ovcheck32; }
    ./og.sh c-tmpfs-$a $K $P 60 $a none
    MACHINE=pc BUS=ide ./og.sh c-ext2-$a $K $P 60 $a 16M
done
./og.sh c-tmpfs-dep ovl/build/x86_64/rach2-lockdep/kernel ovcheck64 90 x86_64 none
MACHINE=pc BUS=ide ./og.sh c-ext2-dep ovl/build/x86_64/rach2-lockdep/kernel ovcheck64 90 x86_64 16M
grep -c "OVERLAY OK" c-tmpfs-x86_64.log c-ext2-x86_64.log c-tmpfs-i686.log c-ext2-i686.log c-tmpfs-dep.log c-ext2-dep.log
grep -h -i "panic\|oops\|lockdep\|overlay: fail\|BUG\|not stored" c-*.log | sort | uniq -c | head -20
