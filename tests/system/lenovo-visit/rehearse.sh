#!/bin/sh
# Rehearse GRUB's one-shot boots and the return on a disposable disk on WSL.
# Usage: rehearse.sh PAYLOAD NEW-RUN-DIRECTORY [ROW...]
# This drives the boot and return. The visit document gives the interactive
# checks and the parts that need the Lenovo. Logs are kept in the run directory.
# RACH2_VISIT_BASE can name an earlier run's immutable disk for this payload.
# RACH2_VISIT_WORKLOADS=1 also runs the pressure, Docker, desktop, toolchain
# and batch application checks. RACH2_VISIT_RDP_PROBE names the independent
# client built on this host, for the private desktop check. The row user-test,
# which the payload of build.sh's row of that name has and the default rows
# leave out, runs the user test's prepare.sh lenovo on its trial root, which
# needs the network, and starts the root again by the restart it arms.

set -eu
cd "$(dirname "$0")/../../.."
[ "$#" -ge 2 ] || {
    echo 'usage: rehearse.sh PAYLOAD NEW-RUN-DIRECTORY [ROW...]' >&2
    exit 2
}
payload=$(cd "$1" && pwd)
out=$2
shift 2
here=$PWD/tests/system/lenovo-visit
driver=$PWD/tests/system/installed-desktop/run.sh

if [ "$#" -eq 0 ]; then set -- pressure console services desktop rdp everyday ide graphics-apps; fi
for row do
    case $row in
        pressure|console|services|desktop|rdp|everyday|ide|graphics-apps|user-test) ;;
        *) echo "visit: unknown row: $row" >&2; exit 2 ;;
    esac
done

when=$(date +%s)
if [ -n "${RACH2_VISIT_BASE:-}" ]; then
    base=$(cd "$RACH2_VISIT_BASE" && pwd)
    cmp "$base/commit" "$payload/commit"
    mkdir "$out"
else
    sh "$here/qemu-disk.sh" "$payload" "$out"
    base=$(cd "$out" && pwd)
fi
out=$(cd "$out" && pwd)
export RACH2_DESKTOP="$out/state"
export RACH2_DESKTOP_DISK="$base/installed.disk"
export RACH2_DESKTOP_GRUB=1
export RACH2_DESKTOP_SOUND=none
trial=/data/trial/visit
spec=/dev/disk0p5
guest=$trial/tests/system/lenovo-visit/guest.sh
load=
workloads=${RACH2_VISIT_WORKLOADS:-0}

# close: end this run's guest on exit, preserving its serial log.
# shellcheck disable=SC2329 # called by the exit trap
close()
{
    if [ -S "$RACH2_DESKTOP/qmp" ]; then
        python3 - "$RACH2_DESKTOP/qmp" <<'PY'
import socket
import sys

with socket.socket(socket.AF_UNIX) as qmp:
    try:
        qmp.settimeout(5)
        qmp.connect(sys.argv[1])
        qmp.sendall(b'{"execute":"qmp_capabilities"}\n{"execute":"quit"}\n')
        while qmp.recv(4096):
            pass
    except (ConnectionError, FileNotFoundError):
        pass
PY
    fi
    if [ -n "$load" ]; then
        wait "$load" || :
    fi
    if [ ! -S "$RACH2_DESKTOP/qmp" ]; then
        rm -f "$RACH2_DESKTOP/disk.qcow2"
    fi
}
trap close EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# remote: pass a command to this QEMU guest.
remote()
{
    sh "$driver" ssh "$@"
}

# start: limit the host's wait for SSH if the guest loses its network or hangs.
start()
{
    timeout 150 sh "$driver" start
}

# units UNIT...: wait for startup to finish before judging the requested units.
units()
{
    remote "systemctl is-system-running --wait || {
            systemctl --failed --no-legend
            exit 1
        }
        status=0
        for unit in $*; do
            systemctl is-active \"\$unit\" || status=1
        done
        exit \"\$status\""
}

# test_login: check the independent development account's remote session.
test_login()
{
    port=$(cat "$RACH2_DESKTOP/port")
    (umask 077 && cp krffs/rach2_test_ed25519 "$RACH2_DESKTOP/test-key")
    # The remote login shell expands the session ID.
    # shellcheck disable=SC2016
    ssh -F /dev/null -i "$RACH2_DESKTOP/test-key" -p "$port" \
        -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o LogLevel=ERROR test@127.0.0.1 '
            set -e
            test "$(id -un)" = test
            test "$(loginctl show-session "$XDG_SESSION_ID" -P Name)" = test
            test "$(loginctl show-session "$XDG_SESSION_ID" -P Remote)" = yes
            echo "visit: development SSH login passed"
        '
}

