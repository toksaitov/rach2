#!/bin/sh
# shellcheck disable=SC2016,SC2329 # guest commands; step calls the functions
# prove.sh: the proof of the install check in QEMU, on guest.sh's made-up
# system: runs in which every check holds, before and after a reboot, and a
# forced failure of each check, each run judged by the lines it must fail,
# all others passing.
#
#   sh prove.sh STATE
#
# STATE is scratch for the machine, the tailnet and the lists, which guest.sh
# makes anew. Each run prints `prove: NAME: PASS` or `prove: NAME: FAIL: WHY`
# and keeps installcheck's output in STATE/NAME.out. At the end the machine
# is switched off and STATE removed, unless a run failed, when it is kept.
# The exit status is 0 when every run passed, 1 when not, 2 for a usage
# error. It needs what guest.sh needs, and qemu-io.
#
#   hold, reboot      nothing fails, at once and after a reboot
#   forced            a file of the home changed in contents, mode, owner and
#                     time, one removed and one added; a file's mode in
#                     /var/lib/tailscale and a time in /var/lib/rdp; p5's size
#                     and the remote desktop's ~/.config/rdp-xfce in the list;
#                     swap at priority 5; zswap off at 10%; the four vm
#                     settings; the four services at oom_score_adj 0
#   stopped           rdpd and tailscaled stopped, the remote desktop's
#                     launcher found through rdpd's unit
#   listener          sshd on the remote desktop's port, rdpd stopped
#   down              `tailscale down`, which rewrites the state file
#   noswapcrypt       a boot with rach2.noswapcrypt
#   noaesni           a boot with rach2.noaesni
#   dataerror         /data's superblock with the error bit and a count of 1
#   restored          nothing fails, the superblock put back
#   apps              the home's menu entry Installcheck Notes removed and
#                     the profile's package installcheck-editor uninstalled,
#                     which takes its command and its menu entry, each named
#                     in a FAIL line; the entry Installcheck Links pointed at
#                     another command that the system has, which is named in
#                     no FAIL line
#   kept              nothing fails, on a list taken after those changes
#   logout            `tailscale logout`, which drops the node key
#
# Every run gives installcheck the commands of its programs file and those of
# the made-up system's three programs.

set -u
D=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 1 ] || {
    sed -n '/^#   sh prove.sh/p' "$0" | sed 's/^#  *//' >&2
    exit 2
}
mkdir -p "$1"
S=$(cd "$1" && pwd)
command -v qemu-io > /dev/null || {
    echo "prove: no qemu-io" >&2
    exit 1
}
failed=0 lines=''

g()
{
    c=$1
    shift
    sh "$D/guest.sh" "$c" "$S" "$@"
}
in_guest() { sh "$D/guest.sh" ssh "$S" "$1" < /dev/null; }
ic()
{
    sh "$D/installcheck.sh" "$1" -k "$S/machine/key" -p "$(cat "$S/machine/port")" -c "$S/programs" \
        "$S/$2" 127.0.0.1
}
step()
{
    echo "prove: $*"
    "$@" > "$S/steps.log" 2>&1 || {
        cat "$S/steps.log" >&2
        echo "prove: failed: $*" >&2
        sh "$D/guest.sh" down "$S" > /dev/null 2>&1
        exit 1
    }
}
reboot()
{
    sh "$D/guest.sh" down "$S" && sh "$D/guest.sh" up "$S" "$@"
}
before() { step ic before "$1"; }

# judge NAME LIST FAILS...: run `after` on LIST and pass when it fails the
# lines FAILS alone, its exit status agrees, and it prints as many checks as
# the first run did.
judge()
{
    name=$1 list=$2
    shift 2
    ic after "$list" > "$S/$name.out" 2>&1
    rc=$?
    got=$(sed -n 's/^installcheck: \([^:]*\): FAIL: .*/\1/p' "$S/$name.out" | sort | paste -sd , -)
    want=$(printf '%s\n' "$@" | sed '/^$/d' | sort | paste -sd , -)
    n=$(grep -c -E '^installcheck: [^:]+: (PASS|FAIL): ' "$S/$name.out")
    [ -n "$lines" ] || lines=$n
    why=''
    [ "$got" = "$want" ] || why="it failed [$got], where [$want]"
    [ "$n" -eq "$lines" ] || why="${why:+$why; }$n checks, where $lines"
    if [ -z "$want" ]; then
        [ "$rc" -eq 0 ] || why="${why:+$why; }exit $rc"
    else
        [ "$rc" -eq 1 ] || why="${why:+$why; }exit $rc"
    fi
    if [ -z "$why" ]; then
        echo "prove: $name: PASS"
    else
        echo "prove: $name: FAIL: $why"
        failed=$((failed + 1))
    fi
}

# named NAME TEXT...: fail the run NAME unless a FAIL line of its output holds
# each TEXT; a TEXT that begins with ! must be in none.
named()
{
    name=$1
    shift
    why=''
    for text in "$@"; do
        case $text in
            !*) ! grep -F -e "${text#!}" "$S/$name.out" | grep -q ': FAIL: ' || why="${why:+$why; }a FAIL line names ${text#!}" ;;
            *) grep -F -e "$text" "$S/$name.out" | grep -q ': FAIL: ' || why="${why:+$why; }no FAIL line names $text" ;;
        esac
    done
    if [ -z "$why" ]; then
        echo "prove: $name names: PASS"
    else
        echo "prove: $name names: FAIL: $why"
        failed=$((failed + 1))
    fi
}

# running: wait up to 60 s for Tailscale's backend to run.
running()
{
    in_guest 'for i in $(seq 60); do
        tailscale status --json 2> /dev/null | grep -q "\"BackendState\": \"Running\"" && exit 0
        sleep 1
    done; exit 1'
}

