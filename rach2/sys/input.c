/*
 * input.c: every keyboard's keys, held keys and repeat, and the mouse's
 * presence.
 *
 * Nothing about a keystroke's way is particular to the 8042: the held keys,
 * the repeat and the hand-off to the console's keyboard (kd.c), which
 * translates it, are the same whether the key came off a port or out of a
 * USB report. What is particular to the 8042, reading the port, is in its
 * interrupt handler, and what is particular to USB, comparing reports, is in
 * the HID driver.
 */

#include "input.h"

#include "bkltimer.h"
#include "display/blank.h"
#include "evdev.h"
#include "hrtimer.h"
#include "kd.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"
#include "lib/spinlock.h"
#include "kbd.h"
#include "proc/smp.h"
#include "proc/suspend.h"
#include "rtc.h"
#include "timer.h"

/* Linux's key codes of the modifiers and locks, which do not repeat. */
#define KEY_LEFTCTRL   29
#define KEY_LEFTSHIFT  42
#define KEY_RIGHTSHIFT 54
#define KEY_LEFTALT    56
#define KEY_CAPSLOCK   58
#define KEY_NUMLOCK    69
#define KEY_SCROLLLOCK 70
#define KEY_RIGHTCTRL  97
#define KEY_RIGHTALT   100
#define KEY_LEFTMETA   125
#define KEY_RIGHTMETA  126

/* The modifier keys in the order of their INPUT_MOD_* bits. */
static const unsigned int modifier_keys[8] = {KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTCTRL,
                                              KEY_RIGHTCTRL, KEY_LEFTALT,    KEY_RIGHTALT,
                                              KEY_LEFTMETA,  KEY_RIGHTMETA};

/*
 * Over the keyboards' list, their held keys, the modifiers' counts, the
 * repeat and the LEDs. It is held from the change of a held key until its event
 * has gone to the event device and into the console's queue, so that a repeat,
 * which a timer sends on any processor, never follows its key's release, as
 * Linux sends both under the device's `event_lock` (drivers/input/input.c:
 * 2222). The event devices' locks, the console's queue's and those of the wakes
 * are taken under it.
 */
static struct spinlock input_lock = SPINLOCK_INIT_NAMED("input_lock");

/* The keyboards attached. */
static struct input_keyboard *keyboards;

/* For each modifier key, in the order of `modifier_keys`, the keyboards that
 * hold it. */
static int modifier_count[8];

static void repeat_run(struct hrtimer *timer);

/* The key that repeats, NULL `repeat_kb` for none, when its next repeat is
 * due, in nanoseconds since boot, and the timer that sends it, started for
 * that time under `input_lock`. */
static struct input_keyboard *repeat_kb;
static unsigned int repeat_key;
static int64_t repeat_due;
static struct hrtimer repeat_timer = HRTIMER_INIT(repeat_run);

/* The repeat's times in milliseconds, as `input_set_repeat` sets them; a
 * period of 0 is no repeat. */
static int repeat_delay_ms = 250;
static int repeat_period_ms = 33;

/* Whether a mouse of any kind was found. */
static int mouse_present;

/*
 * The keys the console has yet to take, the oldest at `console_first`. What the
 * console does with a key, its terminal's echo, a signal, the scrollback, needs
 * the big lock, and a keyboard's report does not wait for that: it leaves the
 * key here, and whoever gets the lock takes them all in order, the reporter
 * itself when the lock is free and otherwise `console_timer`. Linux's keyboard
 * handler leaves its characters in the terminal's flip buffer in the same way,
 * for a work queue. `console_taking` is set while someone takes them, so that
 * what a key itself does to the keyboard's mode takes no other in its middle.
 */
#define CONSOLE_KEYS 64u
struct console_key {
    uint16_t code;
    uint8_t value; /* KD_KEY_* */
};
static struct console_key console_keys[CONSOLE_KEYS];
static unsigned int console_first;
static volatile unsigned int console_count;
static int console_taking;
static struct spinlock console_keys_lock = SPINLOCK_INIT_NAMED("console_keys_lock");

static void console_take(void);
static struct bkl_timer console_timer = BKL_TIMER_INIT(console_take, BKL_TICK_INPUT);

/** Start the repeat's timer for `repeat_due`, with a little room to share
 * another interrupt. The caller holds `input_lock`. */
