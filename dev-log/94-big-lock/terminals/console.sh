#!/bin/sh
# console.sh KERNEL PROGRAM: run console.c, built by ../timers-graphics/build.sh,
# as process 1 of one of our kernels with four processors, type on its serial
# line and its PS/2 keyboard what it asks for, and print its answers. It ends by
# itself, after 40 s at the latest. TESTING names a host with KVM to run it on,
# by ssh, where the guest leaves nothing: its files are in TMPDIR there and go at
# the end.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/tty-console.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
cp "$1" "$t/kernel"
cat >"$t/type.py" <<'TYPE'
import os, re, select, socket, subprocess, sys, time

t = sys.argv[1]
q = subprocess.Popen(['qemu-system-x86_64', '-nodefaults', '-accel', 'kvm', '-cpu', 'host',
                      '-smp', '4', '-m', '1G', '-kernel', t + '/kernel', '-initrd', t + '/initrd',
                      '-append', 'console=ttyS0', '-serial', 'stdio', '-display', 'none',
                      '-monitor', 'unix:' + t + '/monitor,server=on,wait=off', '-no-reboot'],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
end = time.time() + 40
said = b''
monitor = socket.socket(socket.AF_UNIX)


def press(*keys):
    """Press and release each of `keys` in turn, by QEMU's names."""
    if not press.ready:
        monitor.connect(t + '/monitor')
        press.ready = True
    for k in keys:
        monitor.sendall(b'sendkey %s 5\n' % k.encode())
    while select.select([monitor], [], [], 0)[0] and monitor.recv(65536):
        pass


press.ready = False


def send(data):
    """Type `data`, reading what the guest prints meanwhile."""
    while data and time.time() < end:
        r, w, _ = select.select([q.stdout], [q.stdin], [], 1)
        if r and not hear():
            return
        if w:
            data = data[os.write(q.stdin.fileno(), data[:512]):]


def hear():
    global said
    got = os.read(q.stdout.fileno(), 65536)
    said += got
    return got


def line(i):
    return b'%05d%s\n' % (i, b'x' * 58)


def key(i):
    return 'abcdefghijklmnopqrst'[i // 12 % 20]


answers = {
    'early': [b'\x03'],
    'line': [b'hello\x7f\x7fp me\n'],
    'keys': [('k', 'e', 'y', 's', 'ret')],
    'stop': [b'\x13', 0.2, b'\x11'],
    'scroll': [('scroll_lock',), 0.2, ('scroll_lock',)],
    'int': [0.1, b'\x03'],
    'flood': [line(i) for i in range(1000)],
    'mix': sum([[line(i), 64 * 10 / 115200] + ([(key(i),)] if i % 12 == 0 and i < 480 else [])
                for i in range(500)], []),
}
asked = 0
while time.time() < end:
    r, _, _ = select.select([q.stdout], [], [], 1)
    if r and not hear():
        break
    asks = re.findall(rb'console: ask: (\w+)\r?\n', said)
    while asked < len(asks):
        for what in answers[asks[asked].decode()]:
            if isinstance(what, float):
                time.sleep(what)
            elif isinstance(what, tuple):
                press(*what)
            else:
                send(what)
        asked += 1
if q.poll() is None:
    q.terminate()
print('guest: qemu ended with %d' % q.wait())
for l in said.decode('latin-1').replace('\r', '').split('\n'):
    if re.search(r'console: (?!ask|blank)|^<[0-3]>|panic|reports|checking', l):
        print(l)
TYPE
if [ -z "$TESTING" ]; then
    python3 "$t/type.py" "$t"
else
    {
        echo 't=$(mktemp -d "${TMPDIR:-/tmp}/tty-console.XXXXXX") || exit 1'
        echo "trap 'rm -rf \"\$t\"' EXIT"
        echo 'base64 -d <<END | tar -xzf - -C "$t"'
        COPYFILE_DISABLE=1 tar -czf - -C "$t" kernel initrd type.py | base64 -b 76
        echo END
        echo 'python3 "$t/type.py" "$t" </dev/null'
    } >"$t/all"
    ssh -o BatchMode=yes "$TESTING" "MSYS_NO_PATHCONV=1 wsl.exe -u testing -- bash -s" <"$t/all" |
        tr -d '\000\r'
fi
