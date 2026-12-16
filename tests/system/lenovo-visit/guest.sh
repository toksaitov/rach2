#!/usr/bin/env bash
# Run one check in an expendable Lenovo trial root. Each check has its own
# status and log; the host can collect evidence and return after a failure.
# Usage: guest.sh CHECK NEW-LOG-DIRECTORY [ARG...]

set -eu
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
test "$#" -ge 2
check=$1 out=$2
shift 2
mkdir "$out"
out=$(cd "$out" && pwd)

# inside COMMAND...: run in test's graphical session and wait for its status.
inside()
{
    systemd-run --quiet --user --machine=test@ --pipe --wait --collect -- \
        /run/current-system/sw/bin/bash -lc 'exec "$@"' visit "$@"
}

# account USER COMMAND...: run a batch proof without the SSH root's session.
account()
{
    local user=$1
    shift
    # The SDK can keep a compiler server after the build. It needs no
    # copy of the reporter's SSH descriptor.
    env -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u XDG_SESSION_ID \
        runuser -u "$user" -- "$@" 3>&-
}

# console: check systemd and its services, then a restart and the journal.
console()
{
    test "$(cat /proc/1/comm)" = systemd
    systemctl is-system-running --wait
    local unit first
    for unit in console-getty sshd systemd-udevd systemd-logind; do
        systemctl is-active "$unit"
    done
    unit=rach2-visit-restart
    systemd-run --unit="$unit" --property=Type=oneshot --remain-after-exit \
        /run/current-system/sw/bin/echo RACH2-VISIT-START
    first=$(systemctl show "$unit" -P InvocationID)
    systemctl restart "$unit"
    test "$first" != "$(systemctl show "$unit" -P InvocationID)"
    journalctl --sync
    test "$(journalctl -b -u "$unit" -o cat | grep -xc RACH2-VISIT-START)" = 2
}

# docker_checks: keep the workload and cleanup results separately.
docker_checks()
{
    local test_name status=0
    systemctl is-system-running --wait
    systemctl is-active containerd docker tailscaled
    tailscale status || test "$?" -eq 1
    ip route show table 52 || :
    df -Pk /data
    sh /etc/rach2/docker-fixture/prove.sh > "$out/prove.log" 2>&1 || status=1
    grep -qx 'docker-proof: removal passed' "$out/prove.log" || status=1
    for test_name in docker network; do
        FILL=no bash -c '. "$1"; . "$2"' visit \
            "$tree/tests/system/systemd/lib.sh" \
            "$tree/tests/system/containers/$test_name/guest.sh" \
            > "$out/$test_name.log" 2>&1 || status=1
        if grep -q '^bad:' "$out/$test_name.log"; then status=1; fi
    done
    case $(grep -c '^ok:' "$out/docker.log") in 40|41) ;; *) status=1 ;; esac
    test "$(grep -c '^ok:' "$out/network.log")" -eq 26 || status=1
    grep -q '^measure: store after' "$out/docker.log" || status=1
    test -z "$(docker ps -aq; docker image ls -q; docker volume ls -q)" || status=1
    printf '%s\n' bridge host none > "$out/networks.expected"
    docker network ls --format '{{.Name}}' | sort > "$out/networks"
    cmp "$out/networks.expected" "$out/networks" || status=1
    journalctl -b -u docker -u containerd -p err --no-pager > "$out/journal"
    return "$status"
}

# desktop: run the hardware trial with the development password on stdin.
desktop()
{
    local password
    IFS= read -r password
    bash "$tree/tests/system/installed-desktop/trial.sh" "$password" "$@"
}

# record_store: show disk and memory use and the installed package sizes.
record_store()
{
    local system
    system=$(readlink -f /run/current-system)
    df -Pk /data
    free -m
    nix path-info -Sh "$system"
    nix-store -qR "$system" | grep -E -- "$1" | xargs -r nix path-info -Sh
}

# capacity RESERVE: try the packaged closure's space check without a fetch.
capacity()
{
    local system
    system=$(readlink -f /run/current-system)
    sh "$tree/tools/nix/space.sh" -r "$1" "$system" -- echo INSTALLED
}

# toolchains: run the IDE projects and pip as the development account.
toolchains()
{
    local ide status=0
    record_store '-(idea|clion|rider|unityhub)-[0-9].*-upstream$'
    for ide in idea clion rider; do
        account test sh "$tree/nix/apps/jetbrains/prove-toolchains.sh" "$ide" \
            > "$out/$ide.log" 2>&1 || status=1
        grep -qx "ide-proof: $ide builds and runs both revisions" "$out/$ide.log" || status=1
    done
    account test sh "$tree/nix/python/prove.sh" > "$out/pip.log" 2>&1 || status=1
    grep -qx 'pip-proof: interpreter, file and index wheels, upgrade, removal and recreation passed' \
        "$out/pip.log" || status=1
    return "$status"
}

