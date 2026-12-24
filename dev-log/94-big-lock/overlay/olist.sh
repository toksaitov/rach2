# olist.sh KERNEL...: overlay-listing.c, named olist.c on the testing host, on tmpfs and ext2 layers
# with each kernel named: new, new32, dep, base, or lx for the host's own Linux
cd /tmp/6921 && ./prog.sh x86_64 olist64 olist.c && ./prog.sh i686 olist32 olist.c || exit 1
for k in $*; do for l in tmpfs ext2; do
    case $k in
    new) K=ovl/build/x86_64/rach2/kernel P=olist64 A=x86_64 ;;
    base) K=base/build/x86_64/rach2/kernel P=olist64 A=x86_64 ;;
    new32) K=ovl/build/rach2/kernel P=olist32 A=i686 ;;
    dep) K=ovl/build/x86_64/rach2-lockdep/kernel P=olist64 A=x86_64 ;;
    lx) L=
        [ $l = ext2 ] && { rm -f lx.img; truncate -s 64M lx.img; mke2fs -q -t ext4 -F lx.img; L=$(losetup -f --show lx.img); }
        mkdir -p /run/ovl6921 && cp olist64 /run/ovl6921/
        timeout 100 unshare -m sh -c "mount --make-rprivate / && mount -t tmpfs tmpfs /tmp && DISK=$L /run/ovl6921/olist64 $l" > ol-$k-$l.log 2>&1
        [ -n "$L" ] && losetup -d $L; rm -rf /run/ovl6921 lx.img
        echo "== $k $l"; grep "^OLIST\|olist:\|^times" ol-$k-$l.log; grep "^BAD" ol-$k-$l.log | head -4; grep "^rm" ol-$k-$l.log | grep -v "left 0" | head -5
        continue ;;
    esac
    MACHINE=pc BUS=ide ./og.sh ol-$k-$l $K $P 200 $A 64M layers=$l
    grep "^OLIST\|olist:\|^times" ol-$k-$l.log; grep "^BAD" ol-$k-$l.log | head -4; grep "^rm" ol-$k-$l.log | grep -v "left 0" | head -5
    grep -i -m3 "panic\|recursive lock\|lockdep: [^h]" ol-$k-$l.log | cut -c1-200
done; done
