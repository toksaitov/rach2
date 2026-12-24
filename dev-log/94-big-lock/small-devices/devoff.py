# devoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the small devices: 1 the mutex of the radio switches, 2 the lock of the
# software radios' table, 4 the mutex of the clock's alarm, 8 the exchange that
# counts the refused frames, 16 the mutex of /fb's owners, 32 the look at the
# owner before each ten lines of a picture, 64 the mutex of an open of
# /dev/dsp, 128 that of the sound device's channels, 256 the hold in which a
# drain reads the count and the end of the data, 512 the mutex of the mixer,
# 2048 the Sound Blaster's lock in its interrupt, 4096 what keeps the HDA
# driver's service in the timer and an operation apart once the scheduler is
# off, and 8192 the number of a battery's reading. With any, and with 1024,
# which leaves nothing out, the windows they close are wide. 16384 leaves
# nothing out either: it has the power off ask for the interpreter once the
# other processors have stopped, which it never does by itself.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p): return open(T + p).read()
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def head(s, text):
    i = s.index('\n', s.rindex('\n#include ') + 1) + 1
    return s[:i] + '\n' + text + s[i:]
W = '''extern unsigned int dev_off, dev_hits;
void dev_wait(unsigned int us);
void dev_wrong(const char *what);
'''
def leave(s, bit, lock):
    for op in ('mutex_lock', 'mutex_unlock'):
        a = '    %s(&%s);\n' % (op, lock)
        assert a in s, a
        s = s.replace(a, '    if (!(dev_off & %d)) %s(&%s);\n' % (bit, op, lock))
    return s

s = load('syscall.c')
s = head(s, '#include "udelay.h"\n' + W + '''unsigned int dev_off;
unsigned int dev_hits;
void dev_wait(unsigned int us) { if (dev_off) k_udelay(us); }
void dev_wrong(const char *what) { static unsigned int said; if (said++ < 6) klog(KLOG_ERR, "devrace", "wrong: %s", what); }
''')
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64", "off=128", "off=256", "off=512", "off=1024", "off=2048", "off=4096", "off=8192", "off=16384"};
    uint32_t i;

    for (i = 0; i < 15; i++) if (kcmdline_has(words[i])) dev_off = 1u << i;
''')
save('syscall.c', s)

s = head(load('rfkill.c'), '#include "arch/arch.h"\n' + W)
s = leave(s, 1, 'rfkill_mutex')
s = one(s, '    rc = rf->ops->set_block(rf->data, (int)blocked);\n', '    rc = rf->ops->set_block(rf->data, (int)blocked);\n    dev_wait((unsigned int)arch_cycles() & 0x7ffu);\n')
save('rfkill.c', s)

s = head(load('network/wireless/wsim.c'), '#include "../../lib/kirq.h"\n' + W + '''static uint32_t table_take(void);
static void table_give(uint32_t irq);
''')
s = s.replace('irq = spin_lock_irqsave(&wsim_table_lock);', 'irq = table_take();').replace('spin_unlock_irqrestore(&wsim_table_lock, irq);', 'table_give(irq);')
s = one(s, 'static struct spinlock wsim_table_lock = SPINLOCK_INIT_NAMED("wsim_table_lock");\n', '''static struct spinlock wsim_table_lock = SPINLOCK_INIT_NAMED("wsim_table_lock");
static uint32_t table_take(void) { return (dev_off & 2) ? kirq_save() : spin_lock_irqsave(&wsim_table_lock); }
static void table_give(uint32_t irq) { if (dev_off & 2) kirq_restore(irq); else spin_unlock_irqrestore(&wsim_table_lock, irq); }
''')
s = one(s, '            w = wsim_radios[i];\n            wsim_hold(w, 1);\n', '            w = wsim_radios[i];\n            dev_wait(100);\n            wsim_hold(w, 1);\n')
s = one(s, '    if (index < WSIM_MAX_RADIOS) {\n        if (w) {\n            w->index', '    if (w) dev_wait(100);\n    if (index < WSIM_MAX_RADIOS) {\n        if (w) {\n            w->index')
save('network/wireless/wsim.c', s)

s = head(load('fs/devfs.c'), W)
s = leave(s, 4, 'rtc_ops_lock')
s = one(s, '    rtc_wake_disable();\n    rtc_wake = *t;\n', '    rtc_wake_disable();\n    rtc_wake = *t;\n    dev_wait(100);\n')
save('fs/devfs.c', s)

s = head(load('mm/paging.c'), W)
s = one(s, '            return 0;\n        }\n    } while (arch_atomic_cmpxchg(&_framefail_left', '            return 0;\n        }\n        dev_wait(50);\n        if (dev_off & 8) { _framefail_left = left - 1u; break; }\n    } while (arch_atomic_cmpxchg(&_framefail_left')
save('mm/paging.c', s)

s = head(load('display/fbdev.c'), W)
s = leave(s, 16, 'fb_lock')
s = one(s, '    kd_state_restore(fb_top ? &fb_top->keyboard : &fb_console);\n', '    dev_wait(1000);\n    kd_state_restore(fb_top ? &fb_top->keyboard : &fb_console);\n')
s = one(s, '''        flags = console_lock();
        same = fb_same(e, shot);
        if (same) {
            fb_present_lines(line, FB_LINES);
        }
''', '''        dev_wait(50);
        flags = console_lock();
        same = fb_same(e, shot);
        if (!same && (dev_off & 32)) { same = 1; dev_wrong("a picture on another owner's screen"); }
        if (same) {
            fb_present_lines(line, FB_LINES);
        }
