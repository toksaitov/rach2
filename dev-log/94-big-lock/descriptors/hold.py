# hold.py with|without: turn the copy's sources into a test kernel with a hold of
# 3 ms at each race, and for "without" take the repair away again. Never committed.
import sys
without = sys.argv[1] == 'without'

def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)

HOLD = 'k_udelay(3000);'
sub('rach2/sys/proc/pidfd.c', [
    ('#include "../lib/spinlock.h"\n', '#include "../lib/spinlock.h"\n#include "../udelay.h"\n#include "../klog.h"\n'),
    ('''            wq_wake_all(&pf->polled);
        }
    }
''', '''            const struct pidfd *q;

            wq_wake_all(&pf->polled);
            ''' + HOLD + '''
            for (q = tg->pidfds; q && q != pf; q = q->next) {
            }
            if (!q) {
                klog(3, "race", "pidfd: the walk of an end stands on a pidfd that was freed");
                break;
            }
        }
    }
'''),
])
sub('rach2/sys/proc/exit.c', [
    ('    tg->live--;\n', '    tg->live--;\n    if (tg->live == 0 && self->tgid != 1) {\n        ' + HOLD + '\n    }\n'),
    ('#include "exit.h"\n', '#include "exit.h"\n#include "../udelay.h"\n') if '#include "exit.h"\n' in open('rach2/sys/proc/exit.c').read()
    else ('#include "process.h"\n', '#include "process.h"\n#include "../udelay.h"\n'),
])
sub('rach2/sys/io/inotify.c', [
    ('#include "../lib/spinlock.h"\n', '#include "../lib/spinlock.h"\n#include "../udelay.h"\n#include "../klog.h"\n'),
    ('''    queue_event(w->owner, w->wd, want | (mask & IN_ISDIR), cookie, name);
''', '''    {
        const struct inotify *was = w->owner, *i;

        queue_event(w->owner, w->wd, want | (mask & IN_ISDIR), cookie, name);
        ''' + HOLD + '''
        for (i = instances; i && i != was; i = i->next) {
        }
        if (!i) {
            klog(3, "race", "inotify: an event stands on an instance that was freed");
            return 0;
        }
    }
'''),
    ('''                return -EINTR;
            }
            continue;
''', '''                return -EINTR;
            }
            ''' + HOLD + '''
            ''' + ('if (!readable(in)) {\n                return -EINVAL;\n            }\n            ' if without else '') + '''continue;
'''),
    ('''    if ((int32_t)mine < inotify_max_user_instances) {
''', ('''    spin_unlock_irqrestore(&watch_lock, flags);
    ''' + HOLD + '''
    flags = spin_lock_irqsave(&watch_lock);
''' if without else '    ' + HOLD + '\n') + '''    if ((int32_t)mine < inotify_max_user_instances) {
'''),
])
sub('rach2/sys/syscall_proc.c', [
    ('#include "proc/smp.h"\n', '#include "proc/smp.h"\n#include "udelay.h"\n'),
    ('''    bkl_enter();
    flags = sig_irq_save();
    hit = sigfd_pending(sf);
''', '''    ''' + ('hit = sigfd_pending(sf);\n    ' if without else '') + HOLD + '''
    bkl_enter();
    flags = sig_irq_save();
''' + ('' if without else '    hit = sigfd_pending(sf);\n')),
])
if without:
    sub('rach2/sys/proc/pidfd.c', [
        ('''    uint32_t irq = spin_lock_irqsave(&tg->pidfd_lock);
    struct pidfd *pf;
''', '''    struct pidfd *pf;
'''),
        ('''    spin_unlock_irqrestore(&tg->pidfd_lock, irq);
}
''', '''}
'''),
        ('t->state == PROC_ZOMBIE && (pf->thread || pf->tg->live == 0)', 'pf->thread ? t->state == PROC_ZOMBIE : pf->tg->live == 0'),
    ])
    sub('rach2/sys/io/inotify.c', [
        ('''    uint32_t flags = spin_lock_irqsave(&watch_lock);
    uint32_t done;
    int left;
''', '''    uint32_t done;
    int left;
'''),
        ('''    left = in->watches != NULL;
    spin_unlock_irqrestore(&watch_lock, flags);
''', '''    left = in->watches != NULL;
'''),
        ('''    struct inotify **ilink = &instances;
    uint32_t flags = spin_lock_irqsave(&watch_lock);
''', '''    struct inotify **ilink = &instances;
'''),
        ('''        *ilink = in->next;
    }
    spin_unlock_irqrestore(&watch_lock, flags);
''', '''        *ilink = in->next;
    }
'''),
    ])
    sub('rach2/sys/syscall_proc.c', [
        ('''        sig_irq_restore(irq);
        wq_wake(&current_proc->tg->sigfd, WQ_DATA);
''', '''        sig_irq_restore(irq);
'''),
    ])
