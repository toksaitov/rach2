"""syncgate_guest.py KERNEL PROGRAM [QEMU]: the twelve guests of ../mounts.md's sync beside an unmount.

KERNEL has syncgate.py's edit, and PROGRAM is syncgate.c, built by
../unix-sockets/build.sh. Each hold runs beside a sync and beside a power off,
each without and with a copy of the mount in another namespace, three guests at
a time, all in /tmp. A line for each says how many of the new
bytes of each file the medium has. The volume's writes are logged by QEMU's
blklogwrites, and only those that a flush follows count as on the medium.
"""
import os, shutil, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
k, init = sys.argv[1:3]; q = sys.argv[3] if len(sys.argv) > 3 else 'qemu-system-x86_64'
sh = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
def one(words):
    d = tempfile.mkdtemp(prefix='syncgate.', dir='/tmp')
    try:
        for x in 'sbin dev proc m'.split(): os.makedirs(d + '/root/' + x)
        shutil.copy(init, d + '/root/sbin/init')
        sh('mke2fs', '-q', '-t', 'ext2', '-b', '4096', '-E', 'root_owner=0:0', '-d', d + '/root', d + '/part', '16M')
        sh('mke2fs', '-q', '-F', '-t', 'ext2', '-b', '4096', '-E', 'root_owner=0:0', d + '/vol', '32M')
        shutil.copy(d + '/vol', d + '/medium')
        sh('truncate', '-s', '20M', d + '/disk'); subprocess.run(['sfdisk', '-q', d + '/disk'], input=b'2048,32768,L\n', check=True)
        sh('dd', 'if=' + d + '/part', 'of=' + d + '/disk', 'bs=1M', 'seek=1', 'conv=notrunc')
        open(d + '/log', 'wb').close()
        r = subprocess.run([q, '-nodefaults', '-display', 'none', '-accel', 'kvm', '-cpu', 'host', '-smp', '3', '-m', '512M', '-no-reboot', '-kernel', k, '-serial', 'file:' + d + '/con',
            '-append', 'console=ttyS0 rach2.root=ext2 ' + words, '-drive', 'file=%s/disk,format=raw,if=none,id=r,cache=unsafe' % d, '-device', 'virtio-blk-pci,drive=r,addr=5',
            '-blockdev', 'driver=file,filename=%s/vol,node-name=f,cache.no-flush=on' % d, '-blockdev', 'driver=file,filename=%s/log,node-name=l,cache.no-flush=on' % d,
            '-blockdev', 'driver=blklogwrites,node-name=w,file=f,log=l,log-sector-size=512', '-device', 'virtio-blk-pci,drive=w,addr=6'], stdin=subprocess.DEVNULL, timeout=40)
        b = open(d + '/log', 'rb').read(); _, _, n, ss = struct.unpack_from('<QQQI', b); at = ss; w = []; last = 0
        for i in range(n):
            sec, cnt, fl, dl = struct.unpack_from('<QQQQ', b, at); at += ss
            if fl & 1: last = len(w)
            if cnt and not fl & 4: w.append((sec, b[at:at + cnt * ss])); at += cnt * ss
        with open(d + '/medium', 'r+b') as m:
            for sec, data in w[:last]: m.seek(sec * 512); m.write(data)
        def new(x):
            t = subprocess.run(['debugfs', '-R', 'cat /' + x, d + '/medium'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
            return '%5d' % t.count(b'N') if len(t) == 65536 else ' size'
        con = open(d + '/con', 'rb').read().decode('latin-1').replace('\r', '')
        see = [l.split('gate: ')[-1].split(' the unmount')[-1].strip(': ') for l in con.split('\n') if 'gate: ' in l or l.startswith('the unmount')]
        bad = [l[:110] for l in con.split('\n') if any(x in l for x in ('panic', 'lockdep:', 'FAIL', 'BUG'))]
        fs = 'clean' if subprocess.run(['e2fsck', '-n', d + '/medium'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.find(b'clean,') >= 0 else 'marked in use'
        return '%-22s new bytes a %s b %s c %s of 65536; volume %s; %s; writes after the last flush %d%s' % (words, new('a'), new('b'), new('c'), fs, ', '.join(see), len(w) - last, ' ' + '; '.join(bad) if bad else '')
    except Exception as e: return '%s: %r' % (words, e)
    finally: shutil.rmtree(d, ignore_errors=True)
with ThreadPoolExecutor(3) as x:
    for l in x.map(one, [g + c + o for c in ('', ' copy') for o in ('', ' off') for g in ('race.hold', 'race.decide', 'race.write')]): print(os.path.basename(k), l, flush=True)
