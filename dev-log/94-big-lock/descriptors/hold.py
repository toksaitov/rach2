# hold.py with|without|watch: turn the copy's sources into a test kernel with a
# hold of 3 ms at each race, and for "without" take the repair away again; for
# "watch" with a hold of 10 ms between the walk of inotify_add_watch and its
# watch, for stale.c. Never committed.
import sys
without = sys.argv[1] == 'without'

def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)

if sys.argv[1] == 'watch':
    sub('rach2/sys/syscall_fs.c', [
        ('#include "syscall.h"\n', '#include "syscall.h"\n#include "udelay.h"\n'),
        ('        rc = inotify_watch(fd, ref.mnt, ino, isdir, mask);\n',
         '        k_udelay(10000);\n        rc = inotify_watch(fd, ref.mnt, ino, isdir, mask);\n'),
    ])
    sys.exit()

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
GONE = '''/* The buffer freed last, for the test kernels' hold. */
static struct dma_buf *volatile gone;

'''
sub('rach2/sys/dmabuf/dmabuf.c', [
    ('#include "../proc/mutex.h"\n', '#include "../proc/mutex.h"\n#include "../udelay.h"\n#include "../klog.h"\n\n' + GONE),
    ('''    if (b->resv == &b->own)
        dma_resv_fini(&b->own);
    kfree(b);
''', '''    if (b->resv == &b->own)
        dma_resv_fini(&b->own);
    gone = b;
    kfree(b);
'''),
    ('''    b->anon.name = "dmabuf";
''', '''    gone = gone == b ? NULL : gone;
    b->anon.name = "dmabuf";
'''),
    ('''    (void)f;
    wq_wake_all(&b->wq);
''', '''    (void)f;
    ''' + HOLD + '''
    if (gone == b) {
        klog(3, "race", "dma-buf: a callback stands on a buffer that was freed");
        return;
    }
    wq_wake_all(&b->wq);
'''),
])
sub('rach2/sys/dmabuf/fence.c', [
    ('#include "../rtc.h"\n', '#include "../rtc.h"\n#include "../klog.h"\n'),
    ('''    if (!f || !fence_ref_put(&f->refs))
''', '''    if (f && f->refs - 1u > 1000u) {
        klog(3, "race", "dma-buf: a fence that was freed is let go again");
        return;
    }
    if (!f || !fence_ref_put(&f->refs))
'''),
])
if without:
    sub('rach2/sys/dmabuf/fence.c', [
        ('''    while (f->running == cb && f->running_cpu != this_cpu()) {
        spin_unlock(&f->lock);
        spin_lock(&f->lock);
    }
''', ''),
    ])
    sub('rach2/sys/dmabuf/dmabuf.c', [
        ('''    lockdep_assert_held(&b->resv->lock);
    if (*at && !dma_fence_is_signaled(*at))
        return 0;
    if (dma_fence_remove_callback(*at, &cb->cb))
        wq_wake_all(&b->wq);
    dma_fence_put(*at);
    *at = NULL;
    f = dma_resv_snapshot_locked(b->resv, write);
    if (!f)
        return -ENOMEM;
''', '''    f = dma_resv_snapshot(b->resv, write);
    if (!f)
        return -ENOMEM;
    dma_fence_remove_callback(*at, &cb->cb);
    dma_fence_put(*at);
    ''' + HOLD + '''
'''),
        ('''    dma_resv_lock(b->resv);
    for (i = 0; i < 2; i++) {
''', '''    for (i = 0; i < 2; i++) {
'''),
        ('''            mask |= done < 0 ? 8 : i ? 4 : 1;
    }
    dma_resv_unlock(b->resv);
''', '''            mask |= done < 0 ? 8 : i ? 4 : 1;
    }
'''),
    ])
else:
    sub('rach2/sys/dmabuf/dmabuf.c', [
        ('''    dma_fence_put(*at);
    *at = NULL;
''', '''    dma_fence_put(*at);
    *at = NULL;
    ''' + HOLD + '''
'''),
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
