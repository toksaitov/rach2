/*
 * evdev.h: the input devices of /dev/input/eventN, Linux's event interface,
 * through which every keyboard, button and mouse reports to user space.
 */
#ifndef _EVDEV_H_
#define _EVDEV_H_

#include "lib/kint.h"
#include "fs/file.h"

/*
 * A driver registers each device it finds, with the keys, axes and
 * properties it has, and reports each key and movement through it;
 * a reader opens the device's node and reads Linux's `struct input_event`
 * records, each open with a queue of its own. The node of device N is
 * /dev/input/eventN, major 13 and minor 64 + N, as on Linux, and is listed
 * only while N is registered. devfs.c owns the nodes and calls the
 * operations below.
 */

/* The most devices, event0 to event31, and their nodes' numbers. */
#define EVDEV_MAX        32
#define EVDEV_MAJOR      13
#define EVDEV_MINOR_BASE 64

/* The bus types of EVIOCGID, Linux's BUS_ values. */
#define EVDEV_BUS_USB   0x03
#define EVDEV_BUS_I8042 0x11
#define EVDEV_BUS_HOST  0x19

/* The bytes of a set of key codes, one bit for each of Linux's KEY_CNT,
 * 0x300, codes, as EVIOCGBIT(EV_KEY) and EVIOCGKEY give it. */
#define EVDEV_KEY_BYTES 96

struct evdev;

/* The event types, codes and keys the kernel's drivers report, with
 * Linux's numbers (<linux/input-event-codes.h>). */
#define EV_SYN        0x00
#define EV_KEY        0x01
#define EV_REL        0x02
#define EV_ABS        0x03
#define EV_MSC        0x04
#define EV_SW         0x05
#define EV_LED        0x11
#define EV_SND        0x12
#define EV_REP        0x14
#define EV_FF         0x15
#define EV_PWR        0x16
#define EV_CNT        0x20
#define SYN_REPORT    0
#define SYN_CONFIG    1
#define SYN_MT_REPORT 2
#define SYN_DROPPED   3
#define MSC_SCAN      4
#define MSC_TIMESTAMP 5
#define MSC_CNT       0x08
#define SW_CNT        0x11
#define LED_CNT       0x10
#define SND_CNT       0x08
#define FF_CNT        0x80
#define LED_NUML      0 /* the bit numbers of EV_LED's codes */
#define LED_CAPSL     1
#define LED_SCROLLL   2
#define REP_DELAY     0 /* EV_REP's codes, each a time in milliseconds */
#define REP_PERIOD    1

/* EV_REL's codes; a wheel's REL_WHEEL counts detents, up positive, and its
 * REL_WHEEL_HI_RES the same turn in 120ths of a detent. */
#define REL_X             0x00
#define REL_Y             0x01 /* positive toward the user */
#define REL_HWHEEL        0x06 /* positive to the right */
#define REL_WHEEL         0x08
#define REL_WHEEL_HI_RES  0x0b
#define REL_HWHEEL_HI_RES 0x0c
#define REL_CNT           0x10

/* EV_ABS's codes: the ones below ABS_MT_SLOT, and the multitouch ones from
 * ABS_MT_FIRST to ABS_MT_LAST, each a value of every slot of a device that
 * keeps slots (`evdev_init_slots`), and of the slot ABS_MT_SLOT chose. */
#define ABS_X              0x00
#define ABS_Y              0x01
#define ABS_PRESSURE       0x18
#define ABS_TOOL_WIDTH     0x1c
#define ABS_MT_SLOT        0x2f
#define ABS_MT_FIRST       0x30
#define ABS_MT_TOUCH_MAJOR 0x30 /* the contact's length, in the axes' units */
#define ABS_MT_TOUCH_MINOR 0x31
#define ABS_MT_WIDTH_MAJOR 0x32
#define ABS_MT_WIDTH_MINOR 0x33
#define ABS_MT_ORIENTATION 0x34
#define ABS_MT_POSITION_X  0x35
#define ABS_MT_POSITION_Y  0x36
#define ABS_MT_TOOL_TYPE   0x37
#define ABS_MT_BLOB_ID     0x38
#define ABS_MT_TRACKING_ID 0x39 /* the contact's number, -1 for none */
#define ABS_MT_PRESSURE    0x3a
#define ABS_MT_DISTANCE    0x3b
#define ABS_MT_TOOL_X      0x3c
#define ABS_MT_TOOL_Y      0x3d
#define ABS_MT_LAST        ABS_MT_TOOL_Y
#define ABS_CNT            0x40

