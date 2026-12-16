#!/usr/bin/env bash
# Docker's limits and storage on native snapshots: the memory, process and
# CPU limits, a pause, the refusals of devices and privileges and what an
# option grants, a two-stage build and its cache, a second layer that
# removes, renames, links and changes the first's files and a container's
# writes over them, what each step costs the store, a load interrupted with
# the daemons killed and started again, and the store filled to its reserve
# and past it. FILL=no leaves out the fills, for a machine whose data
# partition holds more than the test's. check.py puts lib.sh before it.
# shellcheck disable=SC2016 # until_ok expands its argument itself

F=/etc/rach2/docker-fixture
S=/sys/fs/cgroup/system.slice
D=/data
export DOCKER_HOST=unix:///run/docker.sock DOCKER_CONFIG=/run/dk-docker
mkdir -p "$DOCKER_CONFIG" /run/dk-build /run/dk-big
exec 3>&1

# measure WHAT: a figure for the record, which judges nothing.
measure() {
    echo "measure: $*" >&3
}

# until_up COMMAND: until_ok for as long as a daemon takes to start, at most
# 1200 tries.
until_up() {
    for _ in $(seq 1200); do
        if eval "$1" > /dev/null 2>&1; then return 0; fi
        sleep 0.05
    done
    return 1
}

# The store's file system: KiB in use, inodes in use, KiB root may still
# write, and KiB another user may.
used_k() {
    sync
    df -k --output=used "$D" | tail -1 | tr -d ' '
}
inodes() {
    df --output=iused "$D" | tail -1 | tr -d ' '
}
free_k() {
    stat -f -c '%f %S' "$D" | awk '{ print int($1 * $2 / 1024) }'
}
avail_k() {
    df -k --output=avail "$D" | tail -1 | tr -d ' '
}

# cpu_ms: the CPU time dockerd and containerd have used, in ms.
cpu_ms() {
    cat "$S/docker.service/cpu.stat" "$S/containerd.service/cpu.stat" |
        awk '$1 == "usage_usec" { s += $2 } END { print int(s / 1000) }'
}

# cost NAME COMMAND...: run the command, its output dropped, and measure
# what it cost: the KiB it left in the store, the most it held at once, the
# inodes, and the daemons' CPU time. Returns the command's status.
cost() {
    local name=$1 b0 i0 c0 sampler peak rc
    shift
    b0=$(used_k)
    i0=$(inodes)
    c0=$(cpu_ms)
    while :; do
        df -k --output=used "$D" | tail -1
        sleep 0.1
    done > /run/dk-peak &
    sampler=$!
    "$@" > /dev/null 2>&1
    rc=$?
    kill "$sampler"
    wait "$sampler" 2> /dev/null
    peak=$( (cat /run/dk-peak; used_k) | sort -n | tail -1)
    measure "$name: kib=$(($(used_k) - b0)) peak_kib=$((peak - b0))" \
        "inodes=$(($(inodes) - i0)) daemon_cpu_ms=$(($(cpu_ms) - c0))"
    return "$rc"
}

# cg NAME: the cgroup of a running container.
cg() {
    echo "$S/docker-$(docker inspect -f '{{.Id}}' "$1").scope"
}

# stat_of FILE KEY: a value of a flat-keyed cgroup file.
stat_of() {
    awk -v k="$2" '$1 == k { print $2 }' "$1"
}

# cpu_counts CGROUP: the periods, the throttled periods and the usage in us of
# the cgroup's cpu.stat, from one read.
cpu_counts() {
    awk '$1 == "nr_periods" { p = $2 } $1 == "nr_throttled" { t = $2 }
        $1 == "usage_usec" { u = $2 } END { print p, t, u }' "$1/cpu.stat"
}

