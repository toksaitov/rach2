# hook11.py TREE: k11dev, 20 ms between the look at a device's owner and the store of its new bits or ACL; k11old, the store does not ask whether they are still the ones judged;
# k11hand, 1 ms before each check of the walk under the locks of a change.
import sys
r=sys.argv[1]
def e(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a); s=s.replace(a,b)
p=r+'/rach2/sys/fs/devfs.c'; s=open(p).read()
i=s.index('#include "../'); s=s[:i]+'#include "../cmdline.h"\n#include "../arch/x86/ps2mouse.h"\n'+s[i:]
e('    if (now.uid != ouid || now.gid != ogid) {\n','    if ((now.uid != ouid || now.gid != ogid) && !kcmdline_has("k11old")) {\n')
e('    if (now.mode != was->mode || now.uid != was->uid || now.gid != was->gid) {\n','    if ((now.mode != was->mode || now.uid != was->uid || now.gid != was->gid) &&\n        !kcmdline_has("k11old")) {\n')
e('        rc = dev_acl_put(','        if (kcmdline_has("k11dev") && current_fsuid() != 0) {\n            ps2mouse_msleep(20);\n        }\n        rc = dev_acl_put(')
open(p,'w').write(s)
p=r+'/rach2/sys/syscall_fs.c'; s=open(p).read()
s=s.replace('#include "cmdline.h"\n','#include "cmdline.h"\n#include "arch/x86/ps2mouse.h"\n',1)
e('        rc = devfs_setattr(name, ','        if (kcmdline_has("k11dev") && current_fsuid() != 0) {\n            ps2mouse_msleep(20);\n        }\n        rc = devfs_setattr(name, ',2)
open(p,'w').write(s)
# naked: a look at a KRFFS node without the big lock is counted; k11end, no walk of a call without the lock asks whether it ended on a KRFFS.
p=r+'/rach2/sys/fs/vfs.c'; s=open(p).read()
e('    if (!current_proc || !current_proc->walk_free || !nodes_big(ref->mnt) || bkl_held()) {\n','    if (!current_proc || !current_proc->walk_free || !nodes_big(ref->mnt) || bkl_held() ||\n        kcmdline_has("k11end")) {\n')
i=s.index('\nint vfs_getattr(struct vfs_mount *mnt'); j=s.index('{\n',i)+2; k=j-1
s=s[:k]+'''
    if (nodes_big(mnt) && !bkl_held()) {
        static unsigned naked;

        if ((naked++ & 63) == 0) {
            klog(KLOG_ERR, "share", "naked %u", naked);
        }
    }'''+s[k:]
open(p,'w').write(s)