/* ABS_MT_TOOL_TYPE values for fingers and palms. */
#define MT_TOOL_FINGER 0
#define MT_TOOL_PALM   2

/* The properties of EVIOCGPROP. */
#define INPUT_PROP_POINTER        0x00 /* moves a pointer on a screen */
#define INPUT_PROP_DIRECT         0x01 /* touches the screen it points at */
#define INPUT_PROP_BUTTONPAD      0x02 /* a touchpad whose pad is its button */
#define INPUT_PROP_SEMI_MT        0x03 /* its slots bound the contacts' box */
#define INPUT_PROP_TOPBUTTONPAD   0x04 /* its buttons are a strip at the top */
#define INPUT_PROP_POINTING_STICK 0x05 /* a stick, which reports force */
#define INPUT_PROP_CNT            0x20

/* The first code that is no key but a button, and the Braille keys, the
 * bounds of the keys Linux's console takes from any device. */
#define BTN_MISC      0x100
#define KEY_BRL_DOT1  0x1f1
#define KEY_BRL_DOT10 0x1fa

/* A mouse's buttons, EV_KEY codes. */
#define BTN_0       0x100
#define BTN_1       0x101
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112
#define BTN_SIDE    0x113
#define BTN_EXTRA   0x114
#define BTN_FORWARD 0x115
#define BTN_BACK    0x116

/* A touchpad's keys: a contact, and how many fingers touch, one to five. */
#define BTN_TOOL_FINGER    0x145
#define BTN_TOOL_QUINTTAP  0x148
#define BTN_TOUCH          0x14a
#define BTN_TOOL_DOUBLETAP 0x14d
#define BTN_TOOL_TRIPLETAP 0x14e
#define BTN_TOOL_QUADTAP   0x14f

/* What `evdev_describe` says a device reports beyond its keys. */
#define EVDEV_SCAN     0x01 /* MSC_SCAN, the code each key came from */
#define EVDEV_KEYBOARD 0x02 /* a keyboard's EV_REP and its three EV_LED LEDs */

/* An absolute axis's state and limits, Linux's `struct input_absinfo`,
 * which EVIOCGABS and EVIOCSABS copy: the same 24 bytes on both ABIs. */
struct input_absinfo {
    int32_t value; /* the last value reported */
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;       /* noise filtered out: a smaller change is dropped */
    int32_t flat;       /* the dead zone about the centre */
    int32_t resolution; /* units per millimetre, or per radian */
};

#define KEY_MUTE             113
#define KEY_VOLUMEDOWN       114
#define KEY_VOLUMEUP         115
#define KEY_POWER            116
#define KEY_PAUSE            119
#define KEY_SLEEP            142
#define KEY_WAKEUP           143
#define KEY_F16              186
#define KEY_CAMERA           212
#define KEY_BRIGHTNESSDOWN   224
#define KEY_BRIGHTNESSUP     225
#define KEY_SWITCHVIDEOMODE  227
#define KEY_WLAN             238
#define KEY_BRIGHTNESS_CYCLE 243
#define KEY_BRIGHTNESS_ZERO  244
#define KEY_DISPLAY_OFF      245
#define KEY_MICMUTE          248
#define KEY_MAX              0x2ff
#define KEY_CNT              (KEY_MAX + 1)

/**
 * Make an input device on the lowest free node, which nobody sees before
 * `evdev_register`, so that its driver describes it whole first. `name` is the
 * text EVIOCGNAME gives, such as "AT Translated Set 2 keyboard", copied
 * and cut to EVDEV_NAME_MAX bytes, so that the caller may free it;
 * `bustype`, `vendor` and `product` are what EVIOCGID gives;
 * `keys`, of EVDEV_KEY_BYTES bytes, has a bit set for each key code the
 * device can report, or NULL for no keys. Any context: the devices are a static
 * table, under a spinlock taken with interrupts off. Returns the device, or
 * NULL when all EVDEV_MAX nodes are taken. The caller registers it, or gives it
 * back with `evdev_unregister`.
 */
struct evdev *evdev_make(const char *name, uint16_t bustype, uint16_t vendor, uint16_t product,
                         const uint8_t *keys);

/**
 * Reserve the lowest free device slot for `evdev_make_in`. Any context. Returns
 * NULL when every slot is taken. The caller owns the reservation until
 * `evdev_register` shows the device made in it or `evdev_unregister` releases
 * it.
 */
struct evdev *evdev_reserve(void);

