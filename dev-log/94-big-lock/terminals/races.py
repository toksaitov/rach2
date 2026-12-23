"""races.py [open|stat|master]: put the holds of races.c into the terminals' sources.

For a throwaway kernel, run at the top of a tree; git checkout undoes it. Each
hold lasts 30 ms, once, when a TIOCSWINSZ whose ws_xpixel is 0xBEEF has asked
for its number in ws_ypixel. Without an argument the pair's lock is held over
those inside a step; with "open" it is let go for them, as if each half of the
step had taken it alone, and an open does not count itself. With "stat" an fstat
of a slave takes no big lock. "master" is for the sources before the pair had a
lock, with the one hold they need.
"""
import sys

TTY, PTY = 'rach2/sys/tty/tty.c', 'rach2/sys/tty/pty.c'
FS = 'rach2/sys/syscall_fs.c'
kind = sys.argv[1] if len(sys.argv) > 1 else ''


def edit(path, pairs):
    text = open(path).read()
    for old, new in pairs:
        if text.count(old) != 1:
            sys.exit('%s: %d matches of:\n%s' % (path, text.count(old), old))
        text = text.replace(old, new)
    open(path, 'w').write(text)


LET, TAKE = ('spin_unlock(&t->lock);', 'spin_lock(&t->lock);') if kind == 'open' else ('', '')
RESIZE = 'void tty_resize(struct tty *t, const struct tty_winsize *ws)\n{\n'
HOLDS = '''int race_where;
static wait_queue_t race_wq;
void race_sleep(int where);
void race_stand(int where);
void race_hold(struct tty *t, int where);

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

/** Stand still at the place `where`. */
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

/** Stand still at the place `where` inside a hold of the lock of `t`. */
void race_hold(struct tty *t, int where)
{
    (void)t;
    if (race_where != where) {
        return;
    }
    %s
    race_stand(where);
    %s
}

static void race_resize(struct tty *t, const struct tty_winsize *ws);

void tty_resize(struct tty *t, const struct tty_winsize *ws)
{
    if (ws->ws_xpixel == 0xBEEF) {
        race_where = ws->ws_ypixel;
        return;
    }
    race_resize(t, ws);
}

static void race_resize(struct tty *t, const struct tty_winsize *ws)
{
''' % (LET, TAKE)
SEEN = 'static struct pty *ptys;\n'
SEEN_TOO = SEEN + '''extern void race_sleep(int where);
extern void race_stand(int where);
extern void race_hold(struct tty *t, int where);
'''

edit(TTY, [(RESIZE, HOLDS)])
if kind == 'master':
    edit(PTY, [(SEEN, SEEN_TOO),
               ('        got += chunk;\n    }\n    return (int32_t)(lead + got);\n',
                '        got += chunk;\n        race_sleep(5);\n    }\n'
                '    return (int32_t)(lead + got);\n')])
    sys.exit(0)
edit(TTY, [
    ('''            n = tty_take(t, kbuf, count);
            tty_unlock(t, flags);
            tty_echo_serve(t, w.vhangups);
            usb_stamp_read();
            return n;
        }
        hungup = hungup || t->hungup;
        tty_unlock(t, flags);
        if (nonblock) {
''', '''            race_hold(t, 4);
            n = tty_take(t, kbuf, count);
            tty_unlock(t, flags);
            tty_echo_serve(t, w.vhangups);
            usb_stamp_read();
            return n;
        }
        race_hold(t, 2);
        hungup = hungup || t->hungup;
        tty_unlock(t, flags);
        if (nonblock) {
''')])
if kind == 'stat':
    edit(FS, [('    if (e->type == FD_TYPE_PTS) {\n        return 0;\n    }\n'
               '    return file_attrs_unlocked(e) ||', '    return file_attrs_unlocked(e) ||')])
edit(PTY, [
    (SEEN, SEEN_TOO),
    ('    struct pty *p = index < 0 ? NULL : pty_by_index(index);\n\n    if (index > PTS_PER',
     '    struct pty *p;\n\n'
     '    for (p = index < 0 ? NULL : ptys; p && p->index != index; p = p->next) {\n'
     '        race_stand(7);\n    }\n    if (index > PTS_PER'),
    ('        hung = p->hung_up;\n',
     '        race_hold(&p->slave, 1);\n        hung = p->hung_up;\n'),
    ('        over = pts_waiter_over(w);\n        if (!over) {\n',
     '        over = pts_waiter_over(w);\n        race_hold(&p->slave, 3);\n        if (!over) {\n'),
    ('        piece = to_read - got;\n', '        race_sleep(5);\n        piece = to_read - got;\n'),
    ('    p->opening++;\n    fd = fd_alloc(current_proc->fds);\n    p->opening--;\n',
     '    race_sleep(6);\n    fd = fd_alloc(current_proc->fds);\n' if kind == 'open' else
     '    p->opening++;\n    race_sleep(6);\n    fd = fd_alloc(current_proc->fds);\n    p->opening--;\n')])
