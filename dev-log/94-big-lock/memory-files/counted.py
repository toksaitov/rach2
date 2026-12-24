# counted.py KERNEL.debug PROFILE [chains]: the calls of tmpfs.c's and shmem.c's
# functions under the big lock that count.py's kernel counted, by system call
# and function, or with `chains` by their callers too.
import sys,subprocess,collections
k,p=sys.argv[1:3]; deep=len(sys.argv)>3
syms=[]
for l in subprocess.run(['nm','-n',k],capture_output=True,text=True).stdout.splitlines():
    f=l.split()
    if len(f)==3 and f[1] in 'tT': syms.append((int(f[0],16),f[2]))
import bisect
keys=[s[0] for s in syms]
name=lambda a:syms[bisect.bisect_right(keys,a)-1][1] if a else ''
c=collections.Counter()
for l in open(p):
    f=l.split()
    if not f or f[0] not in('syscall','ioctl','vector','take','kernel'): continue
    h=[int(x,16) for x in f[2:-1] if x.startswith('0x')]
    comm=h[-1].to_bytes(8,'little').rstrip(b'\0').decode('latin1').replace(' ','_')
    n=[name(a) for a in h[-8:-1] if a]
    f[1]+=' ['+comm+']'
    c[(f[0]+' '+f[1],)+(tuple(n) if deep else (n[0],))]+=int(f[-1])
for key,v in c.most_common(int(sys.argv[4]) if len(sys.argv)>4 else 60): print(v,*key)
print(sum(c.values()),'all')