/**
 * `evdev_make` in the reservation `dev`, which cannot fail; NULL asks to
 * reserve a slot now and can return NULL. The supplied keys are added to any
 * configured on `dev`. Any context.
 */
struct evdev *evdev_make_in(struct evdev *dev, const char *name, uint16_t bustype, uint16_t vendor,
                            uint16_t product, const uint8_t *keys);

/**
 * Show the device `dev`, made and described, to programs: its node, its place
 * in /sys and its events, as Linux's input_register_device does. The driver has
 * set up all that an open, a request and the handlers look at. Any context. A
 * NULL `dev` is ignored.
 */
void evdev_register(struct evdev *dev);

/**
 * Give `dev` the text EVIOCGPHYS gives, such as "isa0060/serio0/input0",
 * copied and cut to EVDEV_TEXT_MAX bytes, and `flags`, EVDEV_SCAN and
 * EVDEV_KEYBOARD, the event types beyond EV_KEY that EVIOCGBIT says it
 * reports. Called once, before `evdev_register`. A NULL `dev` is ignored.
 */
void evdev_describe(struct evdev *dev, const char *phys, unsigned int flags);

/** Give `dev` the serial EVIOCGUNIQ, its `uniq` file and its uevent's
 * UNIQ give, copied and cut to EVDEV_TEXT_MAX bytes; "" is a serial too,
 * as Linux's USB HID gives a device without one. Until it is given,
 * EVIOCGUNIQ answers -ENOENT. A NULL `dev` is ignored. */
void evdev_set_uniq(struct evdev *dev, const char *uniq);

/** Give the reserved `dev` a sysfs directory handle for its input parent.
 * Zero leaves the parent to the input sysfs worker's usual discovery. */
void evdev_set_sysfs_parent(struct evdev *dev, int parent);

/** Give `dev` the version EVIOCGID gives, 0 until set. A NULL `dev` is
 * ignored. */
void evdev_set_version(struct evdev *dev, uint16_t version);

/**
 * Give `dev` the event `code` of `type`, EV_KEY, EV_REL or EV_LED, to
 * report, as Linux's `input_set_capability` does: a key, a relative axis,
 * a miscellaneous code or an LED. Called before `evdev_register`. A NULL `dev`
 * is ignored.
 */
void evdev_set_capability(struct evdev *dev, uint16_t type, uint16_t code);

/**
 * Give `dev` the absolute axis `code`, below ABS_CNT, with its limits and
 * its value 0, as Linux's `input_set_abs_params` does; EVIOCGABS then
 * answers for every axis of the device. Called before `evdev_register`. A NULL
 * `dev` is ignored.
 */
void evdev_set_abs(struct evdev *dev, uint16_t code, int32_t minimum, int32_t maximum, int32_t fuzz,
                   int32_t flat);

/** Give the absolute axis `code` of `dev` the resolution EVIOCGABS gives,
 * in units per millimetre, as Linux's `input_abs_set_res`. A NULL `dev` is
 * ignored. */
void evdev_set_abs_res(struct evdev *dev, uint16_t code, int32_t resolution);

/** Give `dev` the property `prop`, INPUT_PROP_*, which EVIOCGPROP lists.
 * A NULL `dev` is ignored. */
void evdev_set_prop(struct evdev *dev, unsigned int prop);

/* The most slots a device keeps, and the flags of `evdev_init_slots`,
 * Linux's INPUT_MT_* values. */
#define EVDEV_MT_SLOTS   1024
#define INPUT_MT_POINTER 0x0001 /* a touchpad: the finger counts and pointer */
#define INPUT_MT_DIRECT  0x0002 /* a touchscreen */
#define INPUT_MT_TRACK   0x0008 /* `evdev_mt_assign_slots` matches contacts */
#define INPUT_MT_SEMI_MT 0x0010 /* INPUT_PROP_SEMI_MT */

/* A contact's place, for `evdev_mt_assign_slots`. */
struct evdev_mt_pos {
    int32_t x;
    int32_t y;
};

/**
 * Give `dev` `num_slots` slots, up to EVDEV_MT_SLOTS, as Linux's
 * `input_mt_init_slots` does: the axes ABS_MT_SLOT and ABS_MT_TRACKING_ID,
 * every slot without a contact, and with INPUT_MT_POINTER or
 * INPUT_MT_DIRECT, BTN_TOUCH and ABS_X, ABS_Y and ABS_PRESSURE as copies of
 * the multitouch axes set before, without their fuzz; INPUT_MT_POINTER
 * adds the finger counts the slots can hold and INPUT_PROP_POINTER. Called
 * after the multitouch axes are set, before `evdev_register`. A count of
 * zero has no effect. Returns 0, -EINVAL for a count out of range or a
 * second call with another nonzero count, or -ENOMEM for larger devices
 * whose slots could not be allocated.
 */
