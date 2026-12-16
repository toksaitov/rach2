#!/bin/sh
#
# write.sh: the write case of the virtiofs suite, on either architecture. A
# guest whose process 1 is write.c changes a writable share of a scratch tree
# through virtiofsd while this script changes the tree on the host. At each
# line VIRTIOFS HOST STEP of the guest's console the script checks or changes
# the tree, and answers with a line whose first byte is k when all went well,
# or n after printing why not:
#
# * append: the host adds a line to `g/app`, which the guest has just made and
#   holds open with O_APPEND.
# * guest: the guest's new files, link, rename, mode, time, truncation,
#   removals and patch are in the tree as it made them.
# * host: the host rewrites, grows, removes, makes and moves files.
# * together: a writer of the host's rewrites its records of `both` and
#   appends its lines to `log` until `apart`, while four of the guest's
#   write theirs; at `apart` the host finds every record and line whole and
#   gives the guest the count of its own lines.
# * kill: virtiofsd is killed, and every record of `durable` the guest was
#   answered for is in the tree.
# * unplug: QMP's device_del takes the guest's device out, which ends the
#   write that waited.
# * plug: a new virtiofsd serves the tree to a new device of the same tag.
# * again: `durable` holds the record the guest wrote again.
#
# Usage: write.sh i686 | x86_64. It needs `make ARCH=A rach2
# build/images/virtiofs-write-test.krffs`, with build/x86_64 for x86-64, Nix,
# python3 and the emulator of the architecture. The last line is
# `virtiofs: write_A: pass`, or `virtiofs: write_A: fail: DETAIL`.

set -eu
case ${1:-} in
    i686) build=build; qemu="qemu-system-i386" ;;
    x86_64) build=build/x86_64; qemu="qemu-system-x86_64" ;;
    *) echo "usage: write.sh i686 | x86_64" >&2; exit 2 ;;
esac
name=write_$1
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
share=$repo/tools/etude/virtiofs/share.sh
kernel=$repo/$build/rach2/kernel
image=$repo/$build/images/virtiofs-write-test.krffs

work=
qemu_pid=
# finish: stop the guest and every share this run started, and remove the
# scratch.
finish()
{
    [ -n "$work" ] || return 0
    if [ -n "$qemu_pid" ]; then
        kill "$qemu_pid" 2> /dev/null || :
        wait "$qemu_pid" 2> /dev/null || :
    fi
    [ -z "$writer" ] || kill "$writer" 2> /dev/null || :
    stopped=0
    for state in "$work"/one "$work"/two; do
        [ ! -d "$state" ] || sh "$share" stop "$state" || stopped=1
    done
    [ "$stopped" -eq 0 ] || fail "keeping share state in $work"
    rm -rf "$work"
}
writer=
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# fail DETAIL: the verdict of a failed case.
fail()
{
    echo "virtiofs: $name: fail: $*"
    exit 1
}

for f in "$kernel" "$image"; do
    [ -f "$f" ] || fail "$f is not built"
done
mkdir -p "$repo/build/tmp"
work=$(mktemp -d "${TMPDIR:-$repo/build/tmp}/rach2-write.XXXXXX")
tree=$work/tree

# py PROGRAM ARG...: run the Python PROGRAM, which `need(ok, what)` in it
# ends with the line `what` when `ok` is false, on the tree's files.
py()
{
    program=$1
    shift
    python3 -I -c "
import os, re, socket, json, stat, sys, time
t = sys.argv[1] + '/'
def need(ok, what):
    if not ok:
        print(what)
        sys.exit(1)
def text(p):
    with open(t + p, 'rb') as f:
        return f.read()
def record(who, i):
    head = b'%s %d\n' % (who, i)
    return head + b'.' * (4095 - len(head)) + b'\n'
def durable(n):
    d = text('durable')
    need(len(d) == n * 4096, 'durable has %d bytes, not %d' % (len(d), n * 4096))
    for i in range(n):
        need(d[i * 4096:(i + 1) * 4096] == record(b'd', i), 'durable record %d' % i)
$program" "$tree" "$@"
}

# The tree: files the host changes, and one the guest patches.
mkdir "$tree"
printf 'host-one\n' > "$tree/hfile"
printf 'short\n' > "$tree/hgrow"
printf 'gone\n' > "$tree/hgone"
printf 'move\n' > "$tree/hmove"
printf 'keep-one\n' > "$tree/hopen"
printf '0123456789\n' > "$tree/hpatch"

