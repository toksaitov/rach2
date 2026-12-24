# guest.py PROG KERNEL..: PROG, a .c file beside this one, as the init of a
# guest of CPUS processors, four by default, on each KERNEL of build.sh in
# $W/k, such as base64, new32 or holddep, side by side; prints its lines and the
# kernel's complaints, and leaves each console in $W/r/PROG-KERNEL/log. A 64-bit
# machine is a q35 with QEMU's Intel IOMMU, three EDU devices and a virtio
# network card behind a root port, for VFIO. TREE is a built tree, for its musl
# and KRFFS tools. GUEST, by default the same, is the tree of the kernels, for
# their headers, and for start also a tree where the assign suite and the Debian
# guest are built. APPEND goes on the kernel's line, and LIMIT is the seconds.
import os, re, select, subprocess, sys, threading, time

here = os.path.dirname(os.path.abspath(__file__))
W = os.environ.get('W', '/tmp/virtual-machines')
T = os.environ['TREE']
GUEST = os.environ.get('GUEST', T)
LIMIT = float(os.environ.get('LIMIT', '100'))
prog, kernels = sys.argv[1], sys.argv[2:]


def sh(*a, **k):
    subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, **k)


def build(bits, cc, flag, musl):
    out = f'{W}/g/{prog}{bits}'
    lib = subprocess.run([cc, flag, '-print-libgcc-file-name'], capture_output=True, text=True).stdout.strip()
    r = subprocess.run([cc, flag, '-static', '-nostdlib', '-nostartfiles', '-O2', '-Wall', '-isystem',
                        f'{musl}/include', '-I', GUEST, '-I', GUEST + '/rach2/sys', '-o', out, f'{musl}/lib/crt1.o', f'{musl}/lib/crti.o',
                        f'{here}/{prog}.c', f'{musl}/lib/libc.a', lib, f'{musl}/lib/crtn.o'],
                       capture_output=True, text=True)
    if r.returncode or r.stderr:
        print(r.stderr[:3000])
    r.check_returncode()
    if prog == 'start':
        return start_root(out)
    open(out + '.list', 'w').write(f'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init {out}\n')
    with open(out + '.krffs', 'wb') as f:
        f.truncate(8 << 20)
    sh(f'{T}/build/krffs/mkfs.krffs', out + '.krffs')
    sh(f'{T}/build/krffs/stageimage.krffs', out + '.list', out + '.krffs')


# A disk whose first partition is an ext2 root with QEMU, its libraries, the
# Debian guest and the program as its init.
def start_root(out):
    root, cases = out + '.root', f'{GUEST}/build/tests/cases/assign'
    subprocess.run(['rm', '-rf', root], check=True)
    for d in ('sbin', 'dev', 'proc', 'sys', 'tmp', 'lib64', 'lib/x86_64-linux-gnu'):
        os.makedirs(f'{root}/{d}')
    sh('cp', out, root + '/sbin/init')
    sh('cp', '-r', cases + '/qemu', root + '/qemu')
    for name in ('libm.so.6', 'libc.so.6', 'libatomic.so.1'):
        sh('cp', '-L', '/usr/lib/x86_64-linux-gnu/' + name, root + '/lib/x86_64-linux-gnu/')
    sh('cp', '-L', '/lib64/ld-linux-x86-64.so.2', root + '/lib64/')
    host = '/usr/bin/qemu-system-x86_64'
    libs = subprocess.run(['ldd', host], capture_output=True, text=True, check=True).stdout
    for lib in re.findall(r'=> (/\S+)', libs):
        sh('cp', '-L', lib, root + '/lib/x86_64-linux-gnu/')
    os.makedirs(root + '/usr/bin')
    os.makedirs(root + '/usr/share/seabios')
    os.makedirs(root + '/usr/share/qemu')
    sh('cp', '-L', host, root + host)
    for f in ('seabios/bios-256k.bin', 'qemu/linuxboot_dma.bin', 'qemu/kvmvapic.bin'):
        sh('cp', '-L', '/usr/share/' + f, root + '/usr/share/' + f)
    sh('cp', f'{GUEST}/build/kvm/guests/debian/vmlinuz', root + '/vmlinuz')
    open(out + '.cpio.list', 'w').write(f'f\t755\tinit\t{here}/load-init\n')
    sh(f'{GUEST}/build/tools/wifi/mkcpio', out + '.cpio', out + '.cpio.list')
    more = open(out + '.cpio', 'rb').read()
    for name, base in (('load', f'{GUEST}/build/kvm/guests/debian/initrd'), ('assign', cases + '/initrd')):
        open(f'{root}/{name}.initrd', 'wb').write(open(base, 'rb').read() + more)
    if os.path.exists(out + '.part'):
        os.unlink(out + '.part')
    sh('mke2fs', '-q', '-t', 'ext2', '-b', '4096', '-E', 'root_owner=0:0', '-d', root, out + '.part', '240M')
    subprocess.run(['rm', '-rf', root], check=True)