int evdev_init_slots(struct evdev *dev, int num_slots, unsigned int flags);

/**
 * Report the state of the slot an ABS_MT_SLOT event chose last, as Linux's
 * `input_mt_report_slot_state`: a contact, `active` nonzero, keeps its
 * tracking number or takes the next, and is reported with ABS_MT_TRACKING_ID
 * and ABS_MT_TOOL_TYPE `tool`; no contact is a tracking number of -1. The
 * slot counts as used in this frame (`evdev_mt_drop_unused`). Returns
 * whether the slot has a contact. Any context.
 */
int evdev_mt_report_slot_state(struct evdev *dev, int tool, int active);

/** Return the active slot for the driver's contact `key`, or assign its key
 * to the first inactive slot unused in this frame. Returns -1 when full.
 * The reporter selects that slot and reports its state before the next call. */
int evdev_mt_get_slot_by_key(struct evdev *dev, int32_t key);

/** Return whether slot `slot` of `dev` has a contact, as Linux's
 * `input_mt_is_active`; 0 for a slot out of range. Any context. */
int evdev_mt_slot_active(struct evdev *dev, int slot);

/** End the slots' frame, keeping contacts that had no update in it. */
void evdev_mt_end_frame(struct evdev *dev);

/** Report `count` fingers with BTN_TOOL_FINGER to BTN_TOOL_QUINTTAP, as
 * Linux's `input_mt_report_finger_count`. */
void evdev_mt_report_finger_count(struct evdev *dev, int count);

/**
 * Report the pointer a program without slots reads, as Linux's
 * `input_mt_report_pointer_emulation`: BTN_TOUCH while any slot has a
 * contact, the place of the oldest contact in ABS_X and ABS_Y and its
 * pressure in ABS_PRESSURE, and with `use_count` the finger count of the
 * slots with contacts.
 */
void evdev_mt_report_pointer_emulation(struct evdev *dev, int use_count);

/** End the slots' frame, as Linux's `input_mt_drop_unused`: a contact in a
 * slot no `evdev_mt_report_slot_state` named since the last call is
 * lifted. */
void evdev_mt_drop_unused(struct evdev *dev);

/**
 * Fill `slots` with a slot for each of the `num_pos` contacts at `pos`, as
 * Linux's `input_mt_assign_slots`: the assignment that keeps each contact
 * nearest the one its slot had, within `dmax` units, 0 for any distance;
 * a new contact takes a free slot. Returns 0, -ENXIO for a device whose
 * slots do not track (INPUT_MT_TRACK), -EINVAL for more contacts than
 * slots.
 */
int evdev_mt_assign_slots(struct evdev *dev, int *slots, const struct evdev_mt_pos *pos,
                          int num_pos, int dmax);

/** Copy the state and limits of the absolute axis `code` of `dev` into
 * `*out`, for the device's handler, which has the device's lock. Returns 0, or
 * -EINVAL for an axis the device does not have. */
int evdev_get_abs(const struct evdev *dev, uint16_t code, struct input_absinfo *out);

/* A handler of a device's events in the kernel, as a handler of Linux's
 * input core: mouse.c's, which makes a touchpad's packets for the mouse
 * device. */
typedef void (*evdev_handler_t)(struct evdev *dev, uint16_t type, uint16_t code, int32_t value);

/**
 * Give `dev` the handler `fn`, called after its opens get each event that
 * passes the input core's filters, with the value they get, unless an open
 * holds the grab, which takes the events from the handler too, as Linux's
 * grab does. It is called in the reporter's context with the device's lock held
 * and interrupts off, as Linux calls one under `event_lock`, so it gets the
 * events of a driver and of a program's write one at a time; it may take only
 * spinlocks taken with interrupts off and must not report. Once
 * `evdev_unregister` returns, no call is under way. Called before
 * `evdev_register`. A NULL `dev` is ignored.
 */
void evdev_set_handler(struct evdev *dev, evdev_handler_t fn);

/* A driver's hook for the events that go to its device, as Linux's
 * `input_dev.event`: `ctx` is the driver's, given to `evdev_set_output`. */
