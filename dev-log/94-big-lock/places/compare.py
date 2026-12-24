import sys,re
a=open(sys.argv[1],errors='replace').read().split('\n'); b=open(sys.argv[2],errors='replace').read().split('\n')
sk=0; out=[]; names={}
for x,y in zip(a,b):
    if x==y: continue
    hx=x.partition(': ')[0]; name=hx.partition(' | ')[2]
    fx=re.split(r' (?=[a-z]+=)',x); fy=re.split(r' (?=[a-z]+=)',y)
    d=[(p,q) for p,q in zip(fx,fy) if p!=q]
    if '/..' in name and all(re.search(r'=-?2(,2,2)?:?$',q) for p,q in d):
        sk+=1; names[name]=names.get(name,0)+1; continue
    out.append((hx,d))
print('dotdot rows set aside:',sk,names); print('rest:',len(out))
for h,d in out[:int(sys.argv[3]) if len(sys.argv)>3 else 60]: print(h,'::',' ; '.join('%s -> %s'%(p[:70],q[:70]) for p,q in d)[:420])
