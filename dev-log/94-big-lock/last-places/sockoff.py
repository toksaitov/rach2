# sockoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of sockets, FIFOs and eventfds: 1 the lock of the list of a process's pidfds,
# 2 the pipe's lock over the counts of its ends in a close, 4 the lock of the
# list of the pipes over the count of a pipe's opens, 8 the detach's wait for a
# doorbell's hangup, 16 the big lock of an irqfd's hangup. With any, and with
# 1024, which leaves nothing out, the windows they close are wide, and a freed
# region's record, interrupt controller and pipe are filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p):
    s = open(T + p).read()
    i = s.index('\n', s.index('\n#include "') + 1) + 1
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
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=1024"};
    uint32_t i;

    for (i = 0; i < 6; i++) if (kcmdline_has(words[i])) call_off = i < 5 ? 1u << i : 1024;
''')
save('syscall.c', s)

s = load('proc/pidfd.c')
LOCK, UNLOCK = 'flags = spin_lock_irqsave(&pf->tg->pidfd_lock);', 'spin_unlock_irqrestore(&pf->tg->pidfd_lock, flags);'
for f in ('struct pidfd *pidfd_of_ref(const', 'void pidfd_free(struct pidfd *pf)\n{'):
    s = within(s, f, LOCK, 'flags = (call_off & 1) ? 0 : spin_lock_irqsave(&pf->tg->pidfd_lock);')
    s = within(s, f, UNLOCK, 'if (!(call_off & 1)) ' + UNLOCK)
s = within(s, 'struct pidfd *pidfd_of_ref(const', '        pf->next = pf->tg->pidfds;\n', '        pf->next = pf->tg->pidfds;\n        call_wait(200);\n')
save('proc/pidfd.c', s)

s = load('ipc/pipe.c')
s = within(s, 'static void pipe_close(fd_entry_t *e)', '    pipe_lock(p, NULL);\n', '    if (!(call_off & 2)) pipe_lock(p, NULL);\n')
s = within(s, 'static void pipe_close(fd_entry_t *e)', '    pipe_unlock(p, NULL);\n', '    if (!(call_off & 2)) pipe_unlock(p, NULL);\n')
for k in ('read', 'write'):
    s = within(s, 'static void pipe_close(fd_entry_t *e)', '        p->%s_open--;\n' % k, '        { __typeof__(p->%s_open) v = p->%s_open; call_wait((call_off & 2) ? 20000 : 200); p->%s_open = v - 1; }\n' % (k, k, k))
s = within(s, 'static void pipe_info_put(pipe_t *p)', 'uint32_t irq = spin_lock_irqsave(&pipes_lock);\n    int last = --p->files == 0;\n',
 'uint32_t irq = (call_off & 4) ? 0 : spin_lock_irqsave(&pipes_lock);\n    __typeof__(p->files) v = p->files;\n    int last = v == 1;\n\n    call_wait((call_off & 4) ? 20000 : 200);\n    p->files = v - 1;\n')
s = within(s, 'static void pipe_info_put(pipe_t *p)', '    spin_unlock_irqrestore(&pipes_lock, irq);\n', '    if (!(call_off & 4)) spin_unlock_irqrestore(&pipes_lock, irq);\n')
save('ipc/pipe.c', s)

s = load('virtio/shmem.c')
s = within(s, 'static void vshm_bell_hangup(', '    b->vs->bells = 0;\n', '    call_wait(20000);\n    b->vs->bells = 0;\n')
s = within(s, 'static void vshm_bell_drop(', '    } else {\n', '    } else if (!(call_off & 8)) {\n')
s = within(s, 'static void vshm_free(struct vshm *vs)\n{', '    kfree(vs);\n', '    if (call_off) k_memset(vs, 0x6b, sizeof(*vs));\n    kfree(vs);\n')
save('virtio/shmem.c', s)

s = load('kvm/irq.c')
s = within(s, 'static void irqfd_hangup(', '    bkl_enter();\n    if (f->vm) {\n', '    if (!(call_off & 16)) bkl_enter();\n    if (f->vm) {\n        struct kvm_vm *was = f->vm;\n\n        call_wait(20000);\n        f->vm = was;\n')
s = within(s, 'static void irqfd_hangup(', '    bkl_exit();\n', '    if (!(call_off & 16)) bkl_exit();\n')
s = within(s, 'void kvm_irq_free(', '    kfree(iv);\n', '    if (call_off) k_memset(iv, 0x6b, sizeof(*iv));\n    kfree(iv);\n')
save('kvm/irq.c', s)