typedef void (*evdev_output_t)(void *ctx, uint16_t type, uint16_t code, int32_t value);

/**
 * Give `dev` the output hook `fn`, called with `ctx` for each of its LEDs
 * that is lit or put out, whether by the console's locks
 * (`evdev_report_leds`) or by a program's EV_LED (`evdev_write`), and
 * whether or not an open holds the grab, as Linux's input core passes
 * EV_LED to the device's `event`. It is called with the device's lock held and
 * interrupts off, so it may take only spinlocks taken with interrupts off
 * and must not report; once `evdev_set_output` with a NULL `fn`, or
 * `evdev_unregister`, returns, no call is under way. A NULL `dev` is
 * ignored.
 */
void evdev_set_output(struct evdev *dev, evdev_output_t fn, void *ctx);

/* One entry of a device's keymap, as Linux's struct input_keymap_entry
 * names it: the entry's place in the map, its scan code, its key code, and
 * whether the entry is asked for by its place rather than its scan code. */
struct evdev_keymap_entry {
    uint32_t index;
    uint32_t scancode;
    uint16_t keycode;
    int by_index;
};

/*
 * A device's keymap, which EVIOCGKEYCODE and EVIOCSKEYCODE read and change,
 * as a driver's getkeycode and setkeycode serve Linux's: `get` fills in the
 * entry `ke` names, by its scan code or its place, with its place, scan
 * code and key code; `set` gives that entry `ke->keycode`, storing the key
 * code it had in `*old`; `maps` says whether any entry has key code `code`.
 * Each of the first two returns 0, or -EINVAL for no such entry. They are
 * called with the device's lock held, so that it cannot go meanwhile,
 * and may neither sleep nor report.
 */
struct evdev_keymap {
    int (*get)(void *ctx, struct evdev_keymap_entry *ke);
    int (*set)(void *ctx, const struct evdev_keymap_entry *ke, uint16_t *old);
    int (*maps)(void *ctx, uint16_t code);
    void *ctx;
};

/**
 * Give `dev` the keymap `km`, copied, for EVIOCGKEYCODE and EVIOCSKEYCODE;
 * a device without one answers them -EINVAL, as Linux's input core answers
 * for a device with no key code table. A NULL `dev` is ignored.
 */
void evdev_set_keymap(struct evdev *dev, const struct evdev_keymap *km);

/**
 * Take `dev` away: its node goes from /dev/input, a reader of an open of it
 * is woken and gets -ENODEV, and its slot is free for another device once
 * the last open closes. A device made and not registered, or a reservation, is
 * given back. Any context. A NULL `dev` is ignored.
 */
void evdev_unregister(struct evdev *dev);

/**
 * Report one event of `dev`: its type, code and value as Linux's
 * `struct input_event` has them, queued for every open of the device, or
 * only for the open that holds the grab; an EV_SYN SYN_REPORT ends a packet
 * and wakes the readers. Every event of a packet has the time of its first,
 * on the clock each open chose (EVIOCSCLOCKID). The input core's filters
 * apply, as Linux's: an event of a key or axis the device did not register
 * is dropped, as are a key's press while it is down and its release while
 * it is up (a repeat, value 2, passes), a relative motion of 0, and an
 * absolute value within the axis's fuzz of the last one. An open does not
 * get the events its masks leave out (EVIOCSMASK), nor a SYN_REPORT that
 * ends a packet it got nothing of; a SYN_REPORT that ends a packet of no
 * events reaches neither the opens nor the device's handler. A key that
 * passed, with no grab held, of a device that is no keyboard but can
 * report a key below BTN_MISC or a Braille key goes on to the console
 * (`input_console_key`), as Linux's console takes the keys of any such
 * device: a power button, a hotkey device, a keypad. Any context, an
 * interrupt handler among them, with no lock of the caller's needed, though the
 * events of one packet must come from one reporter; it does not sleep. An event
 * of a device not registered is dropped. A NULL `dev`, a device that could not
 * be made, is ignored.
 */
void evdev_report(struct evdev *dev, uint16_t type, uint16_t code, int32_t value);

/** Whether an open of `dev` holds the grab (EVIOCGRAB), which takes its
 * events from the kernel's other consumers, the console's keyboard among
 * them: 1 or 0. Any context. A NULL `dev` is not grabbed. */
int evdev_grabbed(struct evdev *dev);

/** Whether the key `code` of `dev` is down, as the last event of it that
 * passed the input core's filters left it, Linux's test_bit on the
 * device's `key`: 1 or 0. Any context. A NULL `dev` has no key down. */
