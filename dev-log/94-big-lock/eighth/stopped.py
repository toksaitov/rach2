# stopped.py KERNEL PROGRAM OUT LIMIT [CPUS]: PROGRAM as process 1 of a guest on
# KERNEL, with the console in OUT. A guest that has not ended after LIMIT
# seconds leaves OUT.regs before it is killed: twice, a second apart, the time
# each thread of QEMU has used and the registers of each processor. Threads
# that use no time at HLT are the guest's fault; threads that run at one plain
# instruction are the host's. KRFFS names the directory of mkfs.krffs.
import subprocess,sys,os,tempfile,time,socket,shutil
k,prog,out,limit=sys.argv[1:5]; cpus=sys.argv[5] if len(sys.argv)>5 else '4'
kr=os.environ['KRFFS']; t=tempfile.mkdtemp(prefix='guest.',dir='/tmp')
def sh(c): subprocess.run(c,shell=True,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
def mon(cmds):
    s=socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(t+'/mon'); r=b''
    for c in cmds:
        s.sendall(c.encode()+b'\n'); time.sleep(0.4)
        try:
            while True:
                b=s.recv(1<<20)
                if not b: break
                r+=b
                if b.rstrip().endswith(b'(qemu)'): break
        except socket.timeout: pass
    return r.decode('utf8','replace')
try:
    open(t+'/list','w').write('dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n'%prog)
    sh('truncate -s 4M %s/root && %s/mkfs.krffs %s/root && STAGEIMAGE_DEPS=/dev/null %s/stageimage.krffs %s/list %s/root && truncate -s 16M %s/disk && mke2fs -q -t ext2 -b 4096 -F %s/disk'%(t,kr,t,kr,t,t,t,t))
    t0=time.time()
    q=subprocess.Popen(['qemu-system-x86_64','-nodefaults','-enable-kvm','-cpu','host','-smp',cpus,'-m','512','-kernel',k,'-initrd',t+'/root','-drive','file=%s/disk,format=raw,if=virtio'%t,'-serial','file:'+out,'-display','none','-no-reboot','-monitor','unix:%s/mon,server=on,wait=off'%t],stdin=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        q.wait(float(limit)); print('%s: ended in %.1f s'%(os.path.basename(out),time.time()-t0))
    except subprocess.TimeoutExpired:
        def th():
            o=[]
            for x in sorted(os.listdir('/proc/%d/task'%q.pid)):
                f=open('/proc/%d/task/%s/stat'%(q.pid,x)).read(); n=f[f.index('(')+1:f.rindex(')')]; g=f[f.rindex(')')+2:].split(); o.append('%s %s %s utime %s stime %s'%(x,n,g[0],g[11],g[12]))
            return '\n'.join(o)
        at=time.strftime('%H:%M:%S'); h1=th(); r=mon(['info registers -a']); time.sleep(1); h2=th(); r2=mon(['info registers -a','info lapic 0','info lapic 1','info lapic 2','info lapic 3'])
        r=at+' load '+open('/proc/loadavg').read()+h1+'\n-- 1 s later\n'+h2+'\n'+r
        open(out+'.regs','w').write(r+'\n=====\n'+r2); 
        if os.environ.get('HOLD'): print('%s: HELD %s pid %d'%(out,t,q.pid),flush=True); q.wait()
        q.kill(); q.wait(); print('%s: HUNG'%os.path.basename(out))
finally: shutil.rmtree(t,ignore_errors=True)
