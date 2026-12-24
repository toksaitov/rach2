# why.py TREE: the kernel's log names each path that a connect, an open, an
# unlink or a chmod's kin leaves to the walk under the big lock, /proc, /sys and
# /dev apart, with the program. Test only.
import sys
f=sys.argv[1]+'/rach2/sys/syscall_fs.c'
s=open(f).read()
def one(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a[:80]); s=s.replace(a,b)
i=s.index('static int32_t open_named(const char *name, int flags')
s=s[:i]+'''static void why(const char *call, const char *path)
{
    if (!(path[0] == '/' && (path[1] == 'p' || path[1] == 's' || path[1] == 'd'))) {
        klog(KLOG_WARN, "why", "%s: %s: %s", current_proc->comm, call, path);
    }
}

'''+s[i:]
one('''        big = big_take();
        rc = socket_walk_locked(path, ref);''','''        why("connect", path);
        big = big_take();
        rc = socket_walk_locked(path, ref);''')
one('''    rc = absolute ? 0 : join_path_at(path, VFS_PATH_MAX, dirfd, (int)k_strlen(path), &end);
    if (rc >= 0) {
        rc = open_named(''','''    if (big) {
        why((flags & O_TMPFILE_BIT) ? "tmpfile" : (flags & O_CREAT) ? "create" : "open", path);
    }
    rc = absolute ? 0 : join_path_at(path, VFS_PATH_MAX, dirfd, (int)k_strlen(path), &end);
    if (rc >= 0) {
        rc = open_named(''')
open(f,'w').write(s)