int evdev_key_down(struct evdev *dev, uint16_t code);

/**
 * Report a keyboard's key as one packet: MSC_SCAN with `scan`, the code the
 * keyboard sent, then the key `code` down (`down` nonzero) or up, then
 * SYN_REPORT. A `code` of 0, a key the driver's table does not name, gives
 * the MSC_SCAN alone, so that a user can name the key from its code.
 */
void evdev_report_key(struct evdev *dev, uint32_t scan, uint16_t code, int down);

/**
 * Light the Num, Caps and Scroll Lock LEDs of the keyboard `dev`, `mask` a
 * bit 1 << LED_* for each LED on: an EV_LED event for each that changes,
 * then SYN_REPORT, as Linux's evdev reports the console's LEDs; EVIOCGLED
 * gives them, and the device's other LEDs are left as they are. Any context.
 * A NULL `dev` or one that is not a keyboard is ignored.
 */
void evdev_report_leds(struct evdev *dev, unsigned int mask);

/**
 * The LEDs lit on `dev`, a bit 1 << LED_* each, as EVIOCGLED gives them: a
 * keyboard's Num, Caps and Scroll Lock as the console has them, and any
 * other LED the device has as a program last wrote it with EV_LED, for
 * its driver to show. 0 for a NULL `dev`. Any context.
 */
unsigned int evdev_leds_lit(struct evdev *dev);

/**
 * Give the keyboard `dev` the repeat's times in milliseconds: an EV_REP
 * event, REP_DELAY or REP_PERIOD, for each that changes, then SYN_REPORT, as
 * Linux's input core reports a change of the repeat. Any context. A NULL
 * `dev` or one that is not a keyboard is ignored.
 */
void evdev_report_repeat(struct evdev *dev, int delay_ms, int period_ms);

/** Whether device `n`, from 0, is registered now: 1 or 0. */
int evdev_present(int n);

/**
 * Open device `n` on the new descriptor `e`: give it a queue of its own,
 * from the heap, in `e->priv`. devfs calls it before it binds the
 * descriptor to the operations below, and frees the descriptor when it
 * fails. Returns 0, -ENODEV for a device that is not registered, or
 * -ENOMEM. Neither this nor any call on the open takes the big lock.
 */
int32_t evdev_open(fd_entry_t *e, int n);

/**
 * Read whole records into `buf`: as many as fit in `count` bytes, in the
 * caller's layout, 16 bytes each on i686 and 24 on x86-64, where an i386
 * caller's call (`in_compat_syscall`) takes them in 16. A reader that
 * fell behind finds the oldest records dropped and a SYN_DROPPED in their
 * place. Sleeps while the queue is empty, unless the description is
 * nonblocking (-EAGAIN). Returns the bytes read, -EINVAL for a `count`
 * smaller than one record, -EFAULT, -EINTR, or -ENODEV once the device has
 * gone or the open was revoked (EVIOCREVOKE).
 */
int32_t evdev_read(fd_entry_t *e, char __user *buf, uint32_t count);

/**
 * Write whole records from `buf`, as many as fit in `count` bytes and in at
 * most 4096, in the caller's layout as `evdev_read` gives it, as Linux's
 * evdev_write takes them: each record's type, code and value are injected
 * as if the device reported them, its time ignored. A type the device
 * lacks is dropped. A keyboard's EV_LED lights or puts out an LED and its
 * EV_REP sets the repeat's delay or period, of every keyboard
 * (`input_set_leds`, `input_set_repeat`); any other event goes through the
 * input core's filters to the opens of the device, or to the open that
 * holds the grab, as `evdev_report` gives it; one that reaches them with no
 * grab held goes on to the console, a keyboard's key, or to the mouse queue,
 * a mouse's motion and buttons (`mouse_written`). The records of one write
 * follow each other: another program's write to the device waits, as a request
 * does. Returns the bytes taken, 0 for a `count` of 0, -EINVAL for a `count`
 * from 1 to one record less one byte, -EFAULT, -EINTR for a signal in that
 * wait, or -ENODEV once the device has gone or the open was revoked.
 */
int32_t evdev_write(fd_entry_t *e, const char __user *buf, uint32_t count);

/** The `poll` of an open device: POLLOUT, and POLLIN while its queue has a
 * record, or POLLHUP with POLLERR once the device has gone or the open was
 * revoked, as Linux's evdev_poll; `*wq` is the queue's wait queue. */
