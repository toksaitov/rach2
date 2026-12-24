import sys,json,glob
sys.path.insert(0,'/tmp/start-1223-7')
import table as T
sets={'new':'/tmp/start-1224-names/unwatched/steam-unwatched*.json','eighth':'/tmp/start-1223-8/unwatched/steam-unwatched*.json','linux':'/tmp/start-1223-lin/6858/out.linux-unwatched/steam-unwatched*.json'}
sets['7th']='/tmp/start-1223-7/6858/out.41-39723e030-unwatched/steam-unwatched*.json'
sets['7th-ovl']='/tmp/start-1223-7/6858/out.43-39723e030-overlay/steam-unwatched*.json'
sets['7th-mem']='/tmp/start-1223-7/6858/out.44-39723e030-inmemory/steam-unwatched*.json'
R={}
for k,g in sets.items():
    rs=[json.load(open(f)) for f in sorted(glob.glob(g))]
    R[k]=rs
def mean(k,at):
    out={}
    for r in R[k]:
        for a,b in T.split(r)[at].items():
            if isinstance(b,(int,float)): out[a]=out.get(a,0)+b/len(R[k])
    return out
if __name__=='__main__':
    for at,name in enumerate(('time','kernel by cause','big lock, by who waited','counts')):
        ms={k:mean(k,at) for k in R}
        keys=[]
        for k in ms:
            for a in ms[k]:
                if a not in keys: keys.append(a)
        if at: keys.sort(key=lambda a:-(ms['new'].get(a,0)))
        print('==',name,{k:len(v) for k,v in R.items()})
        for a in keys: print('%-45s'%a[:45],*['%10.3f'%ms[k].get(a,0) for k in R])
    # raw cpu
    for k in R:
        for r in R[k]:
            n=r['counts']; print(k,r['window'],r['drawn'],'t %.2f'%n['t'],'usage %.2f'%n['usage'],'cpu',[round(x,2) for x in n['cpu']],'psi',{a:round(b,3) for a,b in n['psi'].items()},r.get('lost'))