OOM="oom_score_adj of"
sh "$D/guest.sh" clean "$S" > /dev/null || exit 1
mkdir -p "$S"
: > "$S/.installcheck-guest"
{
    cat "$D/programs"
    echo 'installcheck-system Installcheck System'
    echo 'installcheck-editor Installcheck Editor'
    echo 'installcheck-viewer Installcheck Viewer'
} > "$S/programs"
step g disk
step g up
step g enrol
step g home
step g apps
before L1
judge hold L1
step reboot
judge reboot L1

cp -R "$S/L1" "$S/LB"
sed -e 's/^part 5 \([^ ]*\) \([0-9]*\) [0-9]*$/part 5 \1 \2 1/' \
    -e 's,^\(remote [^ ]*\) .*,\1 $HOME/.config/rdp-xfce,' "$S/L1/before" > "$S/LB/before"
step in_guest 'set -e
    h=$(getent passwd 1000 | cut -d: -f6)
    cd "$h"
    printf z >> work/d3/f3.dat
    chmod 600 work/d4/f4.dat
    chown 0 work/d5/f5.dat
    touch -d @1600000000 work/d6/f6.dat
    rm work/d7/f7.dat
    echo new > work/new.dat
    chmod 644 /var/lib/tailscale/test-ca.pem
    touch -d @1600000000 /var/lib/rdp/cert.pem
    swapoff /dev/disk/by-label/swap
    swapon -p 5 /dev/disk/by-label/swap
    echo N > /sys/module/zswap/parameters/enabled
    echo 10 > /sys/module/zswap/parameters/max_pool_percent
    sysctl -q -w vm.swappiness=60 vm.page-cluster=3 vm.watermark_scale_factor=10 vm.overcommit_memory=1
    for u in systemd-journald rdpd tailscaled sshd; do
        echo 0 > "/proc/$(systemctl show -p MainPID --value $u)/oom_score_adj"
    done'
judge forced LB home tailscale rdp partitions "remote desktop settings" swap zswap vm.swappiness vm.page-cluster \
    vm.watermark_scale_factor vm.overcommit_memory "$OOM systemd-journald" "$OOM rdpd" \
    "$OOM tailscaled" "$OOM sshd"

step reboot
step running
before L2
step in_guest 'systemctl stop rdpd tailscaled'
judge stopped L2 "$OOM rdpd" "$OOM tailscaled" tailscaled "remote desktop"
step in_guest 'systemctl start tailscaled'
step running
step in_guest 'exe=$(readlink -f "/proc/$(systemctl show -p MainPID --value sshd)/exe")
    systemd-run -q --unit=installcheck-listener "$exe" -D -p 3389 -f /etc/ssh/sshd_config
    sleep 2
    systemctl is-active -q installcheck-listener'
judge listener L2 "$OOM rdpd" "remote desktop"
step in_guest 'systemctl stop installcheck-listener && systemctl start rdpd && tailscale down'
judge down L2 tailscale "tailscale node key" tailscaled
step in_guest 'tailscale up --login-server=https://10.0.2.100 --hostname=installcheck --timeout=60s'

step reboot
step running
before L3
step reboot rach2.noswapcrypt
judge noswapcrypt L3 "swap encryption"
step reboot rach2.noaesni
judge noaesni L3 "swap encryption"

# The superblock's state, a 16-bit word at byte 58, and its error count, at
# byte 404, written in the machine's overlay while it is off.
step sh "$D/guest.sh" down "$S"
cp "$S/machine/disk.qcow2" "$S/machine/disk.qcow2.keep"
p6=$(sed -n 's/^part 6 [^ ]* \([0-9]*\) .*/\1/p' "$S/L3/before")
sb=$((p6 * 512 + 1024))
step qemu-io -f qcow2 -c "write -P 0x03 $((sb + 58)) 1" -c "write -P 0x01 $((sb + 404)) 1" \
    "$S/machine/disk.qcow2"
step g up
step running
judge dataerror L3 /data
step sh "$D/guest.sh" down "$S"
mv "$S/machine/disk.qcow2.keep" "$S/machine/disk.qcow2"
step g up
step running
judge restored L3

# The owner's programs. The changes are in the home, which fails with them.
before L4
step in_guest 'set -e
    u=$(getent passwd 1000 | cut -d: -f1)
    h=$(getent passwd 1000 | cut -d: -f6)
    rm "$h/.local/share/applications/installcheck-notes.desktop"
    sed -i "s/^Exec=.*/Exec=installcheck-system/" "$h/.local/share/applications/installcheck-links.desktop"
    su -l "$u" -c "nix-env -e installcheck-editor"'
judge apps L4 home menu profile programs
named apps "Installcheck Notes (installcheck-notes.desktop), no entry" \
    "Installcheck Editor (installcheck-editor.desktop), no entry" "lost: installcheck-editor-1.0" \
    "Installcheck Editor (installcheck-editor)" "!Installcheck Links" "!Installcheck Viewer"
grep -q '^menu: changed: installcheck-links.desktop: ' "$S/L4/differences" || {
    echo "prove: apps: FAIL: no difference names installcheck-links.desktop"
    failed=$((failed + 1))
}
before L5
judge kept L5
step in_guest 'tailscale logout'
judge logout L5 tailscale "tailscale node key" tailscaled

if [ "$failed" -eq 0 ]; then
    sh "$D/guest.sh" clean "$S" > /dev/null 2>&1
    echo "prove: result: PASS"
    exit 0
fi
sh "$D/guest.sh" down "$S" > /dev/null 2>&1
echo "prove: result: FAIL: $failed runs; $S kept"
exit 1