short evdev_poll(fd_entry_t *e, short events, struct wait_queue **wq);

/**
 * The ioctls of an open device, with Linux's numbers and answers:
 * EVIOCGVERSION, EVIOCGID, EVIOCGNAME, EVIOCGPHYS, EVIOCGUNIQ, EVIOCGPROP,
 * EVIOCGBIT, EVIOCGKEY, EVIOCGLED, EVIOCGSND, EVIOCGSW, EVIOCGABS and
 * EVIOCSABS, EVIOCGMTSLOTS, EVIOCGRAB, EVIOCREVOKE, EVIOCSCLOCKID,
 * EVIOCGMASK and EVIOCSMASK, and on a keyboard EVIOCGREP and EVIOCSREP,
 * which read and set every keyboard's repeat. -ENODEV on a device that has
 * gone or an open that was revoked, -EINVAL for another request, -EFAULT
 * for a bad pointer, -ENOSYS for the repeat's requests on a device that is
 * no keyboard, -EINTR for a signal while another request or a write on the
 * device is waited for.
 */
int32_t evdev_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg);

/** Release the queue of the open `e`, and its grab if it holds one. */
void evdev_close(fd_entry_t *e);

/*
 * What /sys shows of each device (evdev_sysfs.c), which a driver may
 * register in an interrupt, where /sys cannot be changed: a worker reads
 * the table after each change and brings /sys in line with it.
 */

/* The bytes of a device's name and of its other texts, with the NUL, the
 * name's as long as a USB HID device's (HID_NAME_MAX), and of a set of
 * bits of `n` codes in whole 64-bit words, which EVIOCGBIT's longs fit on
 * both ABIs. */
#define EVDEV_NAME_MAX      128
#define EVDEV_TEXT_MAX      64
#define EVDEV_BITS_BYTES(n) ((((n) + 63) / 64) * 8)

/* A device as one registration of it describes itself: a copy, taken at
 * once, of its texts, its EVIOCGID, the bits EVIOCGBIT gives of each type
 * and those EVIOCGPROP gives. */
struct evdev_desc {
    uint32_t gen; /* the registration's number, new at each `evdev_register` */
    int parent;   /* the supplied sysfs parent handle, or 0 */
    char name[EVDEV_NAME_MAX];
    char phys[EVDEV_TEXT_MAX]; /* "" for none */
    char uniq[EVDEV_TEXT_MAX]; /* "" for none or an empty serial */
    int has_uniq;              /* a serial, perhaps empty, was given */
    uint16_t id[4];            /* bustype, vendor, product, version */
    uint8_t ev[EVDEV_BITS_BYTES(EV_CNT)];
    uint8_t key[EVDEV_KEY_BYTES];
    uint8_t rel[EVDEV_BITS_BYTES(REL_CNT)];
    uint8_t abs[EVDEV_BITS_BYTES(ABS_CNT)];
    uint8_t msc[EVDEV_BITS_BYTES(MSC_CNT)];
    uint8_t led[EVDEV_BITS_BYTES(LED_CNT)];
    uint8_t snd[EVDEV_BITS_BYTES(SND_CNT)];
    uint8_t ff[EVDEV_BITS_BYTES(FF_CNT)];
    uint8_t sw[EVDEV_BITS_BYTES(SW_CNT)];
    uint8_t prop[EVDEV_BITS_BYTES(INPUT_PROP_CNT)];
};

/** Describe device `n` into `*out`: 1 while it is registered, 0 for a
 * slot with no device, or one whose device has gone. Any context. */
int evdev_snapshot(int n, struct evdev_desc *out);

/** The count of registrations, unregistrations and keymap changes so far;
 * a worker that has seen a count sleeps on `evdev_change_queue` until it
 * moves. */
uint32_t evdev_changes(void);

/** The wait queue every change `evdev_changes` counts wakes. */
struct wait_queue *evdev_change_queue(void);

/**
 * Bring /sys in line with the devices registered: add the directories of
 * each new device, /sys/class/input/inputN and its eventN with their links
 * and parents, and send their "add" uevents, in the order the devices
 * registered; send "remove" for each device that has gone and take its
 * entries away; and renew the description, its key capabilities among
 * them, that the files of each device still here show. In process context: it
 * sleeps for heap, for another sync and for the files being read. Defined in
 * evdev_sysfs.c.
 */
void evdev_sysfs_sync(void);

/* The files of /proc/bus/input, for `evdev_proc_text`. */
#define EVDEV_PROC_DEVICES  0
#define EVDEV_PROC_HANDLERS 1

