# hook7.py TREE: boot words for the controls of the shared directories.
# shwin opens the windows; shown leaves the hold of a process's own directory till after
# the record's lock, shcwd the same for a call's text and pair, shfollow the count of the
# store after a move, shns the mutex of nsfs's own mount, shlink the count of a mount a
# link of /proc names, shdeep the entry of a mount below two names.
import sys,re
r=sys.argv[1]
def load(p):
    global s,path
    path=r+'/rach2/sys/'+p; s=open(path).read()
def e(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a[:100]); s=s.replace(a,b)
def save(): open(path,'w').write(s)
decl='int sh_word(int bit);\nvoid sh_look(const char *where, const struct vfs_mount *m);\nvoid sh_open(unsigned us);\nvoid ps2mouse_msleep(unsigned int ms);\n'
load('fs/vfs.c')
e('static int mount_slots;\n','''static int mount_slots;
'''+decl+'''int sh_word(int bit)
{
    static int w = -1;

    if (w < 0) {
        w = (kcmdline_has("shwin") ? 1 : 0) | (kcmdline_has("shown") ? 2 : 0) | (kcmdline_has("shcwd") ? 4 : 0) | (kcmdline_has("shfollow") ? 8 : 0) | (kcmdline_has("shns") ? 16 : 0) | (kcmdline_has("shlink") ? 32 : 0) | (kcmdline_has("shdeep") ? 64 : 0) | (kcmdline_has("shstamp") ? 128 : 0);
    }
    return w & bit;
}
void sh_open(unsigned us)
{
    if (sh_word(1)) {
        k_udelay(us);
    }
}
static int sh_there(const struct vfs_mount *m)
{
    int i, there = 0;

    rcu_read_lock();
    for (i = 0; i < mount_slots; i++) {
        there |= mounts[i] == m;
    }
    rcu_read_unlock();
    return there;
}
static unsigned sh_gone;
void sh_look(const char *where, const struct vfs_mount *m)
{
    if (m && !sh_there(m) && sh_gone++ < 5) {
        klog(KLOG_ERR, "share", "%s: the mount in use is gone", where);
    }
}
''')
i=s.index('#include "../'); s=s[:i]+'#include "../cmdline.h"\n#include "../udelay.h"\n'+s[i:]
e('''static int own_dir_enter(struct vfs_ref *r, void (*own)(struct vfs_ref *))
{
    struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    uint32_t flags = 0;
    int big = 0, rc;
''','''static int own_dir_enter(struct vfs_ref *r, void (*own)(struct vfs_ref *))
{
    struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    uint32_t flags = 0;
    int big = 0, rc;

    if (sh_word(2)) {
        own(r);
        ps2mouse_msleep(2);
        sh_look("own_dir_enter", r->mnt);
        if (r->mnt && !sh_there(r->mnt)) {
            return -EBUSY;
        }
    }
''')
m=re.search(r'^static int own_dir_enter\(.*?^}\n',s,re.S|re.M); b=m.group(0)
assert b.count('    node_unlock(big);\n    return rc;\n')==1
b=b.replace('    node_unlock(big);\n    return rc;\n','    node_unlock(big);\n    if (rc == 0) {\n        sh_open(100);\n        sh_look("own_dir held", r->mnt);\n    }\n    return rc;\n')
s=s[:m.start()]+b+s[m.end():]
m=re.search(r'^void vfs_cwd_hold\(.*?^}\n',s,re.S|re.M); b=m.group(0)
b=b.replace('    int big = 0, rc;\n','''    int big = 0, rc;

    if (sh_word(4)) {
        own_cwd(at);
        ps2mouse_msleep(2);
        sh_look("vfs_cwd_hold", at->mnt);
        if (at->mnt && !sh_there(at->mnt)) {
            own_cwd(at);
        }
    }
''').replace('    node_unlock(big);\n','    node_unlock(big);\n    sh_open(100);\n    sh_look("cwd held", at->mnt);\n')
s=s[:m.start()]+b+s[m.end():]
e('''        m = found;
        walk_go_entered(w, m, m->root);''','''        m = found;
        if (sh_word(64)) {
            vfs_leave(m);
        }
        sh_open(100);
        sh_look("deep mount", m);
        if (sh_word(64)) {
            if (!sh_there(m) || vfs_enter(m) != 0) {
                return WALK_AGAIN;
            }
        }
        walk_go_entered(w, m, m->root);''')
