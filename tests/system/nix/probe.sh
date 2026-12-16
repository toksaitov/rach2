# probe.sh: the builder of the sandbox's derivations (default.nix), run by
# BusyBox's sh. It writes what the build can see and do to $out/report, a
# line `WORD VALUE...` for each fact, and leaves a process behind, which the
# daemon must end when the build does. With $fail set it fails after that.
# shellcheck shell=sh

set -u
r=${out:?}/report
mkdir "$out"
# Before the block's own redirection.
output=$(readlink /proc/$$/fd/1)
{
    echo "uid $(id -u)"
    echo "gid $(id -g)"
    echo "pid $$"
    echo "host $(hostname)"
    while read -r line; do echo "uid_map $line"; done < /proc/self/uid_map
    while read -r line; do echo "gid_map $line"; done < /proc/self/gid_map
    echo "setgroups $(cat /proc/self/setgroups)"
    echo "cgroup $(cat /proc/self/cgroup)"
    echo "links $(sed -n 's/^ *\([^:]*\):.*/\1/p' /proc/net/dev | sort | tr '\n' ' ')"
    echo "output $output"
    echo "pty $(SHELL=$(command -v sh) script -q -c tty /dev/null | tr -d '\r')"
    printf 'pts'
    for p in /dev/pts/*; do printf ' %s' "${p#/dev/pts/}"; done
    echo
    for p in /home /data /root /run /var /etc/rach2-test /nix/var/nix/daemon-socket; do
        [ ! -e "$p" ] || echo "sees $p"
    done
    if [ -n "$cache" ] && wget -q -T 5 -O /dev/null "$cache/nix-cache-info"; then
        echo "network reached"
    else
        echo "network none"
    fi
    awk '{ print "mount", $5, $9 }' /proc/self/mountinfo
} > "$r" 2>&1
sleep 1000 > /dev/null 2>&1 &
echo "left $!" >> "$r"
[ -z "${fail:-}" ] || exit 1
echo "end" >> "$r"
