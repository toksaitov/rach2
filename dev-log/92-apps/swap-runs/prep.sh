# prep.sh: give the guest of guest.sed the memory list's settings, as
# settings.sh gives the Lenovo's trial boot, and sample once a second into
# /data/heap.log memory, swap, the working set, the pages sent out, the full
# pressure, the reads and writes of /data and of swap, and memload's pages.
# Run as root on the guest: ssh ... 'sh -s' < prep.sh
set -u
swapoff /dev/disk0p2 && swapon -p 10 /dev/disk0p2 || echo "prep: swap at priority 10 failed"
z=/sys/module/zswap/parameters
printf lz4 > $z/compressor
printf 20 > $z/max_pool_percent
printf Y > $z/enabled
for f in enabled compressor max_pool_percent; do echo "prep: zswap: $f $(cat $z/$f)"; done
for kv in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
    k=${kv%=*} v=${kv#*=}
    printf '%s' "$v" > /proc/sys/vm/$k
    echo "prep: vm.$k $(cat /proc/sys/vm/$k)"
done
tail -n +2 /proc/swaps
for p in $(pgrep -f "while :; do"); do kill "$p"; done
rm -f /data/heap.log
setsid sh -c '
echo -1000 > /proc/self/oom_score_adj
while :; do
    read -r up _ < /proc/uptime
    line=$up
    while read -r k v u; do
        case $k in MemFree: | SwapFree: | Zswapped: | Cached:) line="$line $k $v" ;; esac
    done < /proc/meminfo
    while read -r k v; do
        case $k in workingset_activate_anon | workingset_activate_file | workingset_refault_file | pswpout | pswpin | zswpout | pgsteal_kswapd | pgsteal_direct | pgmajfault) line="$line $k $v" ;; esac
    done < /proc/vmstat
    while read -r k a b c d; do
        [ "$k" = full ] && line="$line full $a"
    done < /proc/pressure/memory
    while read -r ma mi dev rc rm rs rt wc wm ws rest; do
        case $dev in disk0p1 | disk0p2) line="$line $dev r$rc/$rs w$wc/$ws" ;; esac
    done < /proc/diskstats
    for s in /proc/[0-9]*/status; do
        n= r= w=
        while read -r k v u; do
            case $k in Name:) n=$v ;; VmRSS:) r=$v ;; VmSwap:) w=$v ;; esac
        done < $s 2>/dev/null
        [ "$n" = memload ] && line="$line ml $r/$w"
    done
    echo "$line"
    sleep 1
done' > /data/heap.log 2>&1 < /dev/null &
sleep 2
tail -n 1 /data/heap.log
