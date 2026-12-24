# hook12.py TREE: k11hand, every second check of the walk before a change says that something came meanwhile.
import sys
p=sys.argv[1]+'/rach2/sys/syscall_fs.c'; s=open(p).read()
i=s.index('\nstatic int walk_handoff('); j=s.index('    return !st ||',i)
s=s[:j]+'    static unsigned n;\n\n    if (st && (n++ & 1) == 0 && kcmdline_has("k11hand")) {\n        return CALL_AGAIN;\n    }\n'+s[j:]
open(p,'w').write(s)
