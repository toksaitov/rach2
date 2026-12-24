# guest.py PROG KERNEL[:WORD].. : PROG, a .c file beside this one, as the init
# of a guest of four processors on each KERNEL of memory-files/build.sh in $W/k,
# such as now64, now32 or nowdep, with WORD on the kernel's line; prints its
# lines, the kernel's complaints and what e2fsck and the FAT and exFAT checkers
# say of the volumes after it, and leaves each console in $W/r/PROG-KERNEL-WORD.
# JOBS guests run side by side, 3 by default. Disk 0 has a GPT of three
# partitions, the second of them the ext2 root and the third a swap area, disk 1
# an ext2 volume at sector 2048 and no table, disk 2 an ext2 volume, disks 3 and
# 4 a FAT32 volume each and disk 5 an exFAT volume, all three marked dirty, and
# disk 6 is a USB stick with an MBR and an ext2 volume, for `answers` a swap
# area. A second stick, half as long and with no table, waits for a line of the
# guest: `HOST: COMMAND;` gives COMMAND to QEMU's monitor. With LOG set, disks 2,
# 3 and 5 are clean and log their requests to log2, log3 and log5 beside the
# console (blklogwrites, ../kernel-threads/requests.py). PROG `power` has one
# disk with a KRFFS root, which fsck.krffs reads after it. TREE is a built tree,
# for its musl; LIMIT the seconds; with KEEP set the disks stay.
import os, re, select, shutil, socket, struct, subprocess, sys, threading, time

here = os.path.dirname(os.path.abspath(__file__))
W = os.environ.get('W', '/tmp/volumes')
T = os.environ['TREE']
LIMIT = float(os.environ.get('LIMIT', '100'))
LOG = os.environ.get('LOG')
prog, runs = sys.argv[1], sys.argv[2:]
MIB = 1 << 20


def sh(*a, **k):
    subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, **k)


def build(bits, cc, flag, musl):
    out = f'{W}/g/{prog}{bits}'
    lib = subprocess.run([cc, flag, '-print-libgcc-file-name'], capture_output=True, text=True).stdout.strip()
    r = subprocess.run([cc, flag, '-static', '-nostdlib', '-nostartfiles', '-O2', '-Wall', '-isystem',
                        f'{musl}/include', '-o', out, f'{musl}/lib/crt1.o', f'{musl}/lib/crti.o',
                        f'{here}/{prog}.c', f'{musl}/lib/libc.a', lib, f'{musl}/lib/crtn.o'],
                       capture_output=True, text=True)
    if r.returncode or r.stderr:
        print(r.stderr[:3000])
    r.check_returncode()
    root = out + '.root'
    for n in 'sbin', 'dev', 'proc', 'sys', 'tmp':
        os.makedirs(f'{root}/{n}', exist_ok=True)
    shutil.copy(out, root + '/sbin/init')
    image(root + '/krffs.img', 2 * MIB)
    sh(T + '/build/krffs/mkfs.krffs', root + '/krffs.img')
    image(out + '.ext2', 16 * MIB)
    sh('mke2fs', '-q', '-t', 'ext2', '-b', '4096', '-E', 'root_owner=0:0', '-d', root, out + '.ext2')


def image(path, size, table=None):
    if os.path.exists(path):
        os.unlink(path)
    with open(path, 'wb') as f:
        f.truncate(size)
    if table:
        sh('sfdisk', '-q', path, input=table.encode())


def dirty_fat(path):
    with open(path, 'r+b') as f:
        b = f.read(512)
        first, fats = struct.unpack_from('<H', b, 14)[0], b[16]
        size = struct.unpack_from('<I', b, 36)[0]
        for i in range(fats):
            f.seek((first + i * size) * 512 + 4)
            v = struct.unpack('<I', f.read(4))[0] & ~0x08000000
            f.seek(-4, 1)
            f.write(struct.pack('<I', v))
        f.seek(65)
        f.write(bytes([b[65] | 1]))


def dirty_exfat(path):
    with open(path, 'r+b') as f:
        f.seek(106)
        v = f.read(1)[0]
        f.seek(106)
        f.write(bytes([v | 2]))


def krffs_root(d, bits):
    region = ['--offset', str(MIB), '--size', str(16 * MIB)]
    image(d + '/d0', 20 * MIB, 'label: dos\nstart=2048,size=32768,type=7f\n')
    with open(d + '/manifest', 'w') as f:
        f.write(f'dir 0755 /sbin\nfile 0755 /sbin/init {W}/g/{prog}{bits}\n')
    sh(T + '/build/krffs/mkfs.krffs', d + '/d0', *region)
    sh(T + '/build/krffs/stageimage.krffs', d + '/manifest', d + '/d0', *region)


def disks(d, bits):
    image(d + '/d0', 64 * MIB, 'label: gpt\nstart=2048,size=16384,name=one\nstart=20480,size=32768,name=two\nstart=61440,size=8192\n')
    with open(d + '/d0', 'r+b') as f:
        f.seek(20480 * 512)
        f.write(open(f'{W}/g/{prog}{bits}.ext2', 'rb').read())
    sh('mkswap', '-o', str(61440 * 512), '-p', '4096', d + '/d0', '4096')
    image(d + '/d1', 32 * MIB)
    sh('mke2fs', '-q', '-t', 'ext2', '-b', '1024', '-E', 'offset=1048576', d + '/d1', '8192')
    image(d + '/d2', 16 * MIB)
    sh('mke2fs', '-q', '-t', 'ext2', d + '/d2')
    for n in 'd3', 'd4':
        image(f'{d}/{n}', 40 * MIB)
        sh('mkfs.vfat', '-F', '32', '-s', '1', f'{d}/{n}')
    image(d + '/d5', 40 * MIB)
    sh('mkfs.exfat', d + '/d5')
    if not LOG:
        dirty_fat(d + '/d3')
        dirty_fat(d + '/d4')
        dirty_exfat(d + '/d5')
    image(d + '/stick', 64 * MIB, 'label: dos\nstart=2048,size=65536,type=83\n')
    if prog == 'answers':
        sh('mkswap', '-o', str(1 << 20), '-p', '4096', d + '/stick', '4096')
    else:
        sh('mke2fs', '-q', '-t', 'ext2', '-b', '4096', '-E', 'offset=1048576', d + '/stick', '8192')
    image(d + '/stick2', 32 * MIB)