/**
 * Write the file of /proc/bus/input that `file` names into `buf` of `cap`
 * bytes, as far as it fits: `devices`, a record for each device published
 * in /sys, in the order of their inputN, as Linux's input_devices_seq_show
 * gives them, or `handlers`, the one handler, evdev. Returns the length of
 * the whole text, which may pass `cap`; a `cap` of 0 counts alone. Takes
 * the lock `evdev_sysfs_sync` holds, and so may sleep. Defined in
 * evdev_sysfs.c.
 */
uint32_t evdev_proc_text(int file, char *buf, uint32_t cap);

/* The serio port of a touchpad's pass-through port, serio2, beside the
 * i8042's keyboard port 0 and mouse port 1. */
#define EVDEV_SERIO_PASS_THROUGH 2

/** Give the serio port `port` the firmware ID `id`, which its
 * `firmware_id` file and uevent show as Linux's serio core shows a port's
 * PNP IDs; the string must stay. Defined in evdev_sysfs.c. */
void evdev_sysfs_serio_firmware_id(int port, const char *id);

/**
 * Remove serio port `port`, its bus link, files and callbacks, after its
 * event devices have been unregistered. Withdraw their published entries
 * first, then send the port's remove uevent. Removing serio1 also removes
 * its pass-through port. A later registration makes the port again. In process
 * context, as `evdev_sysfs_sync`.
 */
void evdev_sysfs_serio_remove(int port);

/**
 * Whether serio port `port`'s `bind_mode` is manual, as a write of it set:
 * a driver then gives the port up when its reconnect fails, as Linux's
 * serio core finds no driver for a port in manual mode, and takes it back
 * once the mode is auto again. A port that is removed and made anew is in
 * auto mode. Reads one word, so it may be called in interrupt context.
 * Defined in evdev_sysfs.c.
 */
int evdev_sysfs_serio_manual(int port);

/**
 * Mark serio port `port` as left by its driver when `unbound` is nonzero,
 * and as bound again when it is 0, for a driver with no files of its own:
 * the keyboard's atkbd, whose failed reconnect leaves serio0 without one.
 * The port's uevent names the driver only while it is bound. Writes one
 * word, so it may be called in interrupt context or from the tick. Defined
 * in evdev_sysfs.c.
 */
void evdev_sysfs_serio_unbound(int port, int unbound);

/**
 * Make serio port `port` with no event device below it, as Linux's serio
 * core registers a port before any driver binds: at once when its parent,
 * serio1 for the pass-through port, is in /sys, else at the sync that
 * makes the parent. It stays until `evdev_sysfs_serio_remove`. In process
 * context, as `evdev_sysfs_sync`, or before /sys is started. Defined in
 * evdev_sysfs.c.
 */
void evdev_sysfs_serio_add(int port);

/**
 * Have `add` put a driver's own files below the directory of the serio
 * port `port`, where they stay while the driver is bound, across changes
 * of protocol, as Linux's driver core adds a driver's `dev_groups` to the
 * port it binds and removes them when it unbinds: `add` gets the directory
 * and returns 0 or -errno. NULL for none, as the driver unbinds. Before
 * /sys makes the directory, the call only keeps `add` for it; after, it
 * removes the files the last `add` made and calls `add` at once, in process
 * context. Defined in evdev_sysfs.c.
 */
void evdev_sysfs_serio_driver(int port, int (*add)(int dir));

/**
 * Have `add` put a protocol's files below the directory of the serio port
 * `port`, as Linux's psmouse adds a protocol's attributes to its port, in
 * place of the files the port's protocol had: `add` gets the directory and
 * returns 0 or -errno. NULL for none. Called by the driver when a protocol
 * binds, as the bring-up or a reconnect finds it or a write to `protocol`
 * sets it. Before /sys makes the directory, the call only keeps `add` for
 * it; after, it removes the files the last `add` made and calls `add` at
 * once, in process context, which waits for no call of a file marked
 * SYSFS_SHOW_OWN or SYSFS_STORE_OWN (sysfs.h). Defined in evdev_sysfs.c.
 */
void evdev_sysfs_serio_files(int port, int (*add)(int dir));

/** Start the worker that runs `evdev_sysfs_sync` at each change, kinputd,
 * after the first program has its pid, and sync the devices registered at
 * boot. Defined in evdev_sysfs.c. */
void evdev_sysfs_start(void);

#endif /* _EVDEV_H_ */
