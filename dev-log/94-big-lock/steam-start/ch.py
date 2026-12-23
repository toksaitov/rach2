import sys; sys.path.insert(0,'.')
import d
from collections import Counter
def ch(k,cause,n,ent=None):
    c=Counter()
    for cs,en,fr,ms in d.rows(k,d.S[k]):
        if cs==cause and (not ent or en in ent): c[' < '.join(x.replace('.constprop.0','').replace('.isra.0','').replace('.part.0','') for x in fr[:4])]+=ms
    print('---',k,cause,ent or '',round(sum(c.values())))
    for a,b in c.most_common(n): print('%.0f %s'%(b,a))
ch('new','rename, unlink, make a name',26)
ch('new','sockets',30)
ch('new','read, write',22)
ch('new','fsync',14)
ch('new','names: open, stat, access, close',30)