# fill NAME KIB: take KiB of the store with files NAME.N of at most 1 GiB,
# saying so as each is made.
fill() {
    local left=$2 n=0 size
    while [ "$left" -gt 0 ]; do
        size=$((left > 1048576 ? 1048576 : left))
        fallocate -l "${size}KiB" "$D/$1.$n" || return 1
        left=$((left - size))
        n=$((n + 1))
        echo "fill: $1.$n, $left KiB left"
    done
}

python3 "$F/registry.py" 127.0.0.1 /run/dk-registry "$F/busybox" > /run/dk-registry.log 2>&1 &
registry=$!
until [ -s /run/dk-registry ] || ! kill -0 "$registry" 2> /dev/null; do
    sleep 0.2
done
read -r port pin < /run/dk-registry
img=127.0.0.1:$port/fixture@$pin
base_k=$(used_k)
base_i=$(inodes)
measure "store before: kib=$base_k inodes=$base_i free_kib=$(free_k) avail_kib=$(avail_k)"
cost pull docker pull -q "$img"
is "docker pull" 0 "$?"

# The memory limit.
docker run --name dk-oom --memory 32m --memory-swap 32m --network none "$img" \
    /bin/busybox awk 'BEGIN { s = "x"; while (1) s = s s }' > /dev/null 2>&1
is "a container past its memory limit is killed" 137 "$?"
is "Docker reports the memory limit's kill" true "$(docker inspect -f '{{.State.OOMKilled}}' dk-oom)"
docker rm dk-oom > /dev/null
docker run -d --name dk-mem --memory 32m --memory-swap 32m --network none "$img" \
    /bin/busybox sleep 100000 > /dev/null
is "the container's memory.max" 33554432 "$(cat "$(cg dk-mem)/memory.max")"
docker exec dk-mem /bin/busybox awk 'BEGIN { s = "x"; while (1) s = s s }' > /dev/null 2>&1
is "a process past the container's limit is killed" 137 "$?"
is "the container's cgroup counts the kill" 1 "$(stat_of "$(cg dk-mem)/memory.events" oom_kill)"
is "and the container goes on" true "$(docker inspect -f '{{.State.Running}}' dk-mem)"
docker rm -f dk-mem > /dev/null

# The process limit.
docker run -d --name dk-pids --pids-limit 12 --network none "$img" \
    /bin/busybox sleep 100000 > /dev/null
pids=$(cg dk-pids)
docker exec dk-pids /bin/busybox sh -c \
    'for i in $(/bin/busybox seq 30); do /bin/busybox sleep 100000 & done' > /dev/null 2>&1
is "the container's pids.max" 12 "$(cat "$pids/pids.max")"
is "its processes stop at the limit" yes \
    "$([ "$(cat "$pids/pids.current")" -le 12 ] && [ "$(cat "$pids/pids.current")" -ge 8 ] && echo yes)"
is "and the forks it refused are counted" yes \
    "$([ "$(stat_of "$pids/pids.events" max)" -gt 0 ] && echo yes)"
docker rm -f dk-pids > /dev/null

# The CPU limit and a pause.
docker run -d --name dk-cpu --cpus 0.25 --network none "$img" \
    /bin/busybox sh -c 'while :; do :; done' > /dev/null
cpu=$(cg dk-cpu)
is "the container's cpu.max" "25000 100000" "$(cat "$cpu/cpu.max")"
# runc's own start runs before it writes cpu.max, so the time is judged
# over at least 20 periods once the container is throttled, by the changes
# of the three counters, each pair read from one read of cpu.stat.
until_up '[ "$(stat_of "$cpu/cpu.stat" nr_throttled)" -ge 5 ]'
is "a busy container is throttled" 0 "$?"
read -r p0 t0 u0 <<< "$(cpu_counts "$cpu")"
until_up '[ "$(stat_of "$cpu/cpu.stat" nr_periods)" -ge $((p0 + 20)) ]'
read -r p1 t1 u1 <<< "$(cpu_counts "$cpu")"
periods=$((p1 - p0)) throttled=$((t1 - t0)) used=$((u1 - u0))
measure "cpu 0.25: periods=$periods throttled=$throttled usage_usec=$used"
is "20 periods pass" yes "$([ "$periods" -ge 20 ] && echo yes)"
is "a busy container is throttled in its periods, within a fifth" yes \
    "$([ $((throttled * 5)) -ge $((periods * 4)) ] && [ "$throttled" -le "$periods" ] && echo yes)"
