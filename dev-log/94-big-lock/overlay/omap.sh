# omap.sh TREE TAG [KERNELS]: omap on the kernels of /tmp/6921/TREE, each pair of layers
cd /tmp/6921
T=$1 G=$2; shift 2
[ omap64 -nt omap.c ] || { ./prog.sh x86_64 omap64 omap.c && ./prog.sh i686 omap32 omap.c; } || exit 1
rm -f o-$G-*.log
for k in ${*:-x64 i686 dep}; do
    case $k in
    x64) K=$T/build/x86_64/rach2/kernel P=omap64 A=x86_64 ;;
    i686) K=$T/build/rach2/kernel P=omap32 A=i686 ;;
    dep) K=$T/build/x86_64/rach2-lockdep/kernel P=omap64 A=x86_64 ;;
    esac
    for l in ext2 tmpfs; do for u in ext2 tmpfs; do
        MACHINE=pc BUS=ide ./og.sh o-$G-$k-$l-$u $K $P 60 $A 32M low=$l up=$u
    done; done
done
grep -h "^OMAP\|^BAD\|^  line\|^  want\|omap: stop\|write open of" o-$G-*.log
grep -h -i -A 5 "panic\|oops\|lockdep: \|BUG\|not stored" o-$G-*.log | cut -c1-200 | sort | uniq -c | head -40
