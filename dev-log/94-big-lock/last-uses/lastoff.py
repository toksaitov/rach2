# lastoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# that came with the last uses of the big lock: 1 the file's lock over the reading,
# the judgment and the store of its flags, 2 the lock over the time of the last
# warning of a write to /dev/cpu/N/msr. Any BIT, 1024 too, which leaves nothing
# out, holds each window open. A warning is due after 20 ms on all of them.
import sys
T = sys.argv[1] + '/rach2/sys/'
WAIT = '''extern volatile unsigned int last_off;
static void last_wait(void) { unsigned int n; if (last_off) for (n = 0; n < 300; n++) __asm__ __volatile__("pause"); }
'''
def edit(path, pairs):
    s = open(T + path).read()
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    s = s[:i] + ('' if path == 'syscall.c' else WAIT) + s[i:]
    for a, b in pairs:
        assert s.count(a) == 1, (path, a, s.count(a))
        s = s.replace(a, b)
    open(T + path, 'w').write(s)
edit('syscall.c', [('void init_syscall(void)\n{\n    uint32_t i;\n', '''extern volatile unsigned int last_off;
volatile unsigned int last_off;
void init_syscall(void)
{
    uint32_t i;

    last_off = kcmdline_has("off=1") ? 1 : kcmdline_has("off=2") ? 2 : kcmdline_has("off=1024") ? 1024 : 0;
''')])
edit('syscall_fs.c', [
 ('    vfs_node_lock(&ref);\n    rc = vfs_getattr(ref.mnt, ref.node, &st);\n    if (rc == 0) {\n        rc = fs_flags_rule(&st, want);\n    }\n',
  '    if (!(last_off & 1)) vfs_node_lock(&ref);\n    rc = vfs_getattr(ref.mnt, ref.node, &st);\n    if (rc == 0) {\n        rc = fs_flags_rule(&st, want);\n    }\n    last_wait();\n'),
 ('        rc = vfs_setattr(ref.mnt, ref.node, VFS_SET_FLAGS, &st);\n    }\n    vfs_node_unlock(&ref);\n',
  '        rc = vfs_setattr(ref.mnt, ref.node, VFS_SET_FLAGS, &st);\n    }\n    if (!(last_off & 1)) vfs_node_unlock(&ref);\n')])
edit('arch/x86/msrdev.c', [
 ('    uint32_t flags = spin_lock_irqsave(&warn_lock);\n', '    uint32_t flags = (last_off & 2) ? kirq_save() : spin_lock_irqsave(&warn_lock);\n'),
 ('MSR_WARN_SECONDS * 1000u;\n', '20u;\n\n    last_wait();\n'),
 ('    spin_unlock_irqrestore(&warn_lock, flags);\n', '    if (last_off & 2) kirq_restore(flags); else spin_unlock_irqrestore(&warn_lock, flags);\n')])
