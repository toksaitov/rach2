# execoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of execve: 1 the second judgement of a set-id program's caller, under the
# lock of the node, 2 the one hold in which a thread leaves
# its directories and their count falls, 4 the list lock over the exchange of
# two threads' ids, 8 the lock of the list of the programs that run. With any,
# and with 1024, which leaves nothing out, the windows they close are wide
# and an ended address space is filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p):
    s = open(T + p).read()
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    return s if p == 'syscall.c' else s[:i] + '\nextern unsigned int call_off;\nvoid call_wait(unsigned int n);\n' + s[i:]
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''
unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) while (n--) __asm__ __volatile__("pause"); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=1024"};
    uint32_t i;

    for (i = 0; i < 5; i++) if (kcmdline_has(words[i])) call_off = i < 4 ? 1u << i : 1024;
''')
save('syscall.c', s)

s = load('syscall_proc.c')
s = within(s, 'static int32_t exec_check(', '        rc = cred_access_attrs(ref, vst, CRED_X, 0);\n',
 '        rc = cred_access_attrs(ref, vst, CRED_X, 0);\n        call_wait(1000);\n        if (rc == 0) rc = vfs_getattr(ref->mnt, ref->node, vst);\n')
s = within(s, 'static void exec_judge_setid(', '    if (!(st->mode', '    if ((call_off & 1) || !(st->mode')
s = within(s, 'static void exec_judge_setid(', 'vfs_getattr(ref->mnt, ref->node, st) != 0 ||', 'vfs_getattr(ref->mnt, ref->node, st) != 0 || (call_wait(1000), 0) ||')
s = within(s, 'static struct fs_struct *fs_exchange(process_t *p, struct fs_struct *fs)', '    p->fs = fs;\n    if (was) {\n',
 '    p->fs = fs;\n    if ((call_off & 2) && was) spin_unlock(&was->lock);\n    call_wait((call_off & 2) ? 20000 : 1000);\n    if ((call_off & 2) && was) spin_lock(&was->lock);\n    if (was) {\n')
save('syscall_proc.c', s)

s = load('proc/process.c')
s = within(s, 'void proc_exchange_pids(', 'uint32_t flags = tasklist_write_lock(), irq', 'uint32_t flags = (call_off & 4) ? 0 : tasklist_write_lock(), irq')
s = within(s, 'void proc_exchange_pids(', '    pid_remove(b);\n', '    pid_remove(b);\n    call_wait((call_off & 4) ? 20000 : 2000);\n')
s = within(s, 'void proc_exchange_pids(', '    tasklist_write_unlock(flags);\n', '    if (!(call_off & 4)) tasklist_write_unlock(flags);\n')
save('proc/process.c', s)

s = load('mm/mm.c')
s = within(s, 'static void exe_list_add(', 'uint32_t flags = spin_lock_irqsave(&exe_lock);', 'uint32_t flags = 0;\n\n    if (!(call_off & 8)) flags = spin_lock_irqsave(&exe_lock);')
s = within(s, 'static void exe_list_add(', '    mm->exe_next = exe_list;\n', '    mm->exe_next = exe_list;\n    call_wait((call_off & 8) ? 20000 : 500);\n')
s = within(s, 'static void exe_list_add(', '    spin_unlock_irqrestore(&exe_lock, flags);\n', '    if (!(call_off & 8)) spin_unlock_irqrestore(&exe_lock, flags);\n')
s = within(s, 'void mm_unhold(', '    kfree(mm);\n', '    if (call_off) k_memset(mm, 0x6b, sizeof(*mm));\n    kfree(mm);\n')
save('mm/mm.c', s)
