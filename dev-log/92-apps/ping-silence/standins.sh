#!/bin/sh
# standins.sh up|down: task 6650's stand-ins for the LENOVO's programs in
# case 1, in the guest of ../stall-runaway/ahci.sh, as stall-runaway.md's
# "Case 1" ran them: gcstorm as test (uid 1099, oom_score_adj 0) for 2400 s
# with 24 workers, 4 GiB anonymous and a 2 GiB file, and a cold tmpfs of
# 3300 MiB at /run/cold holding 1536 MiB from /dev/urandom and 1152 MiB more
# of it in base64. gcstorm is ../unity-segv/run.sh's, which `run.sh build`
# puts in build/tmp/unity-segv. `down` ends them, prints gcstorm's last lines
# and status, and removes both. From the worktree; the exit status is the
# last command's in the guest.

set -u
cd "$(dirname "$0")/../../.." || exit 1

# R CMD: CMD as root in the guest.
R()
{
    # shellcheck disable=SC2016 # the namespace's shell expands them
    sh dev-log/92-apps/stall-runaway/ahci.sh in sh -c 'ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes \
        -o ConnectTimeout=10 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no \
        "root@$RACH2_MACHINE_ADDRESS" "$1"' sh "$1"
}

case ${1:-} in
    up)
        R 'mkdir -p /data/t && chown test /data/t && cat > /data/t/gcstorm && chmod 755 /data/t/gcstorm' \
            < build/tmp/unity-segv/gcstorm || exit 1
        R 'mkdir -p /run/cold && mount -t tmpfs -o size=3300m cold /run/cold &&
            head -c 1536M /dev/urandom > /run/cold/random && head -c 1152M /dev/urandom | base64 > /run/cold/text &&
            du -sh /run/cold' || exit 1
        R "cd /data/t; setsid sh -c 'echo 0 > /proc/self/oom_score_adj; exec setpriv --reuid=1099 --regid=100 \
            --init-groups /data/t/gcstorm /data/t 2400 24 4096 2048 > /data/t/out 2> /data/t/err; echo \$? > /data/t/status' \
            > /dev/null 2>&1 < /dev/null & sleep 30; cat /data/t/out; free -m"
        ;;
    down)
        R 'tail -n 2 /data/t/out; cat /data/t/err; pkill -TERM -x gcstorm; sleep 5; cat /data/t/status; pgrep -a gcstorm
            umount /run/cold && rmdir /run/cold; rm -rf /data/t'
        ;;
    *)
        echo "usage: standins.sh up|down" >&2
        exit 2
        ;;
esac
