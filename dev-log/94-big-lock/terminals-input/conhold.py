"""conhold.py: put the holds of con.c into the sources, at the top of a tree.

For a throwaway kernel; git checkout undoes it. The request is ptshold.py's: a
TIOCSWINSZ whose ws_xpixel is 0xBEEF asks for a hold of 80 ms at the place
ws_ypixel & 255, once, and with 256 added leaves out the protection of that
place until the next such request.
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


edit('tty/tty.h', [('extern struct mutex tty_mutex;\n', '''extern struct mutex tty_mutex;
extern volatile int race_where, race_off;
void race_sleep(int where);
void race_stand(int where);
void race_wait(uint32_t us);
void race_kick(void);
extern volatile int race_stopped;
''')])
edit('tty/tty.c', [('void tty_resize(struct tty *t, const struct tty_winsize *ws)\n{\n', '''volatile int race_where, race_off;
volatile int race_stopped;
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

/** Stand still for `us` microseconds. */
void race_wait(uint32_t us)
{
    uint32_t from = timer_now_us();

    while (timer_now_us() - from < us) {
        __asm__ __volatile__("pause" : : : "memory");
    }
}

/** Stand still at the place `where` once it is asked for. */
void race_stand(int where)
{
    uint32_t from = timer_now_us();

    if (race_where != where) {
        return;
    }
    race_where = 0;
    while (timer_now_us() - from < 80000u) {
        __asm__ __volatile__("pause" : : : "memory");
    }
}

static void race_resize(struct tty *t, const struct tty_winsize *ws);

void tty_resize(struct tty *t, const struct tty_winsize *ws)
{
    if (ws->ws_xpixel == 0xBEEF) {
        race_off = ws->ws_ypixel & 256 ? ws->ws_ypixel & 255 : 0;
        race_where = ws->ws_ypixel & 255;
        if (race_where == 5) {
            race_kick();
        }
        return;
    }
    race_resize(t, ws);
}

static void race_resize(struct tty *t, const struct tty_winsize *ws)
{
''')])


# 1 a record held in its middle; without: a second processor is the owner too.
# 6 the same hold; without: a reader does not write out the records kept.
edit('klog.c', [('#include "udelay.h"\n', '#include "udelay.h"\n#include "tty/tty.h"\n'),
                ("        if (r->text[i] == '\\n') {\n            serial_out('\\r');\n        }\n        serial_out(r->text[i]);\n    }\n    serial_flush();\n",
                 "        if (r->text[i] == '\\n') {\n            serial_out('\\r');\n        }\n        serial_out(r->text[i]);\n"
                 "        if (i > r->body + 30u) {\n            race_stand(1);\n            race_stand(6);\n"
                 "            if (race_where == 7 && kirq_enabled()) {\n                race_where = 8;\n                race_wait(100000u);\n            }\n        }\n"
                 "    }\n    serial_flush();\n")])
edit('klog.c', [('        if (klog_owner != me && ', '        if (race_off != 1 && klog_owner != me && ')], 'klog_enter')
edit('klog.c', [('    if (klog_kept()) {', '    if (race_off != 6 && klog_kept()) {')], 'klog_sync')
# 2 an answer held after its first byte; without: the lock is let go between its bytes.
edit('tty/tty.c', [('        tty_receive(t, (unsigned char)bytes[i], 0);\n',
                    '        tty_receive(t, (unsigned char)bytes[i], 0);\n        if (race_off == 2) tty_unlock(t, flags);\n'
                    '        race_stand(2);\n        if (race_off == 2) flags = tty_lock(t);\n')], 'tty_input_bytes')
# 3 a change of the flow held before its LED; without: the LED takes the state the change left.
edit('tty/tty.c', [('    int led = t->led_due;\n', '    int led = t->led_due, stopped = t->ldisc.stopped;\n'),
                   ('        kd_scroll_lock();\n', '        race_stand(3);\n        race_stopped = stopped;\n        kd_scroll_lock();\n')], 'tty_unlock')
edit('kd.c', [('    if (*(const volatile int *)&console_tty.ldisc.stopped) {',
               '    if (race_off == 3 ? race_stopped : *(const volatile int *)&console_tty.ldisc.stopped) {')], 'kd_scroll_lock')
# 4 the LEDs held before they are shown; without: the flags are not read again.
edit('kd.c', [('        input_set_leds(lit);\n', '        race_stand(4);\n        input_set_leds(lit);\n'),
              ('    } while (kd_leds_lit() != lit);', '    } while (race_off != 4 && kd_leds_lit() != lit);')], 'kd_leds_put')
# 5 a power off while the console's thread has a record half written; without: it does not wait for the owner.
edit('arch/x86/power.c', [('#include "../../klog.h"\n', '#include "../../klog.h"\n#include "../../tty/tty.h"\n'),
                          ('    klog_set_screen_level(KLOG_INFO);\n    arch_irq_disable();\n',
                           '    klog_set_screen_level(KLOG_INFO);\n    if (race_where == 5) {\n        race_where = 7;\n'
                           '        while (race_where != 8) {\n            race_wait(100u);\n        }\n    }\n    arch_irq_disable();\n'),
                          ('    klog_keep();\n', '    if (race_off != 5) klog_keep();\n')])
edit('tty/tty.c', [('    int due = console_hangup_due || ', '    int due = race_where == 5 || console_hangup_due || '),
                   ('static void kconsoled(void)\n{\n', 'void race_kick(void)\n{\n    wq_wake(&echo_wq, WQ_DATA);\n}\n\nstatic void kconsoled(void)\n{\n'),
                   ('        console_echo_work();\n    }\n', '        if (race_where == 5) {\n            while (race_where != 7) {\n                race_wait(10u);\n            }\n            klog(KLOG_WARN, "race", "K95 000000 abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789 K95END");\n        }\n        console_echo_work();\n    }\n')])

edit('tty/tty.c', [('#include "../kio.h"\n', '#include "../kio.h"\n#include "../panic.h"\n')])
# 8 a panic beside a record held in its middle.
# 9 netconsole's timer held in a send; without: it does not have klog.
# 10 a holder of the big lock with interrupts off for 5 s; 11 a wait for the big lock; without: that wait writes no records out.
edit('tty/tty.c', [('        if (race_where == 5) {\n            race_kick();\n        }\n',
                    '        if (race_where == 5) {\n            race_kick();\n        }\n'
                    '        if ((ws->ws_ypixel & 255) == 8) {\n            k_panic("race");\n        }\n'
                    '        if ((ws->ws_ypixel & 255) == 9) {\n            race_net();\n        }\n'
                    '        if ((ws->ws_ypixel & 255) == 10) {\n            uint32_t flags;\n\n            race_where = 0;\n            bkl_enter();\n            flags = kirq_save();\n            race_wait(5000000u);\n            kirq_restore(flags);\n            bkl_exit();\n        }\n'
                    '        if ((ws->ws_ypixel & 255) == 11) {\n            uint32_t flags = kirq_save();\n\n            race_where = 0;\n            bkl_enter();\n            bkl_exit();\n            kirq_restore(flags);\n        }\n')])
edit('tty/tty.h', [('void race_kick(void);\n', 'void race_kick(void);\nvoid race_net(void);\n')])
edit('watchdog.c', [('#include "klog.h"\n', '#include "klog.h"\n#include "tty/tty.h"\n')])
edit('watchdog.c', [('        if (klog_kept()) {', '        if (race_off != 11 && klog_kept()) {')], 'watchdog_wait')
edit('network/netconsole.c', [('#include "../klog.h"\n', '#include "../klog.h"\n#include "../tty/tty.h"\n'),
                              ('static int nc_starting(void)\n{\n', 'static int nc_starting(void)\n{\n'),
                              ('    if (!klog_try_hold()) {', '    if (race_off != 9 && !klog_try_hold()) {'),
                              ('        netconsole_flush();\n    }\n    if (nc_starting()) {\n        bkl_timer_in(&nc_timer, MS_TO_TICKS(NC_START_POLL_MS));\n    }\n    klog_let_go();',
                               '        netconsole_flush();\n    }\n    if (nc_starting()) {\n        bkl_timer_in(&nc_timer, MS_TO_TICKS(NC_START_POLL_MS));\n    }\n    if (race_off != 9) klog_let_go();'),
                              ('void netconsole_shutdown(void)\n{\n', 'void race_net(void)\n{\n    nc_busy = 1;\n    bkl_timer_in(&nc_timer, 1);\n}\n\nvoid netconsole_shutdown(void)\n{\n')])
edit('network/netconsole.c', [('    for (t = nc_targets; t; t = t->next) {\n        int sent = 1;\n', '    race_stand(9);\n    for (t = nc_targets; t; t = t->next) {\n        int sent = 1;\n')], 'nc_flush_targets')