# pressure: run the load while checking independent SSH connections.
pressure()
{
    status=0
    timeout 270 sh "$driver" ssh "mkdir -p /sys/fs/cgroup &&
        { mountpoint -q /sys/fs/cgroup || mount -t cgroup2 none /sys/fs/cgroup; } &&
        sh '$trial/tests/system/lenovo-visit/pressure.sh'" > "$out/pressure.log" 2>&1 &
    load=$!
    sample=0
    while [ "$sample" -lt 20 ]; do
        if timeout 10 sh "$driver" ssh true; then
            printf 'visit: pressure: ssh %s passed\n' "$sample"
        else
            printf 'visit: pressure: ssh %s failed\n' "$sample"
            status=1
        fi
        sample=$((sample + 1))
        sleep 10
    done
    wait "$load" || status=1
    load=
    cat "$out/pressure.log"
    grep -qx 'press: PASS' "$out/pressure.log" || status=1
    return "$status"
}

# restart COMMAND: wait for QEMU's -no-reboot exit, then save this boot's log.
restart()
{
    remote "$1" || [ "$?" -eq 255 ]
    # shellcheck disable=SC2016 # the inner shell expands it
    timeout 120 sh -c 'while [ -S "$1" ]; do sleep 1; done' visit "$RACH2_DESKTOP/qmp"
    cp "$RACH2_DESKTOP/serial.log" "$out/$2.serial"
    : > "$RACH2_DESKTOP/pid"
}

printf 'visit: staged in %s s\n' "$(($(date +%s) - when))"
start
remote 'bootctl status && grep -q " /data ext[234] " /proc/mounts'
remote "cat > '$trial/release.kernel'" < "$base/release.kernel"
remote "cat > '$trial/menu.before'" < "$base/menu.before"
# Repeat a fixed check without rebuilding an unchanged disk and generation.
if [ -n "${RACH2_VISIT_BASE:-}" ]; then
    git -c tar.umask=0022 archive HEAD tests/system/lenovo-visit \
        tests/system/installed-desktop/trial.sh | remote "tar -xf - -C '$trial'"
fi
remote 'bootctl fallback && bootctl env saved_entry fallback'

