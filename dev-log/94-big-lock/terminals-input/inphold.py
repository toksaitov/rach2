"""inphold.py: put the holds of inp.c into the sources, after conhold.py.

For a throwaway kernel; git checkout undoes it. The places are 21 and up of the
same request: a TIOCSWINSZ whose ws_xpixel is 0xBEEF asks for the hold at the
place ws_ypixel & 255, once, and with 256 added leaves out the protection of
that place until the next such request.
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


def include(path, after, header):
    edit(path, [(after, after + '#include "%s"\n' % header)])


edit('tty/tty.h', [('void race_kick(void);\n', '''void race_kick(void);
void race_doze(int where, uint32_t ms);
void race_kbd(void);
extern volatile int race_dark, race_two;
''')])
edit('tty/tty.c', [('/** Stand still for `us` microseconds. */\n', '''volatile int race_dark, race_two;

/** Sleep `ms` at the place `where` once it is asked for. */
void race_doze(int where, uint32_t ms)
{
    uint64_t until;

    if (race_where != where) {
        return;
    }
    race_where = 0;
    wait_queue_init(&race_wq);
    until = tick_count() + MS_TO_TICKS(ms);
    current_proc->wakeup_tick = until;
    (void)wq_wait_event_nointr(&race_wq, race_over, &until);
    current_proc->wakeup_tick = 0;
}

/** Stand still for `us` microseconds. */
'''), ('        if ((ws->ws_ypixel & 255) == 8) {\n', '''        if ((ws->ws_ypixel & 255) == 33) {
            race_where = 0;
            klog(KLOG_WARN, "race", "dark %d, two %d", race_dark, race_two);
            race_two = 0;
        }
        if ((ws->ws_ypixel & 255) == 31) {
            race_kbd();
        }
        if ((ws->ws_ypixel & 255) == 8) {
''')])
# 21 a blank held before the screen goes dark; without: it applies its own state.
include('display/blank.c', '#include "../klog.h"\n', '../tty/tty.h')
edit('display/blank.c', [('static void darken(void)\n{\n', 'static void darken(int own)\n{\n'),
                         ('    if (blanked) {\n', '    race_dark = race_off == 21 ? own : blanked;\n    if (race_dark) {\n')], 'darken')
edit('display/blank.c', [('        darken();\n', '        race_stand(21);\n        darken(1);\n')], 'do_blank')
edit('display/blank.c', [('        darken();\n', '        darken(0);\n')], 'do_unblank')
# 22 a key held before the console takes it; without: a change of the mode does not wait for it.
# 23 the same hold; without: a second processor takes the next key beside it.
# 24 the same hold; without: a key's giver does not wait while the queue is full.
include('input.c', '#include "input.h"\n', 'tty/tty.h')
edit('input.c', [('    if (console_taking) {\n', '    if (race_off != 23 && console_taking) {\n'),
                 ('        kd_key_event(key.code, key.value);\n',
                  '        race_stand(22);\n        race_stand(23);\n        race_stand(24);\n        kd_key_event(key.code, key.value);\n')], 'console_take')
edit('input.c', [('    while (console_taking) {\n', '    while (race_off != 22 && console_taking) {\n')], 'input_console_flush')
edit('input.c', [('        while (console_taking && ', '        while (race_off != 24 && console_taking && ')], 'input_console_serve')
# 25 a change of the LEDs held between its read and its store; without: no lock.
edit('input.c', [('    uint32_t flags;\n', '    uint32_t flags = 0;\n    int lock = race_off != 25;\n'),
                 ('    flags = spin_lock_irqsave(&input_lock);\n', '    if (lock) flags = spin_lock_irqsave(&input_lock);\n'),
                 ('    was = leds_wanted;\n', '    was = leds_wanted;\n    race_stand(25);\n'),
                 ('    spin_unlock_irqrestore(&input_lock, flags);\n', '    if (lock) spin_unlock_irqrestore(&input_lock, flags);\n')], 'leds_change')
# 26 a write held after its fourth event; without: the device's mutex.
# 27 a grab held after the test for a revoked open; without: the device's mutex.
# 29 an open held before its allocation; without: it does not look for another registration.
include('evdev.c', '#include "mouse.h"\n', 'tty/tty.h')
edit('evdev.c', [('        done += size;\n', '        done += size;\n        if (done == 4 * size) race_stand(26);\n')], 'write_events')
edit('evdev.c', [('    rc = mutex_lock_interruptible(&c->dev->mutex);\n', '    lock = race_off != 26;\n    rc = lock ? mutex_lock_interruptible(&c->dev->mutex) : 0;\n'),
                 ('    int32_t rc;\n', '    int32_t rc;\n    int lock;\n'),
                 ('        mutex_unlock(&c->dev->mutex);\n', '        if (lock) mutex_unlock(&c->dev->mutex);\n')], 'evdev_write')
edit('evdev.c', [('    switch (request) {\n', '    if (request == EVIOCGRAB && arg) race_stand(27);\n    switch (request) {\n')], 'client_ioctl')
edit('evdev.c', [('    c = (struct evdev_client *)kzalloc(sizeof(*c));\n', '    race_doze(29, 500);\n    c = (struct evdev_client *)kzalloc(sizeof(*c));\n'),
                 ('dev->gen != gen', '(race_off != 29 && dev->gen != gen)')], 'evdev_open')
edit('evdev.c', [('    int32_t rc = mutex_lock_interruptible(', '    int lock = race_off != 27;\n    int32_t rc = !lock ? 0 : mutex_lock_interruptible('),
                 ('mutex_unlock(', 'if (lock) mutex_unlock(')], 'evdev_ioctl')
# 28 a keyboard's probe held before its device is shown; without: it is shown as soon as it is made.
include('virtio/virtio_input.c', '#include "../klog.h"\n', '../tty/tty.h')
edit('virtio/virtio_input.c', [('    /* The hook first,', '    if (race_off == 28) evdev_register(input->evdev);\n    race_doze(28, 200);\n    /* The hook first,')], 'vi_probe')
# 30 a mouse's written motion held between its read and its store; without: no lock.
include('mouse.c', '#include "mouse.h"\n', 'tty/tty.h')
edit('mouse.c', [('    uint32_t flags = spin_lock_irqsave(&motion_lock);\n', '    int lock = race_off != 30, dx;\n    uint32_t flags = lock ? spin_lock_irqsave(&motion_lock) : 0;\n'),
                 ('            written.dx += value;\n', '            dx = written.dx;\n            race_stand(30);\n            written.dx = dx + value;\n'),
                 ('    spin_unlock_irqrestore(&motion_lock, flags);\n', '    if (lock) spin_unlock_irqrestore(&motion_lock, flags);\n')], 'mouse_written')
# 31 the keyboard's reset, and beside its interrupts the timer's function on this
# processor; without: `kbd.moving` keeps nobody out. `race_two` is the most at once.
include('arch/x86/ps2kbd.c', '#include "../../klog.h"\n', '../../tty/tty.h')
edit('arch/x86/ps2kbd.c', [('    if (kbd.moving || kbd.off) {\n', '    if ((race_off != 31 && kbd.moving) || kbd.off) {\n'),
                           ('    kbd.moving = 1;\n    spin_unlock(&kbd_lock);\n',
                            '    kbd.moving = 1;\n    if (++race_in > race_two) race_two = race_in;\n    spin_unlock(&kbd_lock);\n    if (race_slow) race_wait(300);\n'),
                           ('    kbd.apart = kbd.job', '    race_in--;\n    kbd.apart = kbd.job')], 'kbd_apart')
edit('arch/x86/ps2kbd.c', [('static void kbd_apart(int step)\n{\n', '''static volatile int race_in, race_slow;

static void kbd_apart(int step)
{
'''), ('void kbd_init(void)\n{\n', '''void race_kbd(void)
{
    uint32_t flags, from = timer_now_us();

    race_where = 0;
    race_two = 0;
    race_slow = 1;
    race_inject(0xAA);
    while (timer_now_us() - from < 100000u) {
        flags = kirq_save();
        if (kbd.apart) {
            kbd_run();
        }
        kirq_restore(flags);
        race_wait(20);
    }
    race_slow = 0;
}

void kbd_init(void)
{
''')])
edit('tty/tty.h', [('void race_kbd(void);\n', 'void race_kbd(void);\nvoid race_inject(uint8_t byte);\n')])
text = open(S + 'arch/x86/i8042.c').read()
open(S + 'arch/x86/i8042.c', 'w').write(text + '''
#include "../../tty/tty.h"

void race_inject(uint8_t byte)
{
    uint32_t flags = spin_lock_irqsave(&i8042_lock);

    if (ps2_send_command(0xD2) == 0 && ps2_wait_input() == 0) {
        outb(PS2_DATA_PORT, byte);
    }
    spin_unlock_irqrestore(&i8042_lock, flags);
}
''')
# 32 a write of the mouse's protocol held, then its files made anew inside its run
# of commands; without: the removal waits for the writes under way.
include('arch/x86/ps2mouse.c', '#include "../../klog.h"\n', '../../tty/tty.h')
edit('arch/x86/ps2mouse.c', [('    if (type == protocol) {\n', '    if (type == protocol) {\n        if (race_where == 32) {\n            race_stand(32);\n            evdev_sysfs_serio_driver(1, aux_files);\n        }\n')], 'aux_set_protocol')
include('fs/sysfs.c', '#include "sysfs.h"\n', '../tty/tty.h')
edit('fs/sysfs.c', [('call_begin(handle, &n, SYSFS_STORE_FREE);', 'call_begin(handle, &n, race_off == 32 ? SYSFS_STORE_FREE | SYSFS_STORE_OWN : SYSFS_STORE_FREE);')], 'sysfs_node_store')