is "and uses its quarter of a processor's time, within a fifth" yes \
    "$([ "$used" -le $((periods * 30000)) ] && [ "$used" -ge $((periods * 20000)) ] && echo yes)"
docker pause dk-cpu > /dev/null
is "docker pause freezes the container" "1 paused" \
    "$(stat_of "$cpu/cgroup.events" frozen) $(docker inspect -f '{{.State.Status}}' dk-cpu)"
used=$(stat_of "$cpu/cpu.stat" usage_usec)
sleep 1
is "a frozen container uses no processor time" "$used" "$(stat_of "$cpu/cpu.stat" usage_usec)"
docker unpause dk-cpu > /dev/null
is "docker unpause thaws it" "0 running" \
    "$(stat_of "$cpu/cgroup.events" frozen) $(docker inspect -f '{{.State.Status}}' dk-cpu)"
until_ok '[ "$(stat_of "$cpu/cpu.stat" usage_usec)" -gt "$used" ]'
is "and it runs again" 0 "$?"
docker rm -f dk-cpu > /dev/null

# Devices and privileges: what Docker refuses by default and what an option
# grants. Each probe prints its name, or no-NAME when it was refused.
probe() {
    docker run --rm --network none "$@" "$img" /bin/busybox sh -c '
        b=/bin/busybox
        t() { if eval "$1" > /dev/null 2>&1; then printf "%s " "$2"; else printf "no-%s " "$2"; fi; }
        for p in $PROBES; do
            case $p in
            mknod) t "$b mknod /dev/m c 1 1" mknod ;;
            mem) t "$b head -c 1 /dev/m" mem ;;
            mount) t "$b mount -t tmpfs t /dev/shm" mount ;;
            hostname) t "$b hostname other" hostname ;;
            link) t "$b ip link set lo down" link ;;
            seccomp) t "$b grep -q \"^Seccomp:[[:space:]]*2\" /proc/self/status" seccomp ;;
            zero) t "[ \"\$($b head -c 3 /dev/z | $b od -An -tx1 | $b tr -d \" \")\" = 000000 ]" zero ;;
            rule) t "$b mknod /dev/r c 1 5 && $b head -c 1 /dev/r" rule ;;
            root) t "echo x > /x" root ;;
            tmp) t "echo x > /tmp/x" tmp ;;
            user) t "[ \$($b id -u) = 1000 ]" user ;;
            nnp) t "$b grep -q \"^NoNewPrivs:[[:space:]]*1\" /proc/self/status" nnp ;;
            esac
        done' | sed 's/ $//'
}
is "a container is refused devices, mounts, its host name and its links" \
    "mknod no-mem no-mount no-hostname no-link seccomp" \
    "$(probe -e "PROBES=mknod mem mount hostname link seccomp")"
is "--cap-add and --device grant them" "mount hostname link zero rule" \
    "$(probe --cap-add SYS_ADMIN --cap-add NET_ADMIN --device /dev/zero:/dev/z \
        --device-cgroup-rule 'c 1:5 r' -e "PROBES=mount hostname link zero rule")"
is "--cap-drop MKNOD refuses mknod" no-mknod "$(probe --cap-drop MKNOD -e "PROBES=mknod")"
is "--read-only refuses the root and not a tmpfs" "no-root tmp" \
    "$(probe --read-only --tmpfs /tmp -e "PROBES=root tmp")"
is "--user and no-new-privileges" "user no-root nnp" \
    "$(probe --user 1000:1000 --security-opt no-new-privileges -e "PROBES=user root nnp")"

