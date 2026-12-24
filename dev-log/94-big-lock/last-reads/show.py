# show.py KERNEL.debug [-n N] [-c CALL,...] TICK...: the lines `site` with names,
# by call, file and callers, the most holds first; a total for each call.
import subprocess,sys,bisect,re
a=sys.argv[1:]; dbg=a.pop(0); top=40; want=None; short=False
while a[0].startswith('-'):
    o=a.pop(0)
    if o=='-n': top=int(a.pop(0))
    if o=='-c': want=set(a.pop(0).split(','))
    if o=='-f': short=True
syms=[]
for l in subprocess.run(['nm','-n',dbg],capture_output=True,text=True).stdout.splitlines():
    f=l.split()
    if len(f)==3: syms.append((int(f[0],16),f[2]))
at=[x for x,_ in syms]
def name(v):
    if v==0: return ''
    i=bisect.bisect_right(at,v)-1
    return syms[i][1] if i>=0 else hex(v)
skip={'bkl_enter','bkl_take','bkl_take_as','bkl_try_enter','bkl_try','bkl_mark_hold','bkl_enter_open','bkl_acquire','big_take','isr_syscall','_isr_router','syscall_run','syscall_handler','isr_syscall_entry','_dispatch','isr_router_locked'}
for f in a:
    rows={}; tot={}
    for l in open(f):
        w=l.split()
        if not w: continue
        if w[0]=='sites_lost' and int(w[1]): print('lost',w[1])
        if w[0]!='site': continue
        irq,comm,file,nr=w[1:5]; holds,held,waited,mx=map(int,w[5:9])
        pcs=[n for n in (name(int(x,16)) for x in w[9:16]) if n and n not in skip]
        m=re.match(r't(..)@([0-9a-f]{16})$',file)
        if m: file='t'+m.group(1)+'@'+(name(int(m.group(2),16)) if int(m.group(2),16) else '-')
        if irq=='irq': nr='irq'
        t=tot.setdefault(nr,[0,0]); t[0]+=holds; t[1]+=held
        if want and nr not in want: continue
        k=(comm if not short else '',nr,file,' < '.join(pcs[:5]))
        r=rows.setdefault(k,[0,0,0]); r[0]+=holds; r[1]+=held; r[2]=max(r[2],mx)
    print('== '+f)
    if not want: print(' '.join('%s:%d/%dus'%(k,v[0],v[1]) for k,v in sorted(tot.items(),key=lambda x:-x[1][0])[:45]))
    for k,r in sorted(rows.items(),key=lambda x:-x[1][0])[:top]:
        print('%6d %7d us max %6d  %-15s %-5s %-34s %s'%(r[0],r[1],r[2],k[0],k[1],k[2],k[3]))
