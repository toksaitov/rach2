# prep.sh: give an i686 guest of memaccept's guest.sh the memory list's
# settings, as settings.sh gives the Lenovo's trial boot, and sample once a
# second into /data/heap.log the heap's pages, the free count, swap, the
# working set's activations, the pages sent out and /proc/pressure/memory's
# full average. Run as root on the guest: ssh ... 'sh -s' < prep.sh
set -u
swapoff /dev/disk0p2 && swapon -p 10 /dev/disk0p2 || echo "prep: swap at priority 10 failed"
z=/sys/module/zswap/parameters
printf lz4 > $z/compressor; printf 20 > $z/max_pool_percent; printf Y > $z/enabled
for f in enabled compressor max_pool_percent; do echo "prep: zswap: $f $(cat $z/$f)"; done
for kv in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
    k=${kv%=*} v=${kv#*=}
    printf '%s' "$v" > /proc/sys/vm/$k
    echo "prep: vm.$k $(cat /proc/sys/vm/$k)"
done
tail -n +2 /proc/swaps
rm -f /data/heap.log
setsid sh -c '
echo -1000 > /proc/self/oom_score_adj
while :; do
    read -r up _ < /proc/uptime
    line=$up
    while read -r k v u; do
        case $k in HeapPages: | MemFree: | SwapFree:) line="$line $k $v" ;; esac
    done < /proc/meminfo
    while read -r k v; do
        case $k in workingset_activate_anon | workingset_activate_file | pswpout | zswpout) line="$line $k $v" ;; esac
    done < /proc/vmstat
    while read -r k a b c d; do
        [ "$k" = full ] && line="$line full $a"
    done < /proc/pressure/memory
    echo "$line"
    sleep 1
done' > /data/heap.log 2>&1 < /dev/null &
sleep 2
tail -n 1 /data/heap.log
dmesg | grep 'memory: watermarks' | tail -n 1