static void repeat_start(void)
{
    hrtimer_start_range(&repeat_timer, repeat_due, TICK_NS / 8);
}

/** Let no key repeat. The caller holds `input_lock`, which the timer's function
 * takes before it looks at `repeat_kb`. */
static void repeat_stop(void)
{
    repeat_kb = NULL;
    (void)hrtimer_try_to_cancel(&repeat_timer);
}

/** The evdev LED bits, 1 << LED_*, of `mask`, LED_* of kd.h. */
static unsigned int evdev_leds(unsigned int mask)
{
    return ((mask & LED_NUM) ? 1u << LED_NUML : 0) | ((mask & LED_CAP) ? 1u << LED_CAPSL : 0) |
           ((mask & LED_SCR) ? 1u << LED_SCROLLL : 0);
}

/* The LEDs every keyboard is to show, LED_* of kd.h. One word, which each
 * keyboard's driver reads and compares with what its keyboard shows, so a
 * driver needs no lock to read it and a keyboard connected later sees it;
 * the lock keeps the event devices' reports of it in order. */
static volatile unsigned int leds_wanted;

void input_set_repeat(int delay_ms, int period_ms)
{
    struct input_keyboard *kb;
    uint32_t flags;

    flags = spin_lock_irqsave(&input_lock);
    if (delay_ms >= 0) {
        repeat_delay_ms = delay_ms;
    }
    if (period_ms >= 0) {
        repeat_period_ms = period_ms;
    }
    for (kb = keyboards; kb; kb = kb->next) {
        evdev_report_repeat(kb->dev, repeat_delay_ms, repeat_period_ms);
    }
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_get_repeat(int *delay_ms, int *period_ms)
{
    uint32_t flags;

    flags = spin_lock_irqsave(&input_lock);
    *delay_ms = repeat_delay_ms;
    *period_ms = repeat_period_ms;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_cancel_repeat(void)
{
    uint32_t flags;

    flags = spin_lock_irqsave(&input_lock);
    repeat_stop();
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_set_leds(unsigned int mask)
{
    struct input_keyboard *kb;
    unsigned int was;
    uint32_t flags;

    flags = spin_lock_irqsave(&input_lock);
    was = leds_wanted;
    leds_wanted = mask & (LED_SCR | LED_NUM | LED_CAP);
    for (kb = keyboards; kb; kb = kb->next) {
        evdev_report_leds(kb->dev, evdev_leds(leds_wanted));
        if (kb->leds && leds_wanted != was) {
            kb->leds();
        }
    }
    spin_unlock_irqrestore(&input_lock, flags);
}

unsigned int input_leds(void)
{
    return leds_wanted;
}

int input_mouse_present(void)
{
    return mouse_present;
}

void input_mouse_found(void)
{
    mouse_present = 1;
}

unsigned int input_modifiers(void)
{
    unsigned int mods = 0;
    int i;

    for (i = 0; i < 8; i++) {
        if (modifier_count[i] > 0) {
            mods |= 1u << i;
        }
    }
    return mods;
}

int input_raw_bytes(unsigned int keycode, int value, uint8_t *out)
{
    unsigned scan = set1_scancode((int)keycode);
    uint8_t brk = value == KD_KEY_RELEASE ? 0x80u : 0u;
    int n = 0;

    if (scan == 0) {
        return 0;
    }
    if (keycode == KEY_PAUSE) {
        out[0] = 0xE1;
        out[1] = (uint8_t)(0x1Du | brk);
        out[2] = (uint8_t)(0x45u | brk);
        return 3;
    }
    if (scan & 0x80u) {
        out[n++] = 0xE0;
    }
    out[n++] = (uint8_t)((scan & 0x7Fu) | brk);
    return n;
}

/**
 * Take the console's keys, each as `kd_key_event` and as its raw view, until
 * none is left; nothing when this processor is in the middle of one already.
 * Interrupts are off for the time, since COM1's feeds the same terminal and may
 * find the big lock its own processor's. The caller holds the big lock: the
 * function of `console_timer`.
 */
static void console_take(void)
{
    struct console_key key;
    uint8_t raw[3];
    uint32_t flags;
    int i, n;

    flags = spin_lock_irqsave(&console_keys_lock);
    if (console_taking) {
        spin_unlock_irqrestore(&console_keys_lock, flags);
        return;
    }
    console_taking = 1;
    while (console_count != 0) {
        key = console_keys[console_first];
        console_first = (console_first + 1) % CONSOLE_KEYS;
        console_count--;
        spin_unlock(&console_keys_lock);
        kd_key_event(key.code, key.value);
        n = input_raw_bytes(key.code, key.value, raw);
        for (i = 0; i < n; i++) {
            kd_raw_code(raw[i]);
        }
        spin_lock(&console_keys_lock);
    }
    console_taking = 0;
    spin_unlock_irqrestore(&console_keys_lock, flags);
}

/** A key that needs nothing but its count, as every one does while a graphical
 * session holds the screen, is counted here and not left for later. The queue
 * cannot fill: each reporter serves it after every key it leaves, and waits for
 * the lock once it is half full. */
void input_console_key(unsigned int keycode, int value)
{
    unsigned int at;
    uint32_t flags;

    console_poke();
    flags = spin_lock_irqsave(&console_keys_lock);
    if (console_count == 0 && !console_taking && kd_key_off(keycode, value)) {
        spin_unlock_irqrestore(&console_keys_lock, flags);
        return;
    }
    if (console_count < CONSOLE_KEYS) {
        at = (console_first + console_count) % CONSOLE_KEYS;
        console_keys[at].code = (uint16_t)keycode;
        console_keys[at].value = (uint8_t)value;
        console_count++;
    }
    spin_unlock_irqrestore(&console_keys_lock, flags);
}

void input_console_serve(void)
{
    if (console_count == 0) {
        return;
    }
    if (console_count >= CONSOLE_KEYS / 2) {
        bkl_enter();
    } else if (!bkl_try_enter()) {
        bkl_timer_at(&console_timer, rtc_monotonic_ns());
        return;
    }
    console_take();
    bkl_exit();
}

void input_console_flush(void)
{
    bkl_enter();
    console_take();
    bkl_exit();
}

/**
 * Give one accepted event of `kb`, `value` KD_KEY_*, to its consumers in
 * input.h's order: the event device, with MSC_SCAN `scan` first when
 * `has_scan`, and the console, which takes it once the caller, who holds
 * `input_lock`, has let that go and calls `input_console_serve`. Every event
 * ends a suspend and puts off the blanking, as a key always has.
 */
static void deliver(struct input_keyboard *kb, unsigned int keycode, int value, uint32_t scan,
                    int has_scan)
{
    suspend_wake();
    if (has_scan) {
        evdev_report(kb->dev, EV_MSC, MSC_SCAN, (int32_t)scan);
    }
    evdev_report(kb->dev, EV_KEY, (uint16_t)keycode, value);
    evdev_report(kb->dev, EV_SYN, SYN_REPORT, 0);
    if (evdev_grabbed(kb->dev)) {
        console_poke();
    } else {
        input_console_key(keycode, value);
    }
}

void input_written(uint16_t type, uint16_t code, int32_t value)
{
    static const unsigned int leds[3] = {LED_NUM, LED_CAP, LED_SCR};
    unsigned int mask, now;
    int delay, period;

    switch (type) {
    case EV_LED:
        if (code >= 3) {
            return;
        }
        mask = input_leds();
        now = value ? mask | leds[code] : mask & ~leds[code];
        if (now != mask) {
            input_set_leds(now);
        }
        return;
    case EV_REP:
        if (code > REP_PERIOD || value < 0) {
            return;
        }
        input_get_repeat(&delay, &period);
        if ((code == REP_DELAY ? delay : period) != value) {
            input_set_repeat(code == REP_DELAY ? value : delay,
                             code == REP_PERIOD ? value : period);
        }
        return;
    case EV_KEY:
        input_console_key(code, value);
        input_console_serve();
        return;
    default:
        return;
    }
}

/** The index of `keycode` in `modifier_keys`, or -1 for another key. */
static int modifier_index(unsigned int keycode)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (modifier_keys[i] == keycode) {
            return i;
        }
    }
    return -1;
}

/**
 * Change the held key `keycode` of `kb`, below the bitmap's end and not 0, the
 * modifiers' counts and the repeat, and give the event to its consumers;
 * nothing for a press of a key held already or a release of one that is not.
 * The caller holds `input_lock`.
 */
static void key_change(struct input_keyboard *kb, uint32_t scan, unsigned int keycode, int down,
                       int has_scan)
{
    uint8_t bit = (uint8_t)(1u << (keycode & 7));
    uint8_t *held = &kb->down[keycode >> 3];
    int mod = modifier_index(keycode);

    if (down ? (*held & bit) != 0 : (*held & bit) == 0) {
        return;
    }
    if (down) {
        *held |= bit;
        if (mod >= 0) {
            modifier_count[mod]++;
        } else if (keycode != KEY_CAPSLOCK && keycode != KEY_NUMLOCK && keycode != KEY_SCROLLLOCK) {
            repeat_kb = kb;
            repeat_key = keycode;
            repeat_due = rtc_monotonic_ns() + (int64_t)repeat_delay_ms * 1000000;
            repeat_start();
        }
    } else {
        *held &= (uint8_t)~bit;
        if (mod >= 0) {
            modifier_count[mod]--;
        }
        if (repeat_kb == kb && repeat_key == keycode) {
            repeat_stop();
        }
    }
    deliver(kb, keycode, down ? KD_KEY_PRESS : KD_KEY_RELEASE, scan, has_scan);
}

/** `input_key_event`, with MSC_SCAN `scan` reported only when `has_scan`, but
 * for the console's part: the caller calls `input_console_serve` after. */
static void key_take(struct input_keyboard *kb, uint32_t scan, unsigned int keycode, int down,
                     int has_scan)
{
    uint32_t flags = spin_lock_irqsave(&input_lock);

    if (keycode != 0 && keycode < INPUT_KEY_BYTES * 8) {
        key_change(kb, scan, keycode, down, has_scan);
    } else if (has_scan) {
        evdev_report_key(kb->dev, scan, 0, down);
    }
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_key_event(struct input_keyboard *kb, uint32_t scan, unsigned int keycode, int down)
{
    key_take(kb, scan, keycode, down, 1);
    input_console_serve();
}

void input_keyboard_key(struct input_keyboard *kb, unsigned int keycode, int down)
{
    key_take(kb, 0, keycode, down, 0);
    input_console_serve();
}

int input_keyboard_release(struct evdev *dev, unsigned int keycode)
{
    struct input_keyboard *kb;
    uint32_t flags;
    int held = 0;

    if (!dev || keycode == 0 || keycode >= INPUT_KEY_BYTES * 8) {
        return 0;
    }
    flags = spin_lock_irqsave(&input_lock);
    for (kb = keyboards; kb && kb->dev != dev; kb = kb->next) {
    }
    held = kb && (kb->down[keycode >> 3] & (1u << (keycode & 7))) != 0;
    if (held) {
        key_change(kb, 0, keycode, 0, 0);
    }
    spin_unlock_irqrestore(&input_lock, flags);
    input_console_serve();
    return held;
}

/**
 * Send the repeats of the held key due by now, the function of
 * `repeat_timer`, which runs with interrupts off and without the big lock: a
 * repeat goes out as `input_key_event`'s events do, with the value
 * KD_KEY_REPEAT, and the next is due a period after the last was due, not after
 * the run that sent it, so that a late run keeps a 33 ms period on average. A
 * run that comes late sends at most four and starts the count again from now. A
 * key whose repeat comes due while the period is 0 repeats no more until it is
 * pressed again, as on Linux, whose timer is not started then.
 */
static void repeat_run(struct hrtimer *timer)
{
    int64_t now = rtc_monotonic_ns(), period;
    uint32_t flags;
    int sent;

    (void)timer;
    flags = spin_lock_irqsave(&input_lock);
    period = (int64_t)repeat_period_ms * 1000000;
    if (repeat_kb && period > 0) {
        for (sent = 0; sent < 4 && now >= repeat_due; sent++) {
            deliver(repeat_kb, repeat_key, KD_KEY_REPEAT, 0, 0);
            repeat_due += period;
        }
        if (now >= repeat_due) {
            repeat_due = now + period;
        }
        repeat_start();
    }
    spin_unlock_irqrestore(&input_lock, flags);
    input_console_serve();
}

void input_keyboard_attach(struct input_keyboard *kb, const char *name, const char *phys,
                           uint16_t bustype, uint16_t vendor, uint16_t product)
{
    uint8_t keys[EVDEV_KEY_BYTES];
    struct evdev *dev;

    k_memset(keys, 0, sizeof(keys));
    set1_keys(keys);
    dev = evdev_register(name, bustype, vendor, product, keys);
    evdev_describe(dev, phys, EVDEV_SCAN | EVDEV_KEYBOARD);
    input_keyboard_attach_dev(kb, dev);
}

void input_keyboard_attach_dev(struct input_keyboard *kb, struct evdev *dev)
{
    uint32_t flags;

    kb->dev = dev;
    flags = spin_lock_irqsave(&input_lock);
    evdev_report_repeat(kb->dev, repeat_delay_ms, repeat_period_ms);
    evdev_report_leds(kb->dev, evdev_leds(leds_wanted));
    kb->next = keyboards;
    keyboards = kb;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_keyboard_detach(struct input_keyboard *kb)
{
    struct input_keyboard **p;
    unsigned int code;
    uint32_t flags;

    flags = spin_lock_irqsave(&input_lock);
    for (p = &keyboards; *p; p = &(*p)->next) {
        if (*p == kb) {
            *p = kb->next;
            break;
        }
    }
    kb->next = NULL;
    if (repeat_kb == kb) {
        repeat_stop();
    }
    for (code = 1; code < INPUT_KEY_BYTES * 8; code++) {
        if (kb->down[code >> 3] & (1u << (code & 7))) {
            key_change(kb, 0, code, 0, 0);
        }
    }
    spin_unlock_irqrestore(&input_lock, flags);
    input_console_serve();
    evdev_unregister(kb->dev);
    kb->dev = NULL;
    kb->prefix = 0;
    kb->skip = 0;
}

/** EVIOCGKEYCODE of a set-1 keyboard: the entry at its scan code, which is
 * its place too. */
static int set1_get(void *ctx, struct evdev_keymap_entry *ke)
{
    const struct input_keyboard *kb = (const struct input_keyboard *)ctx;
    uint32_t index = ke->by_index ? ke->index : ke->scancode;

    if (index >= INPUT_SET1_KEYMAP) {
        return -EINVAL;
    }
    ke->index = ke->scancode = index;
    ke->keycode = kb->keymap[index];
    return 0;
}

/** EVIOCSKEYCODE of a set-1 keyboard. */
static int set1_set(void *ctx, const struct evdev_keymap_entry *ke, uint16_t *old)
{
    struct input_keyboard *kb = (struct input_keyboard *)ctx;
    uint32_t index = ke->by_index ? ke->index : ke->scancode;

    if (index >= INPUT_SET1_KEYMAP) {
        return -EINVAL;
    }
    *old = kb->keymap[index];
    kb->keymap[index] = ke->keycode;
    return 0;
}

/** Whether a scan code of a set-1 keyboard gives key code `code`. */
static int set1_maps(void *ctx, uint16_t code)
{
    const struct input_keyboard *kb = (const struct input_keyboard *)ctx;
    int i;

    for (i = 0; i < INPUT_SET1_KEYMAP; i++) {
        if (kb->keymap[i] == code) {
            return 1;
        }
    }
    return 0;
}

void input_keyboard_set1_keymap(struct input_keyboard *kb, uint16_t *map)
{
    struct evdev_keymap km;
    int i;

    for (i = 0; i < INPUT_SET1_KEYMAP; i++) {
        map[i] = (uint16_t)(i < 256 ? set1_keycode((unsigned)i) : 0);
    }
    kb->keymap = map;
    km.get = set1_get;
    km.set = set1_set;
    km.maps = set1_maps;
    km.ctx = kb;
    evdev_set_keymap(kb->dev, &km);
}

void input_set1_event(struct input_keyboard *kb, uint8_t code)
{
    unsigned scan;

    if (code == 0xE0 || code == 0xE1) {
        kb->prefix = code;
        kb->skip = code == 0xE1;
        return;
    }
    if (kb->skip) {
        kb->skip = 0;
        return;
    }
    if (code == 0x00 || code == 0xFA || code == 0xFE || code == 0xFF) {
        kb->prefix = 0;
        return;
    }
    scan = (code & 0x7Fu) | (kb->prefix ? 0x80u : 0u);
    kb->prefix = 0;
    if (scan == 0xAA || scan == 0xB6) {
        return;
    }
    key_take(kb, scan, kb->keymap ? kb->keymap[scan] : (unsigned int)set1_keycode(scan),
             !(code & 0x80), 1);
}
