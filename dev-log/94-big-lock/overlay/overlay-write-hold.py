p='rach2/sys/mm/filemap.c'
s=open(p).read()
a='    *phys = disk_adopt(m, pgoff, *phys);\n    return *phys ? 0 : -ENOMEM;\n}\n'
i=s.index('static int disk_page_find(')
j=s.index(a,i)
s=s[:j]+'    if (pgoff == 7) {\n        k_udelay(20000);\n    }\n'+s[j:]
a='#include "../timer.h"\n'
assert s.count(a)==1
s=s.replace(a,a+'#include "../udelay.h"\n')
open(p,'w').write(s)

p='rach2/sys/fs/overlay/overlay.c'
s=open(p).read()
i=s.index('static int32_t ovl_write(')
a='    vfs_write_lock(&upper);\n'
j=s.index(a,i)
s=s[:j]+'    if (offset == 7u * 4096u && count == 4) {\n        test_nap(10);\n    }\n'+s[j:]
a='#include "../tmpfs.h"\n'
assert s.count(a)==1
nap = """#include "../../proc/wait_queue.h"
#include "../../timer.h"
static int test_past(void *arg)
{
    return (int64_t)(tick_count() - *(uint64_t *)arg) >= 0;
}
static void test_nap(uint32_t ms)
{
    static wait_queue_t wq;
    static int made;
    uint64_t due = tick_count() + MS_TO_TICKS(ms) + 1u, was = current_proc->wakeup_tick;

    if (!made) {
        wait_queue_init(&wq);
        made = 1;
    }
    current_proc->wakeup_tick = due;
    (void)wq_wait_event_nointr(&wq, test_past, &due);
    current_proc->wakeup_tick = was;
}
"""
s=s.replace(a,a+nap)
open(p,'w').write(s)
