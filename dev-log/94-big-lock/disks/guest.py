# guest.py PROG KERNEL..: PROG, a .c file beside this one, as the init of a
# guest of four processors on each KERNEL of memory-files/build.sh in $W/k,
# such as base64, base32 or basedep, side by side; prints its lines and the
# kernel's complaints, and leaves each console in $W/r/PROG-KERNEL/log. The
# disks are a GPT disk of three partitions, one with an ext2 volume at sector
# 2048 and no table, an ext2 volume, and a USB stick with an MBR, or for sticks
# a spare in its place. A second stick, half as long and with no table, waits
# for a line of the guest: `HOST: COMMAND;` gives COMMAND to QEMU's monitor.
# TREE is a built tree, for its musl and KRFFS tools; LIMIT the seconds.
import os, re, select, socket, subprocess, sys, threading, time

here = os.path.dirname(os.path.abspath(__file__))
W = os.environ.get('W', '/tmp/disks')
T = os.environ['TREE']
LIMIT = float(os.environ.get('LIMIT', '100'))
prog, kernels = sys.argv[1], sys.argv[2:]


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
    open(out + '.list', 'w').write(f'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init {out}\n')
    with open(out + '.krffs', 'wb') as f:
        f.truncate(8 << 20)
    sh(f'{T}/build/krffs/mkfs.krffs', out + '.krffs')
    sh(f'{T}/build/krffs/stageimage.krffs', out + '.list', out + '.krffs')


def image(path, size, table=None):
    if os.path.exists(path):
        os.unlink(path)
    with open(path, 'wb') as f:
        f.truncate(size)
    if table:
        sh('sfdisk', '-q', path, input=table.encode())


def run(kernel, out):
    d = f'{W}/r/{prog}-{kernel}'
    os.makedirs(d, exist_ok=True)
    image(d + '/d0', 64 << 20, 'label: gpt\nstart=2048,size=16384,name=one\nstart=20480,size=32768,name=two\nstart=61440,size=8192\n')
    image(d + '/d1', 32 << 20)
    sh('mke2fs', '-q', '-t', 'ext2', '-b', '1024', '-E', 'offset=1048576', d + '/d1', '8192')
    image(d + '/d2', 16 << 20)
    sh('mke2fs', '-q', '-t', 'ext2', d + '/d2')
    image(d + '/d3', 24 << 20)
    image(d + '/stick', 64 << 20, 'label: dos\nstart=2048,size=65536,type=83\n')
    image(d + '/stick2', 32 << 20)
    bits = 32 if kernel.endswith('32') else 64
    stick = prog != 'sticks'
    q = ['qemu-system-i386' if bits == 32 else 'qemu-system-x86_64', '-accel', 'kvm', '-cpu', 'max', '-smp', '4',
         '-m', '512', '-kernel', f'{W}/k/{kernel}', '-append', os.environ.get('APPEND', ''),
         '-initrd', f'{W}/g/{prog}{bits}.krffs', '-display', 'none', '-serial', 'stdio', '-no-reboot',
         '-monitor', f'unix:{d}/mon,server=on,wait=off', '-device', 'qemu-xhci,id=xhci']
    for i in range(4 if not stick else 3):
        q += ['-drive', f'file={d}/d{i},format=raw,if=none,id=v{i},cache=unsafe', '-device', f'virtio-blk-pci,drive=v{i},id=vb{i}']
    for s in ('stick', 'stick2'):
        q += ['-blockdev', f'driver=raw,node-name={s},file.driver=file,file.filename={d}/{s}']
    if stick:
        q += ['-device', 'usb-storage,bus=xhci.0,drive=stick,id=us']
    p = subprocess.Popen(q, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    replies = open(d + '/monitor', 'wb')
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
                replies.write(mon.recv(65536))
            elif not x.startswith(b'HOST') and re.match(rb'(%s|text):|.*(panic|lockdep:|^ report|page fault|kernel fault)' % prog.encode(), x):
                out.append(x.decode(errors='replace'))
    else:
        out.append('guest: stopped after %d s' % LIMIT)
    p.kill()
    p.wait()
    for n in ('d0', 'd1', 'd2', 'd3', 'stick', 'stick2', 'mon'):
        if os.path.exists(f'{d}/{n}'):
            os.unlink(f'{d}/{n}')


os.makedirs(W + '/g', exist_ok=True)
build(64, 'x86_64-elf-gcc', '-m64', T + '/build/x86_64/vendor-work/musl/install')
build(32, 'i686-elf-gcc', '-m32', T + '/vendor/musl/install')
outs = {k: [] for k in kernels}
threads = [threading.Thread(target=run, args=(k, outs[k])) for k in kernels]
[t.start() for t in threads]
[t.join() for t in threads]
for k in kernels:
    with open(f'{W}/r/{prog}-{k}/lines', 'w') as f:
        f.write('\n'.join(outs[k]) + '\n')
    print('== ' + k)
    print('\n'.join(x for x in outs[k] if not x.startswith('text:') or os.environ.get('TEXT')))
