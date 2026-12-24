# races.sh SECS KERNELS...
cd /tmp/6921 && ./prog.sh x86_64 races64 overlay-races.c && ./prog.sh i686 races32 overlay-races.c || exit 1
S=$1; shift
for k in "$@"; do for p in ${PAIRS:-ext2:tmpfs ext2:ext2 tmpfs:tmpfs}; do
    case $k in
    new) K=ovl/build/x86_64/rach2/kernel P=races64 A=x86_64 ;;
    base) K=base/build/x86_64/rach2/kernel P=races64 A=x86_64 ;;
    new32) K=ovl/build/rach2/kernel P=races32 A=i686 ;;
    dep) K=ovl/build/x86_64/rach2-lockdep/kernel P=races64 A=x86_64 ;;
    esac
    n=race-$k-$(echo $p | tr ':' '-')
    BUS=ide MACHINE=pc MEM=${MEM:-128M} ./og.sh $n $K $P $((S * 6 + 60)) $A 64M low=${p%%:*} up=${p#*:} secs=$S
    grep "^RACES\|overlay-races: stop\|^BAD" $n.log | cut -c1-250 | head -8
    grep -i -A 12 "panic\|lockdep: [^h]\|oops\|BUG" $n.log | cut -c1-200 | head -30
done; done
