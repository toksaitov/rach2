"""guest.py KERNEL PROGRAM OUT "WORDS": PROGRAM as process 1 on KERNEL, x86-64
or i686, with four processors; OUT gets the serial port's text. The guest ends
itself. One that has not ended after LIMIT seconds is read before it is stopped:
the registers of its processors and the time of QEMU's threads, twice, a second
apart, go to OUT.regs. SMP, MEM and EXTRA change the machine."""
import os, shutil, socket, subprocess, sys, tempfile, time

def monitor(path, commands):
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(3)
    s.connect(path)
    got = b''
    for c in commands:
        s.sendall(c.encode() + b'\n')
        time.sleep(0.3)
        try:
            while not got.rstrip().endswith(b'(qemu)') or c:
                got += s.recv(1 << 20)
                c = ''
        except socket.timeout:
            pass
    return got.decode('utf8', 'replace')

def threads(pid):
    out = []
    for t in sorted(os.listdir('/proc/%d/task' % pid)):
        f = open('/proc/%d/task/%s/stat' % (pid, t)).read()
        rest = f[f.rindex(')') + 2:].split()
        out.append('%s state %s utime %s stime %s' % (f[:f.rindex(')') + 1], rest[0], rest[11], rest[12]))
    return '\n'.join(out) + '\n'

kernel, program, out, words = (sys.argv[1:] + [''])[:4]
top = os.path.dirname(os.path.abspath(__file__)) + '/../../../'
krffs = os.environ.get('KRFFS', top + 'build/krffs')
env = os.environ.get
d = tempfile.mkdtemp(prefix='guest.', dir=env('TMPDIR', '/tmp'))
try:
    open(d + '/list', 'w').write('dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' % program)
    subprocess.run('truncate -s 4M $d/root && $k/mkfs.krffs $d/root && $k/stageimage.krffs $d/list $d/root && '
                   'truncate -s 16M $d/disk && mke2fs -q -t ext2 -b 4096 -F $d/disk', shell=True, check=True,
                   env=dict(os.environ, d=d, k=krffs, STAGEIMAGE_DEPS='/dev/null'), stdout=subprocess.DEVNULL)
    q = subprocess.Popen(['qemu-system-x86_64', '-nodefaults', '-accel', 'kvm', '-cpu', 'host,invtsc=on',
                          '-smp', env('SMP', '4'), '-m', env('MEM', '512'), '-kernel', kernel,
                          '-append', 'panic=0 ' + words, '-initrd', d + '/root',
                          '-drive', 'file=%s/disk,format=raw,if=virtio' % d, '-serial', 'file:' + out,
                          '-display', 'none', '-no-reboot', '-monitor', 'unix:%s/mon,server=on,wait=off' % d]
                         + env('EXTRA', '').split(), stdin=subprocess.DEVNULL)
    try:
        q.wait(float(env('LIMIT', '90')))
    except subprocess.TimeoutExpired:
        with open(out + '.regs', 'w') as f:
            f.write(time.strftime('%H:%M:%S load ') + open('/proc/loadavg').read())
            for turn in range(2):
                f.write(threads(q.pid) + monitor(d + '/mon', ['info registers -a']))
                time.sleep(1)
            f.write(monitor(d + '/mon', ['info lapic %d' % c for c in range(4)]))
        q.kill()
        q.wait()
        print('%s: not ended; its registers are in %s.regs' % (out, out))
        sys.exit(1)
finally:
    shutil.rmtree(d, ignore_errors=True)