def run(kernel, out):
    d = f'{W}/r/{prog}-{kernel}'
    os.makedirs(d, exist_ok=True)
    bits = 32 if kernel.endswith('32') else 64
    q = ['qemu-system-i386' if bits == 32 else 'qemu-system-x86_64', '-cpu', 'host' if bits == 64 else 'max', '-smp', os.environ.get('CPUS', '4'),
         '-m', os.environ.get('MEM', '1536' if prog == 'start' else '512'), '-kernel', f'{W}/k/{kernel}',
         '-display', 'none', '-serial', 'stdio', '-no-reboot', '-nic', 'none']
    append = os.environ.get('APPEND', '')
    if bits == 64:
        q += ['-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
              '-device', 'intel-iommu,intremap=on,caching-mode=on',
              '-device', 'pcie-root-port,id=rp1,addr=06.0,chassis=1',
              '-netdev', 'user,id=n,net=10.0.3.0/24,host=10.0.3.2,dhcpstart=10.0.3.15',
              '-device', 'virtio-net-pci,netdev=n,bus=rp1,addr=00.0,iommu_platform=on,disable-legacy=on',
              '-device', 'edu,addr=07.0,dma_mask=0xffffffffffffffff',
              '-device', 'edu,addr=08.0,dma_mask=0xffffffffffffffff',
              '-device', 'edu,addr=09.0,dma_mask=0xffffffffffffffff']
    else:
        q += ['-accel', 'kvm']
    if prog == 'start':
        with open(d + '/root', 'wb') as f:
            f.truncate(244 << 20)
        sh('sfdisk', '-q', d + '/root', input=b'2048,491520,L')
        sh('dd', f'if={W}/g/{prog}{bits}.part', f'of={d}/root', 'bs=1M', 'seek=1', 'conv=notrunc,sparse')
        q += ['-drive', f'file={d}/root,format=raw,if=virtio,cache=unsafe']
        append = 'rach2.root=/dev/disk0p1 ' + append
    else:
        q += ['-initrd', f'{W}/g/{prog}{bits}.krffs']
    p = subprocess.Popen(q + ['-append', append], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    log, line, end = open(d + '/log', 'wb'), b'', time.time() + LIMIT
    while time.time() < end:
        if not select.select([p.stdout], [], [], 1)[0]:
            continue
        got = os.read(p.stdout.fileno(), 65536)
        if not got:
            break
        log.write(got)
        log.flush()
        line += got
        *full, line = line.split(b'\n')
        for x in full:
            x = x.strip(b'\r')
            if re.match(rb'(%s|start|guest):|.*(panic|lockdep:|^ report|page fault|kernel fault)' % prog.encode(), x):
                out.append(x.decode(errors='replace'))
    else:
        out.append('guest: stopped after %d s' % LIMIT)
    p.kill()
    p.wait()
    if os.path.exists(d + '/root'):
        os.unlink(d + '/root')


os.makedirs(W + '/g', exist_ok=True)
if any(not k.endswith('32') for k in kernels):
    build(64, 'x86_64-elf-gcc', '-m64', T + '/build/x86_64/vendor-work/musl/install')
if any(k.endswith('32') for k in kernels):
    build(32, 'i686-elf-gcc', '-m32', T + '/vendor/musl/install')
outs = {k: [] for k in kernels}
threads = [threading.Thread(target=run, args=(k, outs[k])) for k in kernels]
[t.start() for t in threads]
[t.join() for t in threads]
for k in kernels:
    with open(f'{W}/r/{prog}-{k}/lines', 'w') as f:
        f.write('\n'.join(outs[k]) + '\n')
    print('== ' + k)
    print('\n'.join(outs[k]))
