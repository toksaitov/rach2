# run.py KERNEL PROGRAM OUT LIMIT WORDS [names]: PROGRAM as process 1 of a guest
# with four processors on KERNEL, with WORDS on its command line. OUT gets the
# console and OUT.dbg what hold.py's kernel writes to the debug port. With
# "names" the guest has the two disks of names-scale.c. One that has not ended
# after LIMIT seconds leaves OUT.read before it is killed: the time each thread of
# QEMU uses in a second, the registers and the stack of each processor. KERNEL
# has its symbols beside it in KERNEL.debug; KRFFS names the directory of
# mkfs.krffs. The disks are in TMPDIR and go at the end.
import subprocess, sys, os, tempfile, time, socket, shutil

kernel, prog, out, limit, words = sys.argv[1:6]
names = len(sys.argv) > 6
kr = os.environ['KRFFS']
t = tempfile.mkdtemp(prefix='guest.')

def sh(c):
    subprocess.run(c, shell=True, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def threads(pid):
    o = {}
    for x in os.listdir('/proc/%d/task' % pid):
        f = open('/proc/%d/task/%s/stat' % (pid, x)).read()
        g = f[f.rindex(')') + 2:].split()
        o[x] = (f[f.index('(') + 1:f.rindex(')')], g[0], int(g[11]) + int(g[12]))
    return o

def monitor(cmd):
    s = socket.socket(socket.AF_UNIX); s.settimeout(1); s.connect(t + '/mon'); r = b''
    s.sendall(cmd.encode() + b'\n'); end = time.time() + 1
    try:
        while time.time() < end:
            b = s.recv(1 << 20)
            if not b:
                break
            r += b
    except socket.timeout:
        pass
    return r.decode('utf8', 'replace')

try:
    open(t + '/list', 'w').write('dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' % prog)
    sh('truncate -s 4M %s/root && %s/mkfs.krffs %s/root && STAGEIMAGE_DEPS=/dev/null %s/stageimage.krffs %s/list %s/root'
       % (t, kr, t, kr, t, t))
    q = ['qemu-system-x86_64', '-nodefaults', '-enable-kvm', '-cpu', 'host', '-smp', '4', '-kernel', kernel,
         '-initrd', t + '/root', '-append', 'console=ttyS0 ' + words, '-serial', 'file:' + out,
         '-debugcon', 'file:' + out + '.dbg', '-display', 'none', '-no-reboot',
         '-monitor', 'unix:%s/mon,server=on,wait=off' % t, '-gdb', 'unix:%s/gdb,server=on,wait=off' % t]
    if names:
        sh('truncate -s 1G %s/e2 %s/e4 && mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 -F %s/e2' % (t, t, t))
        q += ['-m', '2G']
        for d in ('e2', 'e4'):
            q += ['-drive', 'file=%s/%s,format=raw,if=virtio,cache=unsafe' % (t, d)]
    else:
        sh('truncate -s 16M %s/disk && mke2fs -q -t ext2 -b 4096 -F %s/disk' % (t, t))
        q += ['-m', '512', '-drive', 'file=%s/disk,format=raw,if=virtio' % t]
    began = time.time()
    p = subprocess.Popen(q, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        p.wait(float(limit))
        print('%s: ended in %.1f s' % (os.path.basename(out), time.time() - began))
    except subprocess.TimeoutExpired:
        a = threads(p.pid); time.sleep(1); b = threads(p.pid)
        r = ''.join('%s %s %s: %d ticks of 100 in 1 s\n' % ((x,) + b[x][:2] + (b[x][2] - a[x][2],)) for x in b if x in a)
        r += monitor('info registers -a')
        r += subprocess.run(['gdb', '-q', '-batch', '-nx', '-ex', 'target remote ' + t + '/gdb', '-ex', 'thread apply all bt 12',
                             '-ex', 'detach', kernel + '.debug'], capture_output=True, text=True, timeout=30).stdout
        open(out + '.read', 'w').write(r)
        try:
            p.wait(2)
            print('%s: ended once it was read' % os.path.basename(out))
        except subprocess.TimeoutExpired:
            print('%s: stands after %s s' % (os.path.basename(out), limit))
            p.kill(); p.wait()
finally:
    shutil.rmtree(t, ignore_errors=True)
