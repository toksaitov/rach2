# settings.sh: run on the Lenovo as root, as `sh -s -- FILE` with the script
# on stdin, on the trial boot of task 6628: give this boot the memory list's
# settings that nix/memory gives an installed system, as far as the running
# system takes them without a new generation, and print each as it reads
# back. Nothing outside /data/trial is written, and the next boot has none of
# them.
#
# Swap is the partition labelled swap when the disk has one, and otherwise
# FILE, a file of zeros under /data/trial that trial.sh stage wrote, which
# this makes a swap area. rdpd is set to -1000 only when the installed remote
# session's launcher sets its sessions' programs back
# (/etc/xdg/rach2-xfce/oom-score-adj): without that, every program of a
# remote desktop would inherit -1000. The exit status is 0 when every setting
# took, and 1 with the reason when one did not.
set -u
PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
file=${1:?usage: settings.sh FILE}
bad=''

say() { echo "settings: $*"; }
# on AREA [PRIORITY]: whether AREA is a swap area that is on, at PRIORITY.
on() { awk -v a="$1" -v p="${2-}" '$1 == a && (p == "" || $5 == p) { f = 1 } END { exit !f }' /proc/swaps; }
miss() {
    echo "settings: $*" >&2
    bad=1
}

# Swap at priority 10.
area=$(blkid -L swap 2> /dev/null)
if [ -z "$area" ]; then
    area=$file
    if [ ! -f "$area" ]; then
        miss "no partition labelled swap and no $area"
    elif ! on "$area"; then
        chmod 600 "$area"
        mkswap "$area" > /dev/null || miss "mkswap $area failed"
    fi
fi
if [ -e "$area" ] && ! on "$area"; then
    swapon -p 10 "$area" || miss "swapon $area failed"
fi
tail -n +2 /proc/swaps | while read -r dev type size used prio; do
    say "swap: $dev $type $size kB, $used kB used, priority $prio"
done
on "$area" 10 || miss "$area is not on at priority 10"

# zswap: LZ4, at most a fifth of memory.
z=/sys/module/zswap/parameters
if [ -d $z ]; then
    printf lz4 > $z/compressor || miss "zswap refused compressor lz4"
    printf 20 > $z/max_pool_percent || miss "zswap refused max_pool_percent 20"
    printf Y > $z/enabled || miss "zswap refused enabled Y"
    for f in enabled compressor max_pool_percent; do say "zswap: $f $(cat $z/$f)"; done
else
    miss "no $z: this kernel has no zswap"
fi

# Linux's settings of reclaim.
for kv in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
    k=${kv%=*} v=${kv#*=}
    f=/proc/sys/vm/$k
    printf '%s' "$v" > "$f" 2> /dev/null || miss "vm.$k refused $v"
    say "vm.$k $(cat "$f" 2> /dev/null)"
    [ "$(cat "$f" 2> /dev/null)" = "$v" ] || miss "vm.$k reads $(cat "$f" 2> /dev/null), not $v"
done

# No killer in user space: stopped for this boot, their units left as they
# are.
for u in systemd-oomd.socket systemd-oomd.service earlyoom.service; do
    ! systemctl -q is-active "$u" 2> /dev/null || systemctl stop "$u" || miss "$u did not stop"
    say "$u: $(systemctl is-active "$u" 2> /dev/null)"
done

# The services the kernel's OOM killer spares or chooses late. sshd sets
# -1000 on its listener itself.
adj()
{
    p=$(systemctl show -P MainPID "$1" 2> /dev/null)
    if [ -z "$p" ] || [ "$p" = 0 ]; then
        say "$1: no process"
        return
    fi
    printf '%s' "$2" > "/proc/$p/oom_score_adj" || miss "$1 refused oom_score_adj $2"
    say "$1: pid $p oom_score_adj $(cat "/proc/$p/oom_score_adj")"
}
adj systemd-journald -1000
adj tailscaled -1000
if [ -f /etc/xdg/rach2-xfce/oom-score-adj ]; then
    adj rdpd -1000
else
    say "rdpd: left at $(cat "/proc/$(systemctl show -P MainPID rdpd)/oom_score_adj" 2> /dev/null): this system's remote sessions would inherit -1000"
fi
adj systemd-logind -500
adj dbus -500
for p in $(pgrep -x sshd); do
    [ "$(awk '{ print $4 }' "/proc/$p/stat")" = 1 ] && say "sshd: pid $p oom_score_adj $(cat "/proc/$p/oom_score_adj")"
done

[ -z "$bad" ] || exit 1
say "done"