# step_append: add a line to the file the guest appends to.
step_append()
{
    printf 'host\n' >> "$tree/g/app"
}

# step_guest: the guest's changes are in the tree.
step_guest()
{
    py "
need(text('g/new') == b'guest\n', 'g/new')
st = os.stat(t + 'g/new')
need(stat.S_IMODE(st.st_mode) == 0o600, 'g/new mode %o' % st.st_mode)
need(st.st_nlink == 2 and os.stat(t + 'g/hard').st_ino == st.st_ino, 'g/hard')
need(int(st.st_mtime) == 1000000000, 'g/new mtime %d' % st.st_mtime)
need(os.readlink(t + 'g/link') == 'new', 'g/link')
need(text('g/renamed') == b'moved\n' and not os.path.lexists(t + 'g/tmp'), 'g/renamed')
need(text('g/cut') == b'c' * 100, 'g/cut')
need(text('g/app') == b'one\nhost\ntwo\n', 'g/app')
need(not os.path.lexists(t + 'g/gone') and not os.path.lexists(t + 'g/empty'), 'removals')
need(text('g/sub/deep') == b'deep\n', 'g/sub/deep')
need(stat.S_IMODE(os.stat(t + 'g/sub').st_mode) == 0o700, 'g/sub mode')
need(text('hpatch') == b'0123AB6789\n', 'hpatch')
n = 1024 * 1024 + 333
need(text('g/big') == bytes((i * 13 + i // 4096 + 5) & 0xff for i in range(n)), 'g/big')
"
}

# step_host: the host's changes, files rewritten in place.
step_host()
{
    py "
with open(t + 'hfile', 'r+b') as f:
    f.write(b'host-two\n')
with open(t + 'hgrow', 'r+b') as f:
    f.write(b'longer than it was\n')
with open(t + 'hopen', 'r+b') as f:
    f.write(b'keep-two\n')
os.unlink(t + 'hgone')
with open(t + 'hnew', 'wb') as f:
    f.write(b'new\n')
os.rename(t + 'hmove', t + 'hmoved')
"
}

# step_together: start the host's writer, which writes whole rounds of its
# 64 records of `both` and 64 lines of `log`, a line a millisecond, until
# the file `apart` exists, and then writes the count of its lines.
step_together()
{
    py "
both = os.open(t + 'both', os.O_WRONLY)
log = os.open(t + 'log', os.O_WRONLY | os.O_APPEND)
r = lines = 0
while r == 0 or not os.path.exists(sys.argv[2]):
    for i in range(64):
        os.pwrite(both, record(b'h%d' % r, i), (256 + i) * 4096)
        os.write(log, b'h%d %d\n' % (r, i))
        lines += 1
        time.sleep(0.001)
    r += 1
with open(sys.argv[3], 'w') as f:
    f.write('%d\n' % lines)
" "$work/apart" "$work/lines" < /dev/null &
    writer=$!
}

# step_apart: stop the host's writer, and find every record and line whole,
# the host's records those of its last round, which its count of lines gives.
step_apart()
{
    : > "$work/apart"
    wait "$writer" || return 1
    writer=
    py "
lines = int(open(sys.argv[2]).read())
need(lines > 0 and lines % 64 == 0, 'the host wrote %d lines, not whole rounds' % lines)
last = lines // 64 - 1
both = text('both')
need(len(both) == 320 * 4096, 'both has %d bytes' % len(both))
for w in range(4):
    for i in range(64):
        need(both[(w * 64 + i) * 4096:][:4096] == record(b'g%d' % w, i), 'both g%d %d' % (w, i))
for i in range(64):
    need(both[(256 + i) * 4096:][:4096] == record(b'h%d' % last, i), 'both h%d %d' % (last, i))
nxt = [0, 0, 0, 0]
host = 0
data = text('log')
need(data.endswith(b'\n'), 'log ends with a whole line')
for line in data.split(b'\n')[:-1]:
    g = re.fullmatch(rb'g(\d) (\d+)', line)
    h = re.fullmatch(rb'h(\d+) (\d+)', line)
    if g and int(g.group(1)) < 4 and int(g.group(2)) == nxt[int(g.group(1))]:
        nxt[int(g.group(1))] += 1
    else:
        need(h and int(h.group(1)) * 64 + int(h.group(2)) == host, 'log line %r' % line)
        host += 1
need(nxt == [64] * 4, 'guest lines %r' % nxt)
need(host == lines, 'host lines %d of %d' % (host, lines))
" "$work/lines"
}

# step_kill: kill virtiofsd, and find every answered record of `durable`.
step_kill()
{
    python3 -I "$repo/tools/etude/virtiofs/daemon.py" terminate "$work/one" SIGKILL ||
        return 1
    py "durable(16)"
}

# qmp COMMAND...: give the guest's QEMU each QMP command, a JSON object, in
# turn, and fail on an error; a command `deleted ID` waits for the event of
# the device ID's removal.
qmp()
{
    py "
os.chdir(sys.argv[2])
s = socket.socket(socket.AF_UNIX)
s.connect('qmp')
f = s.makefile('rw')
def get():
    line = f.readline()
    need(line, 'qmp: the monitor closed')
    return json.loads(line)
get()
def ask(command):
    f.write(json.dumps(command) + '\n')
    f.flush()
    while True:
        m = get()
        if 'return' in m:
            return
        need('error' not in m, 'qmp: %r: %r' % (command, m.get('error')))
ask({'execute': 'qmp_capabilities'})
for c in sys.argv[3:]:
    if c.startswith('deleted '):
        while True:
            m = get()
            if m.get('event') == 'DEVICE_DELETED' and m['data'].get('device') == c[8:]:
                break
    else:
        ask(json.loads(c))
" "$work" "$@"
}

# step_unplug: take the device out, which the guest's ACPI ejects.
step_unplug()
{
    qmp '{"execute": "device_del", "arguments": {"id": "fs-share"}}' 'deleted fs-share' \
        '{"execute": "chardev-remove", "arguments": {"id": "share-share"}}'
}

# step_plug: serve the tree again to a new device with the same tag.
step_plug()
{
    sh "$share" start "$work/two" -w "$tree" || return 1
    qmp '{"execute": "chardev-add", "arguments": {"id": "share-two", "backend":
            {"type": "socket", "data": {"addr": {"type": "unix", "data":
            {"path": "two/socket"}}, "server": false}}}}' \
        '{"execute": "device_add", "arguments": {"driver": "vhost-user-fs-pci",
            "chardev": "share-two", "tag": "share", "id": "fs-two"}}'
}

# step_again: `durable` holds the record the guest wrote through the new
# device.
step_again()
{
    py "durable(17)"
}

sh "$share" start "$work/one" -w "$tree" || fail "the share did not start"
mkfifo "$work/in" "$work/out"
# QEMU starts in the work directory, which keeps the sockets' paths short.
# shellcheck disable=SC2046
(cd "$work" && exec "$qemu" -cpu max -m 256 -smp 2 -display none -serial stdio -monitor none \
    -qmp unix:qmp,server=on,wait=off -no-reboot -nic none -kernel "$kernel" \
    -initrd "$image" -append 'console=ttyS0 panic=-1' \
    -object memory-backend-memfd,id=mem,size=256M,share=on -machine memory-backend=mem \
    $(sh "$share" qemu one share)) < "$work/in" > "$work/out" 2>&1 &
qemu_pid=$!
exec 3> "$work/in"
while IFS= read -r line; do
    printf '%s\n' "$line"
    printf '%s\n' "$line" >> "$work/console"
    case $line in
        *"VIRTIOFS HOST "*)
            step=${line##*VIRTIOFS HOST }
            step=$(printf '%s' "$step" | tr -d '\r')
            # A step runs in this shell, so that the writer it starts is a
            # child of this shell's, with its output in a file.
            if "step_$step" > "$work/step" 2>&1 < /dev/null; then
                printf 'k\n' >&3
                [ "$step" != apart ] || cat "$work/lines" >&3
            else
                printf '%s: %s\n' "$step" "$(tr '\n' ' ' < "$work/step")" | tee -a "$work/host"
                printf 'n\n' >&3
            fi
            ;;
    esac
done < "$work/out"
exec 3>&-
wait "$qemu_pid" || :
qemu_pid=
[ ! -s "$work/host" ] || fail "the host's check of $(head -n 1 "$work/host")"
grep -q '^VIRTIOFS OK' "$work/console" ||
    fail "$(grep '^VIRTIOFS FAIL' "$work/console" | head -n 1)"
echo "virtiofs: $name: pass"
