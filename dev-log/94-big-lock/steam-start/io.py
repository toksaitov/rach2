import sys; sys.path.insert(0,'.')
import d
from collections import Counter,defaultdict
tag=sys.argv[1]
sy=d.syms('sym-%s.txt'%tag)
R=[]
for l in open('../io/%s.log'%tag):
    w=l.split()
    if len(w)!=17: continue
    k,comm=w[0],w[1]; at,us,lba,n,fl,pid=[int(x,16) for x in w[2:8]]
    fr=[d.res(sy,a) for a in w[8:]]; fr=[x.split('.')[0] for x in fr if x]
    R.append((at,k,comm,us,lba,n,fl,pid,fr))
R.sort(key=lambda r:r[0])
if __name__=='__main__':
    t0=R[0][0]; print(len(R),'rows over %.1f s'%((R[-1][0]-t0)/1e6))
    c=Counter(r[1] for r in R); print(c, {k:sum(r[5] for r in R if r[1]==k)//2 for k in c},'KiB', {k:round(sum(r[3] for r in R if r[1]==k)/1e3) for k in c},'ms')
    g=defaultdict(lambda:[0,0,0])
    for at,k,comm,us,lba,n,fl,pid,fr in R:
        fr=[f for f in fr if f not in('block_request_flags','block_read_frames','block_flush','transfer')]
        x=g[(k,comm[:12],' < '.join(fr[:7]))]; x[0]+=1; x[1]+=n/2; x[2]+=us/1e3
    for a,b in sorted(g.items(),key=lambda q:-q[1][2])[:int(sys.argv[2])]: print('%5d %7d KiB %7.1f ms  %s %s | %s'%(*b,*a))