''')
save('display/fbdev.c', s)

s = head(load('audio/dsp.c'), W)
for op in ('mutex_lock', 'mutex_unlock'):
    s = s.replace('    %s(&d->mutex);\n' % op, '    if (!(dev_off & 64)) %s(&d->mutex);\n' % op)
s = one(s, '    rc = c->drv->stream_setup(s);\n    frame = frame_bytes(s);\n', '    dev_wait(500);\n    rc = c->drv->stream_setup(s);\n    frame = frame_bytes(s);\n')
s = one(s, '''    uint32_t end = d->data_end;
    int queued = c->used >= frame_bytes(&c->stream);

''', '''    uint32_t end = d->data_end;
    int queued;

    if (dev_off & 256) { spin_unlock_irqrestore(&d->lock, flags); }
    dev_wait((dev_off & 256) ? 20000 : 20);
    if (dev_off & 256) { flags = spin_lock_irqsave(&d->lock); }
    queued = c->used >= frame_bytes(&c->stream);
''')
save('audio/dsp.c', s)

s = head(load('audio/vchan.c'), W)
s = leave(s, 128, 'vchan_mutex')
s = one(s, '    if (!mix.list) {\n        rc = vchan_take(hw);\n', '    if (!mix.list) {\n        dev_wait(200);\n        rc = vchan_take(hw);\n')
save('audio/vchan.c', s)

s = head(load('audio/mixer.c'), W)
s = leave(s, 512, 'mixer_lock')
s = one(s, '        *(ch == CH_VOLUME ? &mx.volume : &mx.pcm) = level;\n', '        *(ch == CH_VOLUME ? &mx.volume : &mx.pcm) = level;\n        dev_wait(100);\n')
save('audio/mixer.c', s)

s = head(load('audio/sb16.c'), '#include "../lib/kirq.h"\n' + W)
s = one(s, '''    uint32_t flags = spin_lock_irqsave(&sb16_lock);

    (void)params;
    sb16_service();
    spin_unlock_irqrestore(&sb16_lock, flags);
''', '''    uint32_t flags = (dev_off & 2048) ? kirq_save() : spin_lock_irqsave(&sb16_lock);

    (void)params;
    sb16_service();
    if (dev_off & 2048) kirq_restore(flags); else spin_unlock_irqrestore(&sb16_lock, flags);
''')
s = one(s, '    if (play_stream) {\n        play_stream->transfer(', '    if (play_stream) {\n        dev_hits += 0x1000000u;\n        dev_wait(8000);\n        if (!play_stream) {\n            dev_wrong("a fill for a stream that has closed");\n            return;\n        }\n        play_stream->transfer(')
save('audio/sb16.c', s)

s = head(load('audio/hda.c'), W)
s = one(s, '    if (stream_mutex.owner) {\n        hda_timer_start();\n    } else {\n', '    if (stream_mutex.owner && !(dev_off & 4096)) {\n        hda_timer_start();\n    } else {\n        dev_hits += 0x100u;\n        if (stream_mutex.owner) dev_wrong("a service in the middle of an operation");\n')
s = one(s, '    if (!hda_service_threaded()) {\n        mutex_unlock(&stream_mutex);\n', '    dev_wait(dev_hits ? 2000 : 300);\n    if (dev_hits) dev_hits += 0x10000u;\n    if (!hda_service_threaded() && !(dev_off & 4096)) {\n        mutex_unlock(&stream_mutex);\n')
save('audio/hda.c', s)

s = head(load('acpi/power_supply.c'), W)
s = one(s, '    flags = spin_lock_irqsave(&figures_lock);\n    if ((int32_t)(mine - b->kept) > 0) {\n', '    dev_wait(mine % 3u * 300u);\n    flags = spin_lock_irqsave(&figures_lock);\n    if ((int32_t)(mine - b->kept) > 0 || (dev_off & 8192)) {\n')
s = one(s, '(!now.have_state || tick_count()', '(!now.have_state || dev_off || tick_count()')
s = one(s, '        (void)battery_state(b);\n        battery_copy(b, &now);\n', '        (void)battery_state(b);\n        dev_wait(300);\n        battery_copy(b, &now);\n')
save('acpi/power_supply.c', s)

s = head(load('acpi/sleep.c'), W + '''extern struct { void *mutex; UINT32 uses; UINT64 thread; } AcpiGbl_MutexInfo[];
''')
s = one(s, '    status = AcpiEnterSleepState(ACPI_STATE_S5);\n', '''    if (dev_off) {
        klog(KLOG_ERR, "devrace", "end: the interpreter held by a stopped processor: %d",
             AcpiGbl_MutexInfo[0].thread != (UINT64)-1);
        if (dev_off & 16384) (void)AcpiEnterSleepStatePrep(ACPI_STATE_S5);
    }
    status = AcpiEnterSleepState(ACPI_STATE_S5);
''')
save('acpi/sleep.c', s)

T = sys.argv[1] + '/rach2/'
s = one(load('kernel.c'), 'void kernel_shutdown(int how)\n{', W + 'void kernel_shutdown(int how)\n{')
s = one(s, '    usb_thread_park();\n    sched_disable();\n', '    usb_thread_park();\n    sched_disable();\n    if (dev_off) klog(KLOG_ERR, "devrace", "before: %x", dev_hits);\n    dev_hits = 1;\n    dev_wait(600000);\n    if (dev_off) klog(KLOG_ERR, "devrace", "hits: %x", dev_hits);\n')
save('kernel.c', s)
