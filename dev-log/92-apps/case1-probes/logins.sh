# logins.sh OUT TMPFS CYCLER SECONDS [LOOPS HOGS]: logins every 2 s beside the
# filler, and LOOPS loops that start a program and HOGS that compute, on the
# LENOVO, with no samplers, after a minute for the filler to settle; then
# the medians by two minutes and the journal's steps of the logins.
. "$HOME/.config/rach2/machine"
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}
O="-i $key -o BatchMode=yes -o ConnectTimeout=30 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no"
H=root@$RACH2_MACHINE_ADDRESS D=/data/trial/6628
out=$1 tm=$2 cy=$3 secs=$4 loops=${5:-0} hogs=${6:-0}; mkdir -p "$out"; : > "$out/ssh.log"
now() { date +%s.%N | cut -c1-14; }
fin() { trap - EXIT; kill $watch 2> /dev/null; ssh $O $H "pkill -f '^$D/memload.static '; pkill -f '^$D/starts '; sleep 1; umount $D/fill 2> /dev/null; rmdir $D/fill 2> /dev/null; pgrep -af '$D/' | grep -v pgrep; grep -E 'MemAvail|SwapFree' /proc/meminfo"; }
trap fin EXIT; trap 'exit 143' TERM INT HUP
ssh $O $H "echo 0 > /proc/self/oom_score_adj; uname -v; cat /proc/uptime; readlink /run/current-system | cut -c12-20; mkdir -p $D/fill && mount -t tmpfs -o size=$((tm + 152))m fill $D/fill && $D/memload.static fill $D/fill/f $tm 11; grep -E 'pswpout|zswpout|refault' /proc/vmstat; (setsid $D/memload.static cycle $cy 0 > /dev/null 2>&1 < /dev/null &) > /dev/null 2>&1" | tee "$out/start"
# The owner's sign-in ends this at once: a session of uid 1000 that is no manager's.
ssh $O $H 'while sleep 5; do for s in $(grep -ls "^UID=1000$" /run/systemd/sessions/*); do grep -q "^CLASS=manager" $s || exit 3; done; done' < /dev/null > /dev/null 2>&1 & watch=$!
gone() { kill -0 $watch 2> /dev/null || { echo "the owner connected, or the watch ended: stop"; exit 3; }; }
[ $((loops + hogs)) = 0 ] || ssh $O $H "echo 0 > /proc/self/oom_score_adj; (setsid $D/starts $loops $hogs $((secs + 60)) /run/current-system/sw/bin/true > $D/starts.out 2>&1 < /dev/null &) > /dev/null 2>&1"
sleep 60
t0=$(date +%s)
while :; do
    gone; [ $(($(date +%s) - t0)) -lt $secs ] || break
    s=$(now); ssh $O $H true < /dev/null > /dev/null 2>&1; rc=$?; x=$(now)
    echo "$s $x $rc" >> "$out/ssh.log"
    sleep "$(awk -v s=$s -v e=$(now) 'BEGIN { d = s + 2 - e; print (d > 0 ? d : 0) }')"
done
ssh $O $H "grep -E 'pswpout|zswpout|refault|oom_kill ' /proc/vmstat; grep -E 'MemAvail|SwapFree' /proc/meminfo; loginctl list-sessions --no-legend | awk '\$2 == 1000'" | tee "$out/end"
awk -v t0=$t0 '{ k = int(($1 - t0) / 120); d = $2 - $1; a[k, ++n[k]] = d } END { for (k = 0; k in n; k++) { for (i = 1; i <= n[k]; i++) for (j = i + 1; j <= n[k]; j++) if (a[k, j] < a[k, i]) { t = a[k, i]; a[k, i] = a[k, j]; a[k, j] = t } printf "minutes %d to %d: %d logins, median %.2f\n", 2 * k, 2 * k + 2, n[k], a[k, int((n[k] + 1) / 2)] } }' "$out/ssh.log"
ssh $O $H "journalctl -b -o short-unix --no-pager --since @$t0 | grep -E 'sshd-session|New session|Started Session' | sed -E 's/ from .*//'" > "$out/journal"
[ $((loops + hogs)) = 0 ] || { sleep 3; ssh $O $H "cat $D/starts.out; rm -f $D/starts.out"; }
awk '{ d = $2 - $1; a[++n] = d; if ($3) f++; if (d > 1) x1++; if (d > 2) x2++; if (d > 3) x3++ } END { if (n) { for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (a[j] < a[i]) { t = a[i]; a[i] = a[j]; a[j] = t } printf "%d logins, %d failed, median %.2f, 90%% %.2f, longest %.2f, over 1, 2, 3 s: %d, %d, %d\n", n, f, a[int((n + 1) / 2)], a[int(n * .9)], a[n], x1, x2, x3 } }' "$out/ssh.log"