# A two-stage build, the same build again from its cache, and a volume.
cat > /run/dk-build/Dockerfile << EOF
FROM $img AS build
RUN ["/bin/busybox", "sh", "-c", "echo previous > /index.html"]
FROM $img
COPY --from=build /index.html /www/index.html
EOF
cost build docker build --provenance=false --no-cache --progress=plain -t dk:prev /run/dk-build
is "a two-stage build" 0 "$?"
first=$(docker image inspect -f '{{.Id}}' dk:prev)
docker build --provenance=false --progress=plain -t dk:prev /run/dk-build > /run/dk-cache.log 2>&1
is "the build again" 0 "$?"
is "the build again gives the same image" "$first" "$(docker image inspect -f '{{.Id}}' dk:prev)"
is "from the cache of its RUN and COPY" 2 \
    "$(awk '/ (RUN|COPY) / { step[$1] = 1 } / CACHED$/ && step[$1] { ++n } END { print n + 0 }' \
        /run/dk-cache.log)"
docker volume create dk-vol > /dev/null
vol=$(docker run --rm --network none -v dk-vol:/v "$img" /bin/busybox sh -c \
    '/bin/busybox head -c 1048576 /dev/urandom > /v/data; /bin/busybox sha256sum /v/data')
is "a volume takes data" 1 "$(printf '%s\n' "$vol" | grep -c /v/data)"
cost start docker run --rm --network none dk:prev /bin/busybox true

# Two layers, the second of which removes a file, empties a directory and
# fills it again, renames a file and changes an owner and a mode, over hard
# links of the first; as built, and as extracted again from a save with no
# build cache left. A layer carries no user's extended attribute, on Linux
# either, so a container sets one below. A write in the second layer through
# one of the links would split them on overlay, as on Linux with index=off.
mkdir -p /run/dk-layers
{
    echo "FROM $img"
    cat << 'EOF'
RUN b=/bin/busybox && $b mkdir -p /l/d /l/o && echo a > /l/d/a && echo b > /l/d/b && \
    echo old > /l/o/old && echo r > /l/r1 && echo h > /l/h1 && $b ln /l/h1 /l/h2 && \
    echo m > /l/m && echo x > /l/x
RUN b=/bin/busybox && $b rm /l/d/a && $b rm -r /l/o && $b mkdir /l/o && echo new > /l/o/new && \
    $b mv /l/r1 /l/r2 && $b chown 1001:1002 /l/m && $b chmod 4750 /l/m
EOF
} > /run/dk-layers/Dockerfile

# layers IMAGE: what a container of IMAGE sees of the two layers.
layers() {
    docker run --rm --network none "$1" /bin/busybox sh -c '
        b=/bin/busybox
        x="$b xargs $b echo"
        echo "d: $($b ls /l/d | $x); o: $($b ls /l/o | $x);" \
            "r: $($b ls /l | $b grep -c "^r1$") $($b cat /l/r2);" \
            "h: $($b stat -c %h /l/h1) $($b stat -c %i /l/h1 /l/h2 | $b uniq | $b wc -l)" \
            "$($b cat /l/h2 | $x); m: $($b stat -c "%a %u:%g" /l/m)"'
}
want='d: b; o: new; r: 0 r; h: 2 1 h; m: 4750 1001:1002'
cost build-layers docker build --provenance=false --progress=plain -t dk:layers /run/dk-layers
is "a build of two layers" 0 "$?"
is "a container sees the second layer over the first" "$want" "$(layers dk:layers)"
docker save dk:layers -o /run/dk-layers.tar
is "docker save" 0 "$?"
docker image rm dk:layers > /dev/null
is "docker image rm" 0 "$?"
docker builder prune -af > /dev/null
is "docker builder prune" 0 "$?"
is "the image is gone before its load" "" "$(docker image ls -q dk:layers)"
docker load -i /run/dk-layers.tar > /dev/null
is "docker load" 0 "$?"
is "and so once the layers are extracted from a save" "$want" "$(layers dk:layers)"

