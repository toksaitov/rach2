import sys,bisect
import t,table as T
def syms(f,off=0):
    s=[]
    for l in open(f):
        w=l.split()
        if len(w)==3 and w[1] in 'tTwW': s.append((int(w[0],16)+off,w[2]))
    return s
S={'new':syms('sym-new.txt')}
import json
def res(sy,a):
    a=int(a,16)
    if not a: return None
    i=bisect.bisect_right(sy,(a,'~'))-1
    return sy[i][1] if i>=0 and a-sy[i][0]<200000 else hex(a)
def rows(k,sy):
    for r in t.R[k]:
        for key,c in r['profile'].items():
            w=key.split(); fr=[x for x in (res(sy,a) for a in w[2:]) if x]
            yield T.cause(' '.join(w[:2])),' '.join(w[:2]),fr,c*4.0/len(t.R[k])
S['linux']=syms('/nix/store/798x9p35aircplvplk25qfjyp03sn896-linux-6.18.67/System.map',0x31400000)
def show(cause,k,n=14,by='entry'):
    e,leaf,inc={}, {}, {}; tot=0
    for c,en,fr,ms in rows(k,S[k]):
        if c!=cause: continue
        tot+=ms; e[en]=e.get(en,0)+ms
        if fr: leaf[fr[0]]=leaf.get(fr[0],0)+ms
        for x in set(fr): inc[x]=inc.get(x,0)+ms
    f=lambda d,m:', '.join('%s %.0f'%(a,b) for a,b in sorted(d.items(),key=lambda x:-x[1])[:m])
    print('--- %s %s %.0f ms\n entry: %s\n leaf: %s\n within: %s'%(k,cause,tot,f(e,10),f(leaf,n),f(inc,n+12)))
