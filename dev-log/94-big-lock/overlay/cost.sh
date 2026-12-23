# cost.sh: overlay-cost.c on the tree ovl, on the tree base beside it, and on the host's own Linux,
# with the changes on tmpfs and on ext2, in /tmp/6921 on the testing host
cd /tmp/6921
./prog.sh x86_64 cost64 overlay-cost.c || exit 1
for u in tmpfs ext2; do
    ./og.sh cost-new-$u ovl/build/x86_64/rach2/kernel cost64 120 x86_64 128M up=$u
    ./og.sh cost-base-$u base/build/x86_64/rach2/kernel cost64 400 x86_64 128M up=$u
    ./lxg.sh cost-lx-$u cost64 120 128M up=$u
done
uptime
for u in tmpfs ext2; do for t in base new lx; do echo "== $t $u"; grep "^COST" cost-$t-$u.log; done; done
