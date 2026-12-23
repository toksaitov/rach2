"""calls.py BEFORE AFTER: compare the lines of bkl/calls in two outputs of
socks.c, x86-64: the calls, and the holds and microseconds held for each."""
import re,sys,collections
N={0:'read',1:'write',3:'close',7:'poll',19:'readv',20:'writev',41:'socket',42:'connect',43:'accept',44:'sendto',45:'recvfrom',46:'sendmsg',47:'recvmsg',48:'shutdown',49:'bind',50:'listen',54:'setsockopt',72:'fcntl',288:'accept4'}
def load(p):
    d=collections.defaultdict(lambda:[0,0,0,0])
    for l in open(p,'rb'):
        m=re.match(rb'calls: \S+ (syscall|take|slept) (\d+) (\d+) \d+ (\d+) (\d+) (\d+)',l)
        if m:
            k=(m[1].decode(),int(m[2]))
            for i in range(4): d[k][i]+=int(m[3+i])
    return d
a,b=load(sys.argv[1]),load(sys.argv[2])
print('call         before: calls holds/call held_us/call | after: calls holds/call held_us/call')
for n,name in N.items():
    x,y=a[('syscall',n)],b[('syscall',n)]
    if x[0] or y[0]:
        f=lambda v:'%8d %6.2f %7.2f'%(v[0],v[1]/max(v[0],1),v[2]/max(v[0],1))
        sx,sy=a[('slept',n)],b[('slept',n)]
        print('%-11s'%name,f(x),'|',f(y),'| slept holds %d -> %d'%(sx[1],sy[1]))
for p,d in(('before',a),('after',b)):
    print(p,'held ms all calls',sum(v[2] for k,v in d.items() if k[0]=='syscall')//1000,'waited',sum(v[3] for k,v in d.items() if k[0]=='syscall')//1000)