result=0
for row do
    when=$(date +%s)
    if [ "$row" = pressure ]; then
        hash=pressure
    else
        hash=$(cat "$payload/$row.sha256")
        actual=$(remote "sha256sum '$trial/r/$hash'")
        [ "${actual%% *}" = "$hash" ]
    fi
    printf 'visit: %s: arm\n' "$row"
    remote "sh '$trial/tests/system/lenovo-visit/arm.sh' '$spec' '$hash' '$trial/kernel'"
    restart reboot "$row-fallback"
    start
    if [ "$row" = pressure ]; then
        remote "grep -qw rach2.slot=candidate /proc/cmdline && test ! -e /run/current-system"
        control=bootctl reboot=reboot
    else
        remote "grep -w 'rach2.slot=trialroot' /proc/cmdline && test \"\$(readlink -f /run/current-system)\" = '$(cat "$payload/$row.generation")'"
        control=rach2-bootctl reboot='systemctl reboot'
    fi
    case $row in
        pressure)
            if [ "$workloads" = 1 ]; then pressure || result=1; fi
            ;;
        console)
            remote "bash '$guest' console /run/console" > "$out/$row.check" 2>&1 || result=1
            test_login >> "$out/$row.check" 2>&1 || result=1
            ;;
        services)
            units containerd docker tailscaled > "$out/$row.check" 2>&1 || result=1
            if [ "$workloads" = 1 ]; then
                remote "bash '$guest' docker /run/docker-check" >> "$out/$row.check" 2>&1 || result=1
                remote 'tar -cf - -C /run docker-check' > "$out/docker.tar"
            fi
            ;;
        desktop|everyday|ide|graphics-apps)
            units desktop-greeter > "$out/$row.check" 2>&1 || result=1
            if [ "$workloads" = 1 ]; then
                case $row in
                    desktop)
                        remote "RACH2_TRIAL_RENDERER=llvmpipe bash '$guest' desktop /run/desktop-check" \
                            < krffs/rach2_test_password >> "$out/$row.check" 2>&1 || result=1
                        remote 'tar -cf - -C /root trial' > "$out/desktop.tar"
                        ;;
                    everyday)
                        status=0
                        remote "bash '$guest' capacity /run/refusal 9999999" \
                            > "$out/capacity-refusal.log" 2>&1 || status=$?
                        if [ "$status" -ne 1 ] || grep -qx INSTALLED "$out/capacity-refusal.log" ||
                            ! grep -q ': refused$' "$out/capacity-refusal.log"; then
                            result=1
                        fi
                        cat "$out/capacity-refusal.log" >> "$out/$row.check"
                        remote "bash '$guest' capacity /run/capacity 1024" \
                            >> "$out/$row.check" 2>&1 || result=1
                        ;;
                    ide)
                        remote "bash '$guest' toolchains /run/toolchains" \
                            >> "$out/$row.check" 2>&1 || result=1
                        remote 'tar -cf - -C /run toolchains' > "$out/toolchains.tar"
                        remote "bash '$guest' desktop /run/desktop-login login" \
                            < krffs/rach2_test_password >> "$out/$row.check" 2>&1 || result=1
                        for app in idea clion rider unityhub; do
                            case $app in
                                idea) title='IntelliJ IDEA User Agreement' ;;
                                clion) title='CLion User Agreement' ;;
                                rider) title='JetBrains Rider User Agreement' ;;
                                unityhub) title='Unity Hub 4.0.3' ;;
                            esac
                            remote "bash '$guest' ide_window /run/ide-$app '$app' '$title'" \
                                >> "$out/$row.check" 2>&1 || result=1
                        done
                        remote "bash '$guest' unity /run/unity" >> "$out/$row.check" 2>&1 || result=1
                        remote 'tar -cf - -C /run ide-idea ide-clion ide-rider ide-unityhub unity' \
                            > "$out/ide-desktop.tar"
                        ;;
                    graphics-apps)
                        remote "bash '$guest' java_and_blender /run/graphics-apps" \
                            >> "$out/$row.check" 2>&1 || result=1
                        remote "bash '$guest' desktop /run/desktop-login login" \
                            < krffs/rach2_test_password >> "$out/$row.check" 2>&1 || result=1
                        remote "bash '$guest' prism /run/prism" >> "$out/$row.check" 2>&1 || result=1
                        remote "bash '$guest' eevee /run/eevee llvmpipe" \
                            >> "$out/$row.check" 2>&1 || result=1
                        remote 'tar -cf - -C /run graphics-apps prism eevee' > "$out/graphics-apps.tar"
                        ;;
                esac
            fi
            ;;
        user-test)
            # rdpd waits for the certificate that prepare.sh makes.
            if {
                units desktop-greeter docker tailscaled &&
                    remote 'grep -qx lenovo /etc/user-test' &&
                    prepared=$(date +%s) &&
                    sh tests/fixtures/user-test/prepare.sh lenovo sh "$driver" ssh &&
                    echo "visit: user-test: prepared in $(($(date +%s) - prepared)) s" &&
                    remote "rach2-bootctl status | grep -qx 'bootctl: next_entry: candidate'"
            } > "$out/$row.check" 2>&1; then
                # The restart the tester makes, which must start the same root.
                again=$(date +%s)
                restart 'systemctl reboot' "$row-again"
                start
                echo "visit: user-test: the restart answered SSH in $(($(date +%s) - again)) s" \
                    >> "$out/$row.check"
                remote 'test -e /run/current-system' || control=bootctl reboot=reboot
                # shellcheck disable=SC2016 # the guest's shell expands it
                {
                    remote "grep -w 'rach2.slot=trialroot' /proc/cmdline &&
                        test \"\$(readlink -f /run/current-system)\" = '$(cat "$payload/$row.generation")'" &&
                        units desktop-greeter rdpd docker &&
                        remote 'for u in desktop second test; do
                                now=$(getent shadow $u | cut -d: -f2) &&
                                    kept=$(cat /root/user-test/$u) &&
                                    test -n "$now" && test "$now" = "$kept" || {
                                    echo "visit: user-test: the password of $u was not kept"
                                    exit 1
                                }
                            done && echo "visit: user-test: the restart kept the passwords"' &&
                        remote "rach2-bootctl status | grep -qxF 'bootctl: next_entry: empty (a trial was consumed)'" &&
                        echo 'visit: user-test: the restart started the trial root again'
                } >> "$out/$row.check" 2>&1 || result=1
            else
                result=1
            fi
            ;;
        rdp)
            units desktop-greeter rdpd > "$out/$row.check" 2>&1 || result=1
            if [ -n "${RACH2_VISIT_RDP_PROBE:-}" ]; then
                python3 -B -I "$here/rdp-check.py" "$RACH2_VISIT_RDP_PROBE" "$RACH2_DESKTOP" \
                    >> "$out/$row.check" 2>&1 || result=1
            fi
            ;;
    esac
    if [ -f "$out/$row.check" ]; then cat "$out/$row.check"; fi
    remote "$control config '$trial/menu.before'"
    restart "$reboot" "$row"
    if ! grep -q 'shutdown: root: unmounted' "$out/$row.serial"; then
        printf 'visit: %s: clean root unmount missing\n' "$row"
        result=1
    fi
    start
    remote "grep -qw rach2.slot=fallback /proc/cmdline && test ! -e /run/current-system &&
        mv /data/home '$trial/home-$row' && mkdir /data/home"
    printf 'visit: %s: returned in %s s\n' "$row" "$(($(date +%s) - when))"
done

when=$(date +%s)
remote "bootctl kernel '$trial/release.kernel'"
restart reboot restore
start
remote 'bootctl commit && bootctl fallback && bootctl status'
RACH2_MEASURE_SLOT=candidate RACH2_MEASURE_KERNEL="$base/release.kernel" \
    sh tools/dev/machine_identity.sh "$out/restored-slots" sh "$driver" ssh
wanted=$(sha256sum "$base/release.kernel" | cut -d ' ' -f 1)
grep -qx "machine-identity: sha256: fallback $wanted" "$out/restored-slots"
restart 'poweroff -f' finished
printf 'visit: release restored in %s s\n' "$(($(date +%s) - when))"
exit "$result"