# A container's writes to the image's files stay its own.
docker run -d --name dk-cow --network none dk:layers /bin/busybox sleep 100000 > /dev/null
docker exec dk-cow /bin/busybox sh -c 'b=/bin/busybox; echo w > /l/d/b &&
    $b setfattr -n user.rach2 -v w /l/d/b && $b rm /l/r2 && $b mv /l/x /l/y'
is "a container writes, removes and renames the image's files" 'w|user.rach2="w"|no r2|y' \
    "$(docker exec dk-cow /bin/busybox sh -c 'b=/bin/busybox
        c=$($b cat /l/d/b)
        a=$($b getfattr -n user.rach2 /l/d/b | $b grep "^user")
        r=$($b ls /l/r2 2> /dev/null || echo no r2)
        echo "$c|$a|$r|$($b ls /l | $b grep "^[xy]$")"')"
is "docker diff lists them" "C /l C /l/d C /l/d/b D /l/r2 D /l/x A /l/y" \
    "$(docker diff dk-cow | grep ' /l' | sort -k2 | xargs)"
is "and the image keeps its own" "$want" "$(layers dk:layers)"
docker rm -f dk-cow > /dev/null

# kept: whether the previous image and the volume are whole.
kept() {
    [ "$(docker run --rm --network none dk:prev /bin/busybox cat /www/index.html)" = previous ] &&
        [ "$(docker run --rm --network none -v dk-vol:/v "$img" /bin/busybox sha256sum /v/data)" = "$vol" ] &&
        echo whole
}

# An image of 192 MiB, saved and removed, for the loads below.
printf 'FROM %s\nRUN ["/bin/busybox", "sh", "-c", "%s"]\n' "$img" \
    '/bin/busybox head -c 201326592 /dev/urandom > /big && /bin/busybox sha256sum /big > /big.sum' \
    > /run/dk-big/Dockerfile
cost build-192MiB docker build --provenance=false -t dk:big /run/dk-big
is "a build of 192 MiB" 0 "$?"
cost start-192MiB docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum
is "its container reads its file whole" 0 "$?"
docker save dk:big -o /run/dk-big.tar
cost remove-192MiB sh -c 'docker image rm dk:big && docker builder prune -af'
cost load-192MiB docker load -i /run/dk-big.tar
is "docker load" 0 "$?"
docker image rm dk:big > /dev/null

# A load killed while it unpacks, past its 192 MiB of content, and the
# daemons started again. containerd keeps what the load wrote under a lease
# for 8 hours, which docker image prune ends.
used_now() {
    df -k --output=used "$D" | tail -1 | tr -d ' '
}
b0=$(used_k)
is "no image dk:big before the load" "" "$(docker image ls -q dk:big)"
dockerd=$(show docker MainPID)
containerd=$(show containerd MainPID)
docker load -i /run/dk-big.tar > /dev/null 2>&1 &
load=$!
until_up '[ $(($(used_now) - b0)) -ge 225280 ] || ! kill -0 $load'
is "the load passes 220 MiB and is cut short" "past running" \
    "$([ $(($(used_now) - b0)) -ge 225280 ] && echo past) $(kill -0 "$load" 2> /dev/null && echo running)"
systemctl kill -s KILL docker.service containerd.service
is "systemctl kill" 0 "$?"
until_ok '! kill -0 "$dockerd" && ! kill -0 "$containerd"'
is "dockerd and containerd die" "0 dead" \
    "$? $(kill -0 "$dockerd" 2> /dev/null || kill -0 "$containerd" 2> /dev/null || echo dead)"
wait "$load"
loaded=$?
is "the load ends with its daemon, unfinished" failed "$([ "$loaded" -ne 0 ] && echo failed)"
measure "killed load: kib=$(($(used_k) - b0))"
systemctl restart containerd docker
is "systemctl restart containerd docker" 0 "$?"
until_up 'docker info'
is "after the killed load the previous image and the volume are whole" whole "$(kept)"
if [ -n "$(docker image ls -q dk:big)" ]; then
    is "what the killed load left runs whole" 0 \
        "$(docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum > /dev/null; echo $?)"
