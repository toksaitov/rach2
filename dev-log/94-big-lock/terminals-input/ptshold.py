"""ptshold.py: put the holds of pts.c into the sources, at the top of a tree.

For a throwaway kernel; git checkout undoes it. A TIOCSWINSZ whose ws_xpixel is
0xBEEF asks for a hold of 30 ms at the place ws_ypixel & 255, once, and with 256
added leaves out the protection of that place until the next such request.
"""
import re
import sys

S = 'rach2/sys/'


def edit(path, pairs, inside=None):
    """Replace each old text once, in the function `inside` when one is named."""
    text = open(S + path).read()
    a, b = 0, len(text)
    if inside:
        a = re.search(r'^[a-z][^;\n]*\b%s\([^;{]*\)\n\{' % inside, text, re.M).start()
        b = text.index('\n}\n', a) + 3
    body = text[a:b]
    for old, new in pairs:
        if body.count(old) != 1:
            sys.exit('%s: %s: %d matches of:\n%s' % (path, inside, body.count(old), old))
        body = body.replace(old, new)
    open(S + path, 'w').write(text[:a] + body + text[b:])


def loose(path, inside, n):
    """Leave out tty_mutex of the function `inside` when the place `n` asks."""
    edit(path, [('mutex_lock(&tty_mutex);', 'if (race_off != %d) mutex_lock(&tty_mutex);' % n),
                ('mutex_unlock(&tty_mutex);', 'if (race_off != %d) mutex_unlock(&tty_mutex);' % n)],
         inside)


edit('tty/tty.h', [('extern struct mutex tty_mutex;\n', '''extern struct mutex tty_mutex;
extern volatile int race_where, race_off;
void race_sleep(int where);
void race_stand(int where);
''')])
edit('tty/tty.c', [('void tty_resize(struct tty *t, const struct tty_winsize *ws)\n{\n', '''volatile int race_where, race_off;
static wait_queue_t race_wq;

static int race_over(void *arg)
{
    return tick_count() >= *(const uint64_t *)arg;
}

/** Sleep at the place `where` once it is asked for. */
void race_sleep(int where)
{
    uint64_t until;

    if (race_where != where) {
        return;
    }
    race_where = 0;
    wait_queue_init(&race_wq);
    until = tick_count() + MS_TO_TICKS(30);
    current_proc->wakeup_tick = until;
    (void)wq_wait_event_nointr(&race_wq, race_over, &until);
    current_proc->wakeup_tick = 0;
}

/** Stand still at the place `where` once it is asked for. */
void race_stand(int where)
{
    uint32_t from = timer_now_us();

    if (race_where != where) {
        return;
    }
    race_where = 0;
    while (timer_now_us() - from < 30000u) {
        __asm__ __volatile__("pause" : : : "memory");
    }
}

static void race_resize(struct tty *t, const struct tty_winsize *ws);

void tty_resize(struct tty *t, const struct tty_winsize *ws)
{
    if (ws->ws_xpixel == 0xBEEF) {
        race_off = ws->ws_ypixel & 256 ? ws->ws_ypixel & 255 : 0;
        race_where = ws->ws_ypixel & 255;
        return;
    }
    race_resize(t, ws);
}

static void race_resize(struct tty *t, const struct tty_winsize *ws)
{
''')])

loose('syscall.c', 'tty_claim', 1)
edit('syscall.c', [('        tty_make_sole_ctty(', '        race_sleep(1);\n        tty_make_sole_ctty(')],
     'tty_claim')
loose('tty/pty.c', 'pts_open_end', 2)
edit('tty/pty.c', [('        tty_make_sole_ctty(', '        race_sleep(2);\n        tty_make_sole_ctty(')],
     'pts_bind')
loose('tty/pty.c', 'pty_master_gone', 3)
loose('tty/pty.c', 'pts_close', 3)
edit('tty/pty.c', [('    if (!p->master_open', '    race_sleep(3);\n    if (!p->master_open')],
     'pty_free_unused')
loose('tty/pty.c', 'pty_open_ask', 4)
edit('tty/pty.c', [('        p->opening++;', '        race_sleep(4);\n        p->opening++;')],
     'pty_open_ask')
edit('tty/pty.c', [('    if (p->locked) {\n        return -EIO;\n    }\n', '''    if (race_off == 5 || race_off == 6) {
        int index = p->index;

        mutex_unlock(&tty_mutex);
        race_sleep(race_off);
        mutex_lock(&tty_mutex);
        p = pty_by_index(index);
        if (!p || !p->master_open) {
            return -ENXIO;
        }
    }
    race_sleep(5);
    race_sleep(6);
    if (p->locked) {
        return -EIO;
    }
''')], 'pts_choose')
loose('syscall.c', 'tty_set_pgrp', 7)
edit('syscall.c', [('    tty_set_foreground(', '    race_sleep(7);\n    tty_set_foreground(')],
     'tty_give_foreground')
loose('syscall.c', 'sys_vhangup', 8)
edit('syscall.c', [('        tty_vhangup(t);', '        race_sleep(8);\n        tty_vhangup(t);')],
     'sys_vhangup')
loose('syscall_fs.c', 'chmod_pty', 9)
edit('syscall_fs.c', [('        pt->mode =', '        race_sleep(9);\n        pt->mode =')], 'chmod_pty')
edit('syscall_fs.c', [('        ptmx.view.pts = beside;',
                       '        race_sleep(10);\n        ptmx.view.pts = beside;'),
                      ('    pts_drop(beside);', '    if (race_off != 10) pts_drop(beside);')],
     'open_synth_node')
edit('fs/vfs.c', [('        pts_hold(id);', '        if (race_off != 10) pts_hold(id);')],
     'vfs_pts_beside')
edit('tty/pty.c', [('p = pty_after(p)) {\n    }', 'p = pty_after(p)) {\n        race_stand(11);\n    }')],
     'pty_by_index')
edit('tty/pty.c', [('    call_rcu(&p->rcu, pty_free_rcu);',
                    '    if (race_off == 11) kfree(p); else call_rcu(&p->rcu, pty_free_rcu);')],
     'pty_free')
loose('tty/pty.c', 'pty_make', 12)
edit('tty/pty.c', [('        *out = pty_alloc(', '        race_sleep(12);\n        *out = pty_alloc(')],
     'pty_make')
