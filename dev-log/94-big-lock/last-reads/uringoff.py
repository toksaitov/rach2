# uringoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of io_uring: 1 the ring's lock, 2 the lock of the requests that wait, 4 a
# request's reference to its ring, 8 the lock of what is registered, 16 the
# mutex of a registration, 32 a transfer's reference to its table, 64 the lock
# of a buffer's end, 128 the cancellation at a thread's end, 256 that at an
# execve, 512 the order in which a completion is published, 2048 the reading of
# the program's tail by a wait and 4096 the reference of FUSE's entry to its
# ring. With 4, 4096 and 1024, which leaves nothing out, a completion waits
# before it gives its ring back, and a freed ring is filled with a pattern; with
# 1024 and 2048 it waits between the program's tail and the kernel's.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p): return open(T + p).read()
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def lock(s, l, bit):
    assert ('spin_lock_irqsave(%s)' % l) in s, l
    s = s.replace('spin_lock_irqsave(%s)' % l, '((uring_off & %d) ? kirq_save() : spin_lock_irqsave(%s))' % (bit, l))
    return s.replace('spin_unlock_irqrestore(%s, flags);' % l, '{ if (uring_off & %d) kirq_restore(flags); else spin_unlock_irqrestore(%s, flags); }' % (bit, l))
s = load('io/uring/internal.h')
save('io/uring/internal.h', one(s, 'struct eventfd;\n', 'extern unsigned int uring_off;\nstruct eventfd;\n'))
s = load('io/uring/uring.c')
s = one(s, '#include "../../component.h"\n', '#include "../../cmdline.h"\n#include "../../component.h"\n#include "../../lib/kirq.h"\n')
s = one(s, 'static int async_available;\n', 'unsigned int uring_off;\nstatic int async_available;\n')
s = lock(s, '&ring->lock', 1)
s = one(s, '        kfree(ring);\n    }\n}\n\nvoid uring_hold', '        if (uring_off & (4 | 1024 | 4096)) k_memset(ring, 0x6b, sizeof(*ring));\n        kfree(ring);\n    }\n}\n\nvoid uring_hold')
s = one(s, '    publish_index(&ring->shared->cq_tail, ring->cq_tail + 1);\n    publish_index(&ring->cq_tail, ring->cq_tail + 1);\n',
 '''    if (uring_off & 512) { unsigned int w; publish_index(&ring->cq_tail, ring->cq_tail + 1); for (w = 0; w < 100; w++) __asm__ __volatile__("pause"); publish_index(&ring->shared->cq_tail, ring->cq_tail); } else {
    publish_index(&ring->shared->cq_tail, ring->cq_tail + 1);
    if (uring_off & (1024 | 2048)) { unsigned int w; for (w = 0; w < 400; w++) __asm__ __volatile__("pause"); }
    publish_index(&ring->cq_tail, ring->cq_tail + 1); }
''')
s = one(s, '    return head == shown ? 0 : tail - base;', '    return head == shown && !(uring_off & 2048) ? 0 : tail - base;')
s = one(s, '    spin_lock_init(&area_lock, "uring_area");\n', '''    { static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64", "off=128", "off=256", "off=512", "off=1024", "off=2048", "off=4096"};
      for (i = 0; i < 13; i++) if (kcmdline_has(words[i])) uring_off = 1u << i; }
    spin_lock_init(&area_lock, "uring_area");
''')
save('io/uring/uring.c', s)
s = load('io/uring/async.c')
s = lock(s, '&pending_lock', 2)
s = one(s, '            uring_complete(req->ring, req->data, rc);\n            pending_put(req);\n        }\n        pending_put(req);',
 '            if (uring_off & (4 | 1024)) { unsigned int w; for (w = 0; w < 4000; w++) __asm__ __volatile__("pause"); }\n            uring_complete(req->ring, req->data, rc);\n            pending_put(req);\n        }\n        pending_put(req);')
s = one(s, '        uring_put(req->ring);\n', '        if (!(uring_off & 4)) uring_put(req->ring);\n')
s = one(s, '    uring_hold(ring);\n', '    if (!(uring_off & 4)) uring_hold(ring);\n')
s = one(s, 'static void async_task_end(struct process *p)\n{\n    struct uring_pending *req, *next;\n    uint32_t flags;\n',
 'static void async_task_end(struct process *p)\n{\n    struct uring_pending *req, *next;\n    uint32_t flags;\n\n    if ((uring_off & 128) && !async_execs) return;\n')
s = one(s, '/** Cancel the requests of the calling thread `p`', 'static int async_execs;\nstatic void async_exec(struct process *p);\n\n/** Cancel the requests of the calling thread `p`')
s = one(s, 'int uring_async_start(void)\n{\n', 'static void async_exec(struct process *p)\n{\n    if (uring_off & 256) return;\n    async_execs++;\n    async_task_end(p);\n    async_execs--;\n}\n\nint uring_async_start(void)\n{\n')
i = s.index('static const struct proc_hooks hooks'); j = s.index('};', i)
h = s[i:j]
s = s[:i] + h.replace('async_task_end', 'async_exec', 1) + s[j:]
save('io/uring/async.c', s)
s = load('io/uring/resource.c')
if '"../../lib/kirq.h"' not in s:
    s = one(s, '#include "../../lib/kstring.h"\n', '#include "../../lib/kirq.h"\n#include "../../lib/kstring.h"\n')
s = lock(s, '&res->lock', 8)
s = lock(s, '&buf->table->lock', 64)
s = one(s, '    int32_t rc = buf->gone ? -EFAULT : 0;', '    int32_t rc = buf->gone && !(uring_off & 64) ? -EFAULT : 0;')
s = one(s, '    if (buf->gone || addr', '    if ((buf->gone && !(uring_off & 64)) || addr')
s = one(s, '    mutex_lock(&res->registering);', '    if (!(uring_off & 16)) mutex_lock(&res->registering);')
s = one(s, '    mutex_unlock(&res->registering);', '    if (!(uring_off & 16)) mutex_unlock(&res->registering);')
s = one(s, '        ref_get(&table->refs);', '        if (!(uring_off & 32)) ref_get(&table->refs);')
s = one(s, '            ref_get(&files->refs);\n            *held = files;', '            if (!(uring_off & 32)) { ref_get(&files->refs); *held = files; }')
s = one(s, '        rc = fixed_transfer(&table->buffers[sqe->buf_index], file, sqe);\n    }\n    buffers_put(table);', '        rc = fixed_transfer(&table->buffers[sqe->buf_index], file, sqe);\n    }\n    if (!(uring_off & 32)) buffers_put(table);')
save('io/uring/resource.c', s)
s = load('fs/fuse/uring.c')
s = one(s, '    if (entry->waiting && error) {\n        uring_complete(', '    if (uring_off & (1024 | 4096)) { unsigned int w; for (w = 0; w < 20000; w++) __asm__ __volatile__("pause"); }\n    if (entry->waiting && error) {\n        uring_complete(')
s = one(s, '    uring_put(entry->ring);\n', '    if (!(uring_off & 4096)) uring_put(entry->ring);\n')
s = one(s, '    uring_hold(ring);\n', '    if (!(uring_off & 4096)) uring_hold(ring);\n')
save('fs/fuse/uring.c', s)
