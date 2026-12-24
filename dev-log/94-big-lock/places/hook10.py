# hook10.py TREE: boot words for the walk: k10off, no change gives way; k10stray, no walk asks whether it stands on a KRFFS without the lock.
import sys
r=sys.argv[1]
p=r+'/rach2/sys/fs/walkseq.c'; s=open(p).read()
i=s.index('#include "../'); s=s[:i]+'#include "../cmdline.h"\n'+s[i:]
a='    if (current_proc && w.by && seq_crowded()) {\n'; assert s.count(a)==1
s=s.replace(a,'    if (current_proc && w.by && seq_crowded() && !kcmdline_has("k10off")) {\n'); open(p,'w').write(s)
# k10big: every walk begins in WALK_BIG, and none of `resolve_once` answers; k10free: big_take takes nothing.
p=r+'/rach2/sys/fs/vfs.c'; s=open(p).read()
i=s.index('#include "../'); s=s[:i]+'#include "../cmdline.h"\n#include "../arch/x86/ps2mouse.h"\n'+s[i:]
def e(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a); s=s.replace(a,b)
e('    full = !start && path_buf_start(path, &held, &rest) < 0;\n','    full = (!start && path_buf_start(path, &held, &rest) < 0) || kcmdline_has("k10big");\n')
e('    if (!path || !vfs_root_mounted() || (!start && path_buf_start(path, &held, &rest) != 0) ||\n','    if (kcmdline_has("k10big")) {\n        return VFS_CACHED_MISS;\n    }\n    if (!path || !vfs_root_mounted() || (!start && path_buf_start(path, &held, &rest) != 0) ||\n')
e('           ((!w->locked && nodes_big(w->cur.mnt)) || !walk_seen_calm(w->seen));\n','           (k10_stray(w) || !walk_seen_calm(w->seen));\n')
e('static __inline__ int walk_big_moved(struct walk *w)\n','static int k10_stray(struct walk *w)\n{\n    static unsigned n;\n\n    if (w->locked || !nodes_big(w->cur.mnt)) {\n        return 0;\n    }\n    if ((n++ & 1023) == 0) {\n        klog(KLOG_ERR, "share", "stray %u", n);\n    }\n    return !kcmdline_has("k10stray");\n}\nstatic __inline__ int walk_big_moved(struct walk *w)\n')
e('    w->locked = mounts_big();\n','    w->locked = mounts_big();\n    if (!w->locked && kcmdline_has("k10win")) {\n        ps2mouse_msleep(1);\n    }\n')
e('    if (flags & VFS_WALK_LOCK) {\n        vfs_walk_unlock(ref->mnt);\n    }\n    vfs_ref_release(ref);\n    return 1;\n','    {\n        static unsigned n;\n\n        if ((n++ & 63) == 0) {\n            klog(KLOG_ERR, "share", "restart %u", n);\n        }\n    }\n    if (flags & VFS_WALK_LOCK) {\n        vfs_walk_unlock(ref->mnt);\n    }\n    vfs_ref_release(ref);\n    return 1;\n')
open(p,'w').write(s)
p=r+'/rach2/sys/syscall_fs.c'; s=open(p).read()
i=s.index('#include "'); s=s[:i]+'#include "cmdline.h"\n'+s[i:]
e('''static int big_take(void)
{
    if (bkl_held()) {''','''static int big_take(void)
{
    if (bkl_held() || kcmdline_has("k10free")) {''')
open(p,'w').write(s)
