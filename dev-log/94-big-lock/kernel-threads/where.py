# where.py KERNEL.debug TICK...: the lines `site` of sites.py's kernel with names
# for the addresses, the most holds first.
import subprocess,sys,bisect
syms=[]
for l in subprocess.run(['nm','-n',sys.argv[1]],capture_output=True,text=True).stdout.splitlines():
    f=l.split()
    if len(f)==3 and f[1] in 'tT': syms.append((int(f[0],16),f[2]))
at=[a for a,_ in syms]
def name(x):
    v=int(x,16)
    if v==0: return ''
    i=bisect.bisect_right(at,v)-1
    return syms[i][1] if i>=0 else x
skip={'bkl_enter','bkl_take','bkl_take_as','bkl_try_enter','bkl_try','bkl_mark_hold','bkl_enter_open'}
for f in sys.argv[2:]:
    rows={}
    for l in open(f):
        w=l.split(' ')
        if w[0]=='sites_lost' and int(w[1]): print('lost',w[1].strip())
        if w[0]!='site': continue
        # a thread's name may hold blanks: count from the end
        pcs=[n for n in (name(x.strip()) for x in w[-7:]) if n and n not in skip]
        nr,holds,held,waited=w[-11],int(w[-10]),int(w[-9]),int(w[-8]); comm=' '.join(w[2:-11])
        k=(w[1],comm,nr,' < '.join(pcs))
        r=rows.setdefault(k,[0,0,0]); r[0]+=holds; r[1]+=held; r[2]+=waited
    print('== '+f)
    for k,r in sorted(rows.items(),key=lambda x:-x[1][0]):
        print('%6d %7d us %6d  %-3s %-15s %-5s %s'%(r[0],r[1],r[2],k[0],k[1],'' if k[2]=='9999' else k[2],k[3]))
