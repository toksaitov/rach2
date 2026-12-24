# ipcoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the System V objects and the POSIX queues: 1 the object's lock, 2 the
# tables' mutex, 4 the count of callers that attach, 8 the lock of a process's
# adjustments, 16 a POSIX queue's lock, 32 the names' lock, 64 the grace period.
import sys, re
T = sys.argv[1] + '/rach2/sys/'
def edit(path, pairs):
    s = open(T + path).read()
    for a, b, n in pairs:
        assert s.count(a) == n, (path, a, s.count(a))
        s = s.replace(a, b)
    open(T + path, 'w').write(s)
s = open(T + 'ipc/sysv.c').read()
i = s.index('static struct mutex ids_lock')
s = s[:i] + '''unsigned int ipc_off;
''' + s[i:]
s = s.replace('mutex_lock(&ids_lock);', 'if (!(ipc_off & 2)) mutex_lock(&ids_lock);')
s = s.replace('mutex_unlock(&ids_lock);', 'if (!(ipc_off & 2)) mutex_unlock(&ids_lock);')
def one(a, b):
    global s
    assert s.count(a) == 1, (a, s.count(a))
    s = s.replace(a, b)
one('    return spin_lock_irqsave(&p->lock);', '    if (ipc_off & 1) return kirq_save();\n    return spin_lock_irqsave(&p->lock);')
one('    spin_unlock_irqrestore(&p->lock, flags);', '    if (ipc_off & 1) { kirq_restore(flags); return; }\n    spin_unlock_irqrestore(&p->lock, flags);')
one('        spin_lock(&set->perm.lock);', '        if (!(ipc_off & 1)) spin_lock(&set->perm.lock);')
one('        spin_unlock(&set->perm.lock);', '        if (!(ipc_off & 1)) spin_unlock(&set->perm.lock);')
one('s->attaching == 0 &&', '(s->attaching == 0 || (ipc_off & 4)) &&')
assert s.count('spin_lock_irqsave(&tg->sem_undo_lock)') == 2
s = s.replace('spin_lock_irqsave(&tg->sem_undo_lock)', '((ipc_off & 8) ? kirq_save() : spin_lock_irqsave(&tg->sem_undo_lock))')
s = s.replace('spin_unlock_irqrestore(&tg->sem_undo_lock, flags);', 'if (ipc_off & 8) kirq_restore(flags); else spin_unlock_irqrestore(&tg->sem_undo_lock, flags);')
one('        call_rcu(&p->rcu, sysv_free_rcu);', '        if (ipc_off & 64) sysv_free_rcu(&p->rcu); else call_rcu(&p->rcu, sysv_free_rcu);')
if '"../lib/kirq.h"' not in s:
    s = s.replace('#include "../lib/kstring.h"', '#include "../lib/kirq.h"\n#include "../lib/kstring.h"', 1)
open(T + 'ipc/sysv.c', 'w').write(s)
s = open(T + 'ipc/mqueue.c').read()
for l, bit in (('&q->lock', 16), ('&mq_names', 32)):
    s = s.replace('spin_lock_irqsave(%s)' % l, '((ipc_off & %d) ? kirq_save() : spin_lock_irqsave(%s))' % (bit, l))
    s = s.replace('spin_unlock_irqrestore(%s, flags);' % l, '{ if (ipc_off & %d) kirq_restore(flags); else spin_unlock_irqrestore(%s, flags); }' % (bit, l))
i = s.index('/* The longest name, the priorities')
s = s[:i] + 'extern unsigned int ipc_off;\n' + s[i:]
if '"../lib/kirq.h"' not in s:
    s = s.replace('#include "../lib/kstring.h"', '#include "../lib/kirq.h"\n#include "../lib/kstring.h"', 1)
open(T + 'ipc/mqueue.c', 'w').write(s)
edit('syscall.c', [('static void syscall_ipc_unlock(void)\n{\n', '''extern unsigned int ipc_off;
static void syscall_ipc_unlock(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64"};
    unsigned int k;
''', 1)])
s = open(T + 'syscall.c').read()
i = s.index('static void syscall_ipc_unlock(void)'); j = s.index('    uint32_t i;\n\n', i)
s = s[:j] + '    uint32_t i;\n\n    for (k = 0; k < 7; k++) if (kcmdline_has(words[k])) ipc_off = 1u << k;\n' + s[j + len('    uint32_t i;\n\n'):]
if '"cmdline.h"' not in s:
    s = s.replace('#include "syscall.h"', '#include "cmdline.h"\n#include "syscall.h"', 1)
open(T + 'syscall.c', 'w').write(s)