fi
docker load -i /run/dk-big.tar > /dev/null
is "the load again" 0 "$?"
is "and its image runs whole" 0 "$(docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum > /dev/null; echo $?)"
docker image rm dk:big > /dev/null
docker image prune -f > /dev/null
measure "after the killed load, removal and prune: kib=$(($(used_k) - b0))"
is "docker image prune frees what the killed load left" yes \
    "$([ $(($(used_k) - b0)) -le 4096 ] && echo yes)"

# The store filled to its reserve, which rach2-containers(8) asks to keep:
# 5% of the file system, or 1 GiB when that is more.
if [ "${FILL:-yes}" != no ]; then
    b0=$(used_k)
    size=$(df -k --output=size "$D" | tail -1 | tr -d ' ')
    reserve=$((size / 20 > 1048576 ? size / 20 : 1048576))
    fill dk-fill $(($(avail_k) - reserve))
    measure "at the reserve: avail_kib=$(avail_k) free_kib=$(free_k) reserve_kib=$reserve"
    is "the store is at its reserve" yes "$([ $(($(avail_k) - reserve)) -le 4096 ] && echo yes)"
    cost load-at-reserve docker load -i /run/dk-big.tar
    is "a load within the reserve" 0 "$?"
    is "and its image runs whole" 0 \
        "$(docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum > /dev/null; echo $?)"
    docker image rm dk:big > /dev/null

    # Past it, with 288 MiB left that root may write, room for the image's
    # content and not for its unpacking: Docker keeps the content, reports
    # that it could not unpack it, and exits 0, and what was there before is
    # whole.
    fill dk-full $(($(free_k) - 294912))
    docker load -i /run/dk-big.tar > /run/dk-full.log 2>&1
    is "a load past the free space cannot unpack for want of space" 1 \
        "$(grep 'Error unpacking image' /run/dk-full.log | grep -c 'no space left on device')"
    measure "failed load: free_kib=$(free_k)"
    is "the daemons answer" 0 "$(docker info > /dev/null 2>&1; echo $?)"
    is "the volume's data is whole" "$(echo "$vol" | cut -d' ' -f1)" \
        "$(sha256sum "$D/containers/docker/volumes/dk-vol/_data/data" | cut -d' ' -f1)"
    systemctl restart containerd docker
    until_up 'docker info'
    rm -f "$D"/dk-full.* "$D"/dk-fill.*
    is "with room again the previous image and the volume are whole" whole "$(kept)"
    is "and the image the load kept unpacks and runs whole" 0 \
        "$(docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum > /dev/null; echo $?)"
    docker image rm dk:big > /dev/null 2>&1
    docker image prune -f > /dev/null
    measure "after the failed load, removal and prune: kib=$(($(used_k) - b0))"
    is "docker image prune frees what the failed load left" yes \
        "$([ $(($(used_k) - b0)) -le 4096 ] && echo yes)"
    docker load -i /run/dk-big.tar > /dev/null
    is "and the load then succeeds" 0 \
        "$(docker run --rm --network none dk:big /bin/busybox sha256sum -c /big.sum > /dev/null; echo $?)"
fi

docker image rm dk:big dk:prev dk:layers "$img" > /dev/null
docker builder prune -af > /dev/null
docker volume rm dk-vol > /dev/null
is "docker leaves no container, image or volume" "" \
    "$(docker ps -aq; docker image ls -q; docker volume ls -q)"
measure "store after: kib=$(($(used_k) - base_k)) inodes=$(($(inodes) - base_i))"
kill "$registry"
wait "$registry" 2> /dev/null
rm -rf /run/dk-registry /run/dk-registry.log /run/dk-build /run/dk-big /run/dk-big.tar \
    /run/dk-layers /run/dk-layers.tar \
    /run/dk-peak /run/dk-cache.log /run/dk-full.log "$DOCKER_CONFIG"
