"""Attribute each second's waits to the entries that held the lock then, by held time and by held time times mean hold."""
import json,sys,glob,collections
R=sys.argv[1]; fs=sorted(glob.glob(R+"/out.[23]-joined/steam-warm*.json"))
late=float(sys.argv[2]) if len(sys.argv)>2 else 0
A=collections.Counter(); B=collections.Counter(); H=collections.Counter(); total=0
for f in fs:
    r=json.load(open(f))
    for s in r["seconds"]:
        t=s["t"]-r["uptime"]
        if t<late: continue
        c={k:v for k,v in s.get("calls",{}).items() if v and not k.startswith(("ioctl","slept"))}
        W=sum(v[4] for v in c.values())/1e3
        h=sum(v[3] for v in c.values()); q=sum(v[3]*v[3]/v[2] for v in c.values() if v[2])
        total+=W
        for k,v in c.items():
            if not v[2]: continue
            H[k]+=v[3]/1e3; A[k]+=W*v[3]/h; B[k]+=W*(v[3]*v[3]/v[2])/q
m=len(fs)
print("waits from second %g: %.0f ms a start"%(late,total/m))
for k,x in A.most_common(26): print("%-24s held %5.0f ms  waits by held %4.0f ms  by held*mean %4.0f ms"%(k,H[k]/m,x/m,B[k]/m))