m=re.search(r'^static int walk_to_mount\(.*?^}\n',s,re.S|re.M); b=m.group(0); print(b)
i=b.index('{\n')+2; j=b.index('\n\n',i)+2
b=b[:j]+'''    if (sh_word(32)) {
        if (to->node) {
            vfs_ref_put(to);
        }
        mount_put_reap(to->mnt);
        sh_open(100);
        sh_look("link's mount", to->mnt);
        return !sh_there(to->mnt) ? WALK_AGAIN : walk_go(w, to->mnt, to->mnt->root);
    }
    sh_open(100);
    sh_look("link held", to->mnt);
'''+b[j:]
s=s[:m.start()]+b+s[m.end():]
save()
load('fs/vfs_prop.c')
s=s.replace('#include "../lib/kerrno.h"\n','#include "../klog.h"\n#include "../lib/kerrno.h"\n',1)
i=s.index('/* What `cwd_follow` moves'); s=s[:i]+decl+s[i:]
e('''    next.since = &since;
    return vfs_dirs_store(fs, &next, NULL);''','''    next.since = sh_word(8) ? NULL : &since;
    sh_open(100);
    {
        int rc = vfs_dirs_store(fs, &next, NULL);
        static unsigned n;

        if (rc == -EAGAIN && n++ < 3) {
            klog(KLOG_ERR, "share", "a follow began again");
        }
        return rc;
    }''')
save()
load('fs/nsfs.c')
e('#include "../lib/kerrno.h"\n','#include "../klog.h"\n#include "../lib/kerrno.h"\n')
i=s.index('/** The kernel\'s mount of nsfs, made'); s=s[:i]+decl+s[i:]
e('    mutex_lock(&nsfs_making);\n    m = nsfs_kernel;\n','    if (!sh_word(16)) {\n        mutex_lock(&nsfs_making);\n    }\n    m = nsfs_kernel;\n    if (sh_word(1)) {\n        ps2mouse_msleep(2);\n    }\n')
e('        if (m) {\n            m->source_dev','        if (m && nsfs_kernel) {\n            klog(KLOG_ERR, "share", "nsfs has two mounts");\n        }\n        if (m) {\n            m->source_dev')
e('    mutex_unlock(&nsfs_making);\n    return m;','    if (!sh_word(16)) {\n        mutex_unlock(&nsfs_making);\n    }\n    return m;')
save()
load('syscall_fs.c')
i=s.index('/** Store `to` in the caller\'s own directories (`vfs_dirs_store`), which'); s=s[:i]+decl+'int kcmdline_has(const char *key);\n'+s[i:]
e("""    current_proc->walk_consume = &st;
    rc = fchdir_locked(entry);""","""    current_proc->walk_consume = sh_word(128) ? NULL : &st;
    rc = fchdir_locked(entry);""")
e("""        if (rc == 0) {
            rc = cwd_enter(path, ref.mnt, ref.node);
        }""","""        if (rc == 0) {
            if (sh_word(1) && kcmdline_has("once")) {
                ps2mouse_msleep(4);
            }
            rc = cwd_enter(path, ref.mnt, ref.node);
        }""")
e("""    rc = fchdir_unlocked(entry);
    if (rc == CALL_LOCKED) {""","""    rc = sh_word(1) && kcmdline_has("once") ? CALL_LOCKED : fchdir_unlocked(entry);
    if (rc == CALL_LOCKED) {""")
save()
