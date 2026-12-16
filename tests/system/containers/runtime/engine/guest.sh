#!/usr/bin/env bash
# Containers through Docker and containerd on native snapshots, with no
# network: a run's output and status, exec with input and a terminal, the
# daemons' restarts under a running container, a named volume, a build, and
# what each leaves behind. check.py puts lib.sh before it.
# shellcheck disable=SC2016 # until_ok expands its argument itself

F=/etc/rach2/docker-fixture
export DOCKER_HOST=unix:///run/docker.sock DOCKER_CONFIG=/run/engine-docker
mkdir -p "$DOCKER_CONFIG" /run/engine-build

# ctr ARGS: containerd's client in a namespace of this script's own.
ctr() {
    command ctr -n engine "$@"
}

# task_state ID: the state ctr lists for the task ID.
task_state() {
    ctr task ls | awk -v id="$1" '$1 == id { print $3 }'
}

# shim_of ID: the process of the shim that holds the task ID.
shim_of() {
    pgrep -f "containerd-shim-runc-v2 -namespace engine -id $1( |\$)"
}

# restart UNIT: restart the daemon of UNIT, and check that systemd says the
# restart succeeded and that a new invocation of the unit runs.
restart() {
    local before
    before=$(show "$1" InvocationID)
    systemctl restart "$1"
    is "systemctl restart $1" 0 "$?"
    is "a new invocation of $1 runs" "new active" \
        "$([ -n "$before" ] && [ "$(show "$1" InvocationID)" != "$before" ] && echo new) $(show "$1" ActiveState)"
}

# The fixture's registry on loopback, which serves the pinned image.
python3 "$F/registry.py" 127.0.0.1 /run/engine-registry "$F/busybox" \
    > /run/engine-registry.log 2>&1 &
registry=$!
until [ -s /run/engine-registry ] || ! kill -0 "$registry" 2> /dev/null; do
    sleep 0.2
done
read -r port pin < /run/engine-registry
is "the registry serves the pinned image" "$(cat "$F/digest")" "$pin"
img=127.0.0.1:$port/fixture@$pin

# Docker.
is "Docker's storage and groups" "native systemd 2" \
    "$(docker info -f '{{.Driver}} {{.CgroupDriver}} {{.CgroupVersion}}')"
docker pull -q "$img" > /dev/null
is "docker pull" 0 "$?"
said=$(docker run --rm --network none "$img" /bin/busybox sh -c 'echo hello; exit 5')
is "docker run's output and status" "hello 5" "$said $?"

# The volume's value is written once, by docker exec, so that a container
# that started on an empty volume could not show it.
saved=$(cat /proc/sys/kernel/random/uuid)
docker volume create engine-vol > /dev/null
docker run -d --name engine-srv --network none --restart unless-stopped \
    -v engine-vol:/state "$img" /bin/busybox sleep 100000 > /dev/null
until_ok 'docker exec engine-srv /bin/busybox true'
is "the container's process 1 is its command" "/bin/busybox sleep 100000 " \
    "$(docker exec engine-srv /bin/busybox cat /proc/1/cmdline | tr '\0' ' ')"
docker exec engine-srv /bin/busybox sh -c "echo $saved > /state/value"
is "docker exec writes the volume" 0 "$?"
is "docker exec reads the volume" "$saved" "$(docker exec engine-srv /bin/busybox cat /state/value)"
said=$(printf 'echo typed\nexit 3\n' | docker exec -i engine-srv /bin/busybox sh)
is "docker exec -i takes input" "typed 3" "$said $?"
is "docker exec -t has a terminal" /dev/pts/0 \
    "$(docker exec -t engine-srv /bin/busybox tty | tr -d '\r')"
started=$(docker inspect -f '{{.State.StartedAt}}' engine-srv)
restart docker
until_ok '[ "$(docker inspect -f "{{.State.Running}}" engine-srv)" = true ]'
is "the restart policy starts the container after dockerd's restart" again \
    "$([ "$(docker inspect -f '{{.State.StartedAt}}' engine-srv)" != "$started" ] && echo again)"
is "the volume keeps its data" "$saved" "$(docker exec engine-srv /bin/busybox cat /state/value)"
docker rm -f engine-srv > /dev/null
is "docker rm -f leaves no process" "" "$(pgrep -f 'sleep 100000')"
is "a new container reads the named volume" "$saved" \
    "$(docker run --rm --network none -v engine-vol:/state "$img" /bin/busybox cat /state/value)"
docker volume rm engine-vol > /dev/null
is "docker volume rm removes it" "" "$(docker volume ls -q -f name=engine-vol)"

printf 'FROM %s\nRUN ["/bin/busybox", "sh", "-c", "echo built > /built"]\n' "$img" \
    > /run/engine-build/Dockerfile
docker build -q --network none --provenance=false -t engine:built /run/engine-build > /dev/null
is "docker build on native snapshots" 0 "$?"
is "the image has what its step wrote" built \
    "$(docker run --rm --network none engine:built /bin/busybox cat /built)"
docker image rm engine:built "$img" > /dev/null
is "docker leaves no container" "" "$(docker ps -aq)"

# containerd.
ctr image pull --local --snapshotter native --plain-http "$img" > /dev/null
is "ctr pull onto native snapshots" 0 "$?"
said=$(ctr run --snapshotter native --rm "$img" c1 /bin/busybox sh -c 'echo hello; exit 5')
is "ctr run's output and status" "hello 5" "$said $?"
ctr run --snapshotter native -d "$img" c2 /bin/busybox sleep 100001
is "a task runs" RUNNING "$(task_state c2)"
pid=$(ctr task ls | awk '$1 == "c2" { print $2 }')
shim=$(shim_of c2)
is "a shim holds it" 1 "$(printf '%s\n' "$shim" | grep -c .)"
is "ctr exec runs in the task" inside "$(ctr task exec --exec-id e1 c2 /bin/busybox echo inside)"
said=$(printf 'echo typed\nexit 4\n' | ctr task exec --exec-id e2 c2 /bin/busybox sh)
is "ctr exec takes input" "typed 4" "$said $?"
# ctr's resize of the terminal may come after so short a command has ended,
# and its complaint follows on the terminal.
is "ctr exec -t has a terminal" /dev/pts/0 \
    "$(script -qec 'ctr -n engine task exec -t --exec-id e3 c2 /bin/busybox tty' /dev/null |
        sed -n 1p | tr -d '\r')"
restart containerd
is "the task and its shim outlive containerd's restart" "RUNNING $pid $shim" \
    "$(task_state c2) $(ctr task ls | awk '$1 == "c2" { print $2 }') $(shim_of c2)"
is "ctr exec after the restart" after "$(ctr task exec --exec-id e4 c2 /bin/busybox echo after)"
ctr task kill -s KILL c2
until_ok '[ "$(task_state c2)" = STOPPED ]'
is "the killed task's status" 1 "$(ctr task delete c2 2>&1 | grep -c 'exit code 137')"
is "its shim ends with it" "" "$(shim_of c2)"
ctr container rm c2
ctr image rm "$img" > /dev/null
is "ctr leaves nothing" "" "$(ctr container ls -q; ctr task ls -q; ctr image ls -q)"

kill "$registry"
wait "$registry" 2> /dev/null
rm -rf /run/engine-registry /run/engine-registry.log /run/engine-build "$DOCKER_CONFIG"