# ide_window PROGRAM TITLE [AFTER]: inspect the window without accepting terms.
# AFTER gives the seconds from launch to the memory sample.
ide_window()
(
    local app=$1 title=$2 unit=visit-$1 after=${3:-0} panel probe started remaining
    probe=$tree/tests/native/deskprobe.py
    panel=$(pgrep -ou test xfce4-panel)
    trap 'systemctl --user --machine=test@ stop "$unit" || :' EXIT
    started=$(date +%s)
    systemd-run --quiet --user --machine=test@ --unit="$unit" --collect \
        -p ExitType=cgroup -- /run/current-system/sw/bin/bash -lc 'exec "$@"' visit "$app"
    while systemctl --user --machine=test@ is-active --quiet "$unit"; do
        python3 "$probe" run "$panel" python3 "$probe" toplevels > "$out/windows"
        if grep -F "$title" "$out/windows"; then
            remaining=$((after - $(date +%s) + started))
            if [ "$remaining" -gt 0 ]; then
                sleep "$remaining"
                python3 "$probe" run "$panel" python3 "$probe" toplevels > "$out/windows"
                grep -F "$title" "$out/windows"
            fi
            ps -u test -o pid,rss,etimes,comm --sort=-rss > "$out/processes"
            cat "$out/processes"
            exit 0
        fi
        sleep 1
    done
    exit 1
)

# unity: record the editor's required space and the session renderer.
unity()
{
    # shellcheck disable=SC2016 # the inner shell expands it
    inside bash -c '
        mkdir -p ~/unity/editors ~/unity/downloads ~/unity/projects &&
            sh "$1" ~/unity/editors ~/unity/downloads ~/unity/projects
    ' visit "$tree/nix/apps/unity/check-editor.sh"
}

# java_and_blender: prove both JDKs as each account and Blender in batch mode.
java_and_blender()
{
    local user version status=0
    record_store '-(chatgpt|claude-desktop|blender|prism-launcher)-[0-9].*-upstream$|-temurin-'
    for user in test desktop; do
        for version in 8 25; do
            local spec=$version
            [[ $version != 8 ]] || spec=1.8
            account "$user" "with-java$version" python3 "$tree/nix/apps/java/prove.py" "$spec" \
                > "$out/java-$user-$version.log" 2>&1 || status=1
            grep -qx "java-proof: $spec: compile, run and debug passed" \
                "$out/java-$user-$version.log" || status=1
        done
    done
    account test sh "$tree/nix/apps/blender/prove.sh" > "$out/blender.log" 2>&1 || status=1
    grep -qx 'blender-proof: save, reopen and cpu render passed' "$out/blender.log" || status=1
    return "$status"
}

# eevee: save the renderer and render the startup scene in the desktop session.
eevee()
(
    local dir renderer=${1:-HD Graphics}
    inside glxinfo -B > "$out/glxinfo"
    grep 'OpenGL renderer.*' "$out/glxinfo" | grep -F "$renderer"
    dir=$(runuser -u test -- mktemp -d /tmp/rach2-eevee.XXXXXX)
    trap 'runuser -u test -- rm -rf "$dir"' EXIT
    inside blender -b --factory-startup -E BLENDER_EEVEE_NEXT -o "$dir/eevee_####" -f 1 \
        > "$out/render" 2>&1
    grep '^Time:' "$out/render"
    grep '^Saved:' "$out/render"
)

# prism: run the AppImage mount, execution and unmount check in the session.
prism()
{
    inside sh "$tree/nix/apps/prism/prove.sh" appimage
}

# report: keep the log and status even if errexit ended the check.
report()
{
    status=$?
    trap - EXIT
    cat "$out/check.log" >&3
    printf '%s\n' "$status" > "$out/status"
    printf 'visit: %s: status %d\n' "$check" "$status" >&3
    exit "$status"
}

exec 3>&1 > "$out/check.log" 2>&1
trap report EXIT
case $check in
    console) console ;;
    desktop) desktop "$@" ;;
    capacity) capacity "$@" ;;
    docker) docker_checks ;;
    toolchains) toolchains ;;
    ide_window) ide_window "$@" ;;
    unity) unity ;;
    java_and_blender) java_and_blender ;;
    eevee) eevee "$@" ;;
    prism) prism ;;
    *) echo "visit: unknown guest check: $check" >&2; exit 2 ;;
esac
