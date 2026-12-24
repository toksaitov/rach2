# fileoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the files filerace.c reads: 1 the mutex of the readers of an open of
# /dev/kmsg, 2 the lock over an open's place in the log, 4 the description's
# lock over a seek in /proc or /sys, 8 the lock over the number of opens of
# /dev/kmsg. Any BIT, 1024 too, which leaves nothing out, holds each window open.
import sys
T = sys.argv[1] + '/rach2/sys/'
def edit(path, pairs):
    s = open(T + path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, a, s.count(a))
        s = s.replace(a, b)
    open(T + path, 'w').write(s)
def off(bit, take, give):
    return ('((file_off & %d) ? kirq_save() : %s)' % (bit, take),
            'if (file_off & %d) kirq_restore(flags); else %s;' % (bit, give))
take2, give2 = off(2, 'spin_lock_irqsave(&kmsg_lock)', 'spin_unlock_irqrestore(&kmsg_lock, flags)')
take8, give8 = off(8, 'spin_lock_irqsave(&kmsg_lock)', 'spin_unlock_irqrestore(&kmsg_lock, flags)')
edit('fs/file.h', [('struct file_ops {', '''extern unsigned int file_off;
#define FILE_OFF_WAIT(n) do { unsigned int w_; if (file_off) for (w_ = 0; w_ < (n); w_++) __asm__ __volatile__("pause"); } while (0)
struct file_ops {''')])
edit('fs/kmsg.c', [
 ('#include "../klog.h"\n', '#include "../cmdline.h"\n#include "../klog.h"\n#include "../lib/kirq.h"\n'),
 ('static wait_queue_t kmsg_wq;\n', 'unsigned int file_off;\nstatic wait_queue_t kmsg_wq;\n'),
 ('''    uint32_t flags = spin_lock_irqsave(&kmsg_lock);

    p->at = at;
    p->seq = seq;
    spin_unlock_irqrestore(&kmsg_lock, flags);''', '''    uint32_t flags = %s;

    p->at = at;
    FILE_OFF_WAIT(60);
    p->seq = seq;
    %s''' % (take2, give2)),
 ('''    uint32_t flags = spin_lock_irqsave(&kmsg_lock);

    kmsg_opens += (uint32_t)by;
    spin_unlock_irqrestore(&kmsg_lock, flags);''', '''    uint32_t flags = %s, n = kmsg_opens;

    FILE_OFF_WAIT(60);
    kmsg_opens = n + (uint32_t)by;
    %s''' % (take8, give8)),
 ('''    flags = spin_lock_irqsave(&kmsg_lock);
    at = p->at;
    was = seq = p->seq;
    spin_unlock_irqrestore(&kmsg_lock, flags);''', '''    flags = %s;
    at = p->at;
    FILE_OFF_WAIT(60);
    was = seq = p->seq;
    %s''' % (take2, give2)),
 ('    int32_t rc = mutex_lock_interruptible(&p->reading);\n', '    int32_t rc = (file_off & 1) ? 0 : mutex_lock_interruptible(&p->reading);\n'),
 ('    mutex_unlock(&p->reading);\n', '    if (!(file_off & 1)) mutex_unlock(&p->reading);\n'),
 ('int32_t kmsg_open(fd_entry_t *e, int flags)\n{\n', '''static void file_off_read(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8"};
    int i;
    for (i = 0; i < 4; i++) if (kcmdline_has(words[i])) file_off = 1u << i;
    if (kcmdline_has("off=1024")) file_off = 1024;
}
int32_t kmsg_open(fd_entry_t *e, int flags)
{
'''),
 ('    if ((flags & 3) != 1 && !syslog_allowed()) {', '    file_off_read();\n    if ((flags & 3) != 1 && !syslog_allowed()) {'),
])
s = open(T + 'syscall_fs.c').read()
i = s.index('static int seek_listing(fd_entry_t *entry, long long off')
j = s.index('\n}\n', i)
body = s[i:j]
assert body.count('fd_ofd_lock(entry->ofd);') == 1, body.count('fd_ofd_lock(entry->ofd);')
body = body.replace('fd_ofd_lock(entry->ofd);', 'if (!(file_off & 4)) fd_ofd_lock(entry->ofd);')
body = body.replace('    if (rc == 0) {\n        entry->ofd->offset', '    FILE_OFF_WAIT(60);\n    if (rc == 0) {\n        entry->ofd->offset')
body = body.replace('fd_ofd_unlock(entry->ofd);', 'if (!(file_off & 4)) fd_ofd_unlock(entry->ofd);')
s = s[:i] + body + s[j:]
open(T + 'syscall_fs.c', 'w').write(s)