def checks(d, out):
    if prog == 'power':
        r = subprocess.run([T + '/build/krffs/fsck.krffs', d + '/d0', '--offset', str(MIB), '--size', str(16 * MIB)],
                           capture_output=True, text=True)
        out.append(f'host: root: exit {r.returncode}: ' + ' | '.join((r.stdout + r.stderr).splitlines()[:4]))
        return
    for name, call in (('root', ['e2fsck', '-fn', f'{d}/d0?offset=10485760']), ('d1', ['e2fsck', '-fn', f'{d}/d1?offset=1048576']), ('d2', ['e2fsck', '-fn', d + '/d2']),
                       ('d3', ['fsck.vfat', '-n', d + '/d3']), ('d4', ['fsck.vfat', '-n', d + '/d4']),
                       ('d5', ['fsck.exfat', '-n', d + '/d5'])):
        r = subprocess.run(call, capture_output=True, text=True)
        said = [x for x in r.stdout.splitlines() if x and not x.startswith('Pass ')]
        out.append(f'host: {name}: exit {r.returncode}: ' + ('clean' if r.returncode == 0 else ' | '.join(said[:6])))


def run(what, out):
    kernel, _, word = what.partition(':')
    d = f'{W}/r/{prog}-{what.replace(":", "-").replace("=", "")}'
    os.makedirs(d, exist_ok=True)
    bits = 32 if kernel.endswith('32') else 64
    power = prog == 'power'
    (krffs_root if power else disks)(d, bits)
    q = ['qemu-system-i386' if bits == 32 else 'qemu-system-x86_64', '-accel', 'kvm', '-cpu', 'max', '-smp', '4',
         '-m', '512', '-kernel', f'{W}/k/{kernel}', '-append', ('rach2.fsdisk init=/sbin/init ' if power else 'rach2.root=ext2 ') + word, '-display', 'none', '-serial', 'stdio', '-no-reboot',
         '-monitor', f'unix:{d}/mon,server=on,wait=off', '-device', 'qemu-xhci,id=xhci']
    for i in range(1 if power else 6):
        if LOG and i in (2, 3, 5):
            image(f'{d}/log{i}', 0)
            q += ['-blockdev', f'driver=raw,node-name=f{i},file.driver=file,file.filename={d}/d{i}',
                  '-blockdev', f'driver=file,node-name=l{i},filename={d}/log{i}',
                  '-blockdev', f'driver=blklogwrites,node-name=v{i},file=f{i},log=l{i}']
        else:
            q += ['-drive', f'file={d}/d{i},format=raw,if=none,id=v{i},cache=unsafe']
        q += ['-device', f'virtio-blk-pci,drive=v{i},id=vb{i}']
    for s in () if power else ('stick', 'stick2'):
        q += ['-blockdev', f'driver=raw,node-name={s},file.driver=file,file.filename={d}/{s}']
    if not power:
        q += ['-device', 'usb-storage,bus=xhci.0,drive=stick,id=us']
    p = subprocess.Popen(q, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log, line, mon, end = open(d + '/log', 'wb'), b'', None, time.time() + LIMIT
    while time.time() < end:
        if not select.select([p.stdout], [], [], 1)[0]:
            continue
        got = os.read(p.stdout.fileno(), 65536)
        if not got:
            break
        log.write(got)
        line += got
        *full, line = line.split(b'\n')
        for x in full:
            x = x.strip(b'\r')
            if x.startswith(b'HOST: ') and x.endswith(b';'):
                if not mon:
                    mon = socket.socket(socket.AF_UNIX)
                    mon.connect(d + '/mon')
                mon.sendall(x[6:-1] + b'\n')
                time.sleep(0.02)
                mon.recv(65536)
            elif not x.startswith(b'HOST') and re.match(rb'(%s|text):|.*(panic|removed but open|lockdep:|^ report|page fault|kernel fault|power: |shutdown: clean|image stays dirty)' % prog.encode(), x):
                out.append(x.decode(errors='replace'))
        if b'panic' in got:
            end = min(end, time.time() + 2)
    else:
        out.append('guest: stopped')
    p.kill()
    p.wait()
    if b'crash' not in word.encode():
        checks(d, out)
    for n in ['mon', 'stick', 'stick2'] + [f'd{i}' for i in range(6)]:
        if os.path.exists(f'{d}/{n}') and not os.environ.get('KEEP'):
            os.unlink(f'{d}/{n}')


os.makedirs(W + '/g', exist_ok=True)
build(64, 'x86_64-elf-gcc', '-m64', T + '/build/x86_64/vendor-work/musl/install')
build(32, 'i686-elf-gcc', '-m32', T + '/vendor/musl/install')
outs = {k: [] for k in runs}
room = threading.Semaphore(int(os.environ.get('JOBS', '3')))


def turn(k):
    with room:
        run(k, outs[k])


threads = [threading.Thread(target=turn, args=(k,)) for k in runs]
[t.start() for t in threads]
[t.join() for t in threads]
for k in runs:
    print('== ' + k)
    print('\n'.join(x for x in outs[k] if not x.startswith('text:') or os.environ.get('TEXT')))
