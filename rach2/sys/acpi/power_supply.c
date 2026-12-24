/*
 * power_supply.c: the ACPI batteries, PNP0C0A, and AC adapters, ACPI0003, as
 * Linux's acpi battery and ac drivers give them: the power_supply class in
 * /sys/class/power_supply, which upower reads, and its uevents.
 */

#include "../klog.h"
#include "../timer.h"
#include "../fs/synthfs.h"
#include "../fs/sysfs.h"
#include "../lib/kctypes.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"

#ifndef RACH2_HOSTTEST
#include "acpi.h"

#include "devices.h"
#include "osl.h"
#endif

/* ACPI's value for a figure the firmware does not know, Linux's
 * ACPI_BATTERY_VALUE_UNKNOWN. */
#define PSY_UNKNOWN 0xFFFFFFFFu

/* Bytes of a string of _BIF or _BIX kept, with its NUL, Linux's
 * MAX_STRING_LENGTH. */
#define PSY_STR 64

/* The most elements of a package taken: _BIX's 21 of revision 1. */
#define PSY_ELEMS 21

#define PSY_BATTERIES 4
#define PSY_ADAPTERS  4

/* A read of a battery's files within this of the last _BST takes its
 * figures, Linux's cache_time. */
#define PSY_CACHE_MS 1000

/* The period of the refresh of every device, which sends a change when a
 * figure a user sees has moved without a Notify. */
#define PSY_REFRESH_MS 60000

/* The tries of a battery's first reading, and the pause between them, as
 * Linux's acpi_battery_update_retry. */
#define PSY_TRIES    5
#define PSY_RETRY_MS 20

/* _STA's bit of a battery in its slot, and its value without _STA. */
#define STA_BATTERY 0x10
#define STA_DEFAULT 0x0F

/* The bits of _BST's state. */
#define BST_DISCHARGING 0x1
#define BST_CHARGING    0x2
#define BST_CRITICAL    0x4
#define BST_LIMITING    0x8

/* A battery's Notify of new information, ACPI_BATTERY_NOTIFY_INFO. */
#define NOTIFY_INFO 0x81

/* The kinds of a package's element as the decoding takes them. */
#define PSY_ELEM_NONE 0 /* neither below: a package, a reference */
#define PSY_ELEM_INT  1
#define PSY_ELEM_STR  2 /* a string or a buffer */

/* An element of a method's result. */
struct psy_elem {
    int kind;
    uint64_t value;  /* an integer's */
    const char *str; /* a string's or a buffer's bytes */
    uint32_t len;    /* their number, a string's NUL left out */
};

/* What _BIF or _BIX says of a battery, its figures in the firmware's
 * units, PSY_UNKNOWN where it does not know one. */
struct psy_info {
    uint32_t unit;    /* 0: mW and mWh; 1: mA and mAh (_BIF's Power Unit) */
    uint32_t design;  /* the design capacity */
    uint32_t full;    /* the capacity of the last full charge */
    uint32_t voltage; /* the design voltage, mV */
    uint32_t cycles;  /* _BIX's cycle count; PSY_UNKNOWN from _BIF */
    char model[PSY_STR], serial[PSY_STR], type[PSY_STR], oem[PSY_STR];
};

/* What _BST says, in the same units. */
struct psy_state {
    uint32_t state;   /* BST_* bits */
    uint32_t rate;    /* the rate of charge or discharge */
    uint32_t now;     /* the remaining capacity */
    uint32_t voltage; /* mV */
};

/* _BIF's and _BIX's fields, by their place in each package, and the
 * number of elements each must have, as Linux's info_offsets and
 * extended_info_offsets. */
struct psy_layout {
    uint32_t count;
    int unit, design, full, voltage, cycles, model, serial, type, oem;
};

static const struct psy_layout bif_layout = {13, 0, 1, 2, 4, -1, 9, 10, 11, 12};
static const struct psy_layout bix_layout = {20, 1, 2, 3, 5, 8, 16, 17, 18, 19};

/* The quirks Linux's acpi_battery_quirks finds by the figures. */
#define QUIRK_PERCENT  0x1 /* the capacities are percentages of the design */
#define QUIRK_DEGRADED 0x2 /* the charge passes a full charge worn below the design */

/* A battery's slot. Its files are there while a battery is in it and its
 * firmware has answered _BIF or _BIX and _BST. kacpid alone changes a slot
 * once the boot has made it, but for the figures of _BST, which a read of a
 * file brings up to date too: the figures, from `present` to `st`, are read
 * and changed under `figures_lock`, and the rest is kacpid's. Two readings of
 * _BST may overlap; each has a number from its start, and one that a later
 * reading has overtaken is dropped. */
struct psy_battery {
    void *handle;     /* the device's ACPI_HANDLE */
    char name[8];     /* the power supply's, as Linux names it */
    int index;        /* its number among the PNP0C0A devices */
    int bix;          /* the device has _BIX */
    int present;      /* _STA's battery bit, as last read */
    int have_info;    /* `info` holds a reading */
    int have_state;   /* `st` holds a reading, taken at `read_at` */
    unsigned quirks;  /* QUIRK_* */
    uint64_t read_at; /* the tick of the last good _BST */
    uint32_t begun;   /* the number of the last _BST begun */
    uint32_t kept;    /* the number of the one `st` holds */
    struct psy_info info;
    struct psy_state st;
    int shown_unit;          /* the files' names are of mA and mAh */
    int shown_broken;        /* the files leave the capacities out */
    int refused;             /* sysfs refused its files, which was said */
    const char *said_status; /* what the last uevent said */
    uint32_t said_capacity;
    int dir, link; /* sysfs: its directory and its class link */
};

/* An AC adapter. Its files are there from the boot on. kacpid alone keeps an
 * answer of _PSR; a read of the file `online` asks for one of its own, so that
 * it takes no change from the uevent that is to tell it. */
struct psy_adapter {
    void *handle;
    char name[8];
    int index;
    volatile int online; /* _PSR's answer, 0 or 1, or -1 before one */
    int dir, link;
};

/* What the driver asks of the firmware, through which the host test drives
 * it over a model (tests/host/power_supply_hosttest.c). */
struct psy_ops {
    /** Evaluate `method`, four characters, of device `h` and give `take`
     * its result: a package's elements, or an integer, string or buffer as
     * one element. Returns what `take` returned, or -ENODEV when the method
     * is missing, fails or returns nothing. May sleep. */
    int (*eval)(void *h, const char *method,
                int (*take)(void *arg, const struct psy_elem *e, uint32_t n), void *arg);
    /** Whether device `h` has `method`. */
    int (*has)(void *h, const char *method);
    /** Wait `ms` milliseconds. */
    void (*sleep_ms)(uint32_t ms);
};

/* The files of a battery, in Linux's order of the properties, which its
 * uevent follows. A battery in mA and mAh has the names of the second row
 * where they differ. */
#define BA_STATUS      0
#define BA_PRESENT     1
#define BA_TECHNOLOGY  2
#define BA_CYCLES      3
#define BA_VOLT_DESIGN 4
#define BA_VOLT_NOW    5
#define BA_RATE        6
#define BA_FULL_DESIGN 7
#define BA_FULL        8
#define BA_NOW         9
#define BA_CAPACITY    10
#define BA_LEVEL       11
#define BA_TYPE        12
#define BA_MODEL       13
#define BA_MAKER       14
#define BA_SERIAL      15
#define BA_COUNT       16

static const char *const battery_names[2][BA_COUNT] = {
    {"status", "present", "technology", "cycle_count", "voltage_min_design", "voltage_now",
     "power_now", "energy_full_design", "energy_full", "energy_now", "capacity", "capacity_level",
     "type", "model_name", "manufacturer", "serial_number"},
    {"status", "present", "technology", "cycle_count", "voltage_min_design", "voltage_now",
     "current_now", "charge_full_design", "charge_full", "charge_now", "capacity", "capacity_level",
     "type", "model_name", "manufacturer", "serial_number"}};

/* An adapter's files. */
#define AA_ONLINE 0
#define AA_TYPE   1
#define AA_COUNT  2

static const char *const adapter_names[AA_COUNT] = {"online", "type"};

static const struct psy_ops *ops;
static struct psy_battery batteries[PSY_BATTERIES];
static struct psy_adapter adapters[PSY_ADAPTERS];
static int nbatteries, nadapters;
static struct sysfs_attr battery_attrs[2][BA_COUNT], adapter_attrs[AA_COUNT];
static int class_dir; /* /sys/class/power_supply */

/* Over the figures of every battery, for as long as a copy of them takes: a
 * method is evaluated without it. */
static struct spinlock figures_lock = SPINLOCK_INIT_NAMED("psy_figures_lock");

/* ---- the decoding ---- */

/** The integer of `e` as Linux keeps it, its low 32 bits, or PSY_UNKNOWN
 * when it is not an integer. */
static uint32_t elem_int(const struct psy_elem *e)
{
    return e->kind == PSY_ELEM_INT ? (uint32_t)e->value : PSY_UNKNOWN;
}

/**
 * Copy `e` as text into `out`, PSY_STR bytes: a string's or a buffer's
 * bytes, an integer's eight bytes from the lowest as Linux copies them, or
 * nothing for another kind. The text ends at the first NUL or other byte
 * that is not printable ASCII, as Linux ends a model number.
 */
static void elem_str(const struct psy_elem *e, char *out)
{
    uint8_t raw[8];
    const uint8_t *src = raw;
    uint32_t i, n = 0;

    if (e->kind == PSY_ELEM_STR && e->str != NULL) {
        src = (const uint8_t *)e->str;
        n = e->len;
    } else if (e->kind == PSY_ELEM_INT) {
        for (i = 0; i < 8; i++) {
            raw[i] = (uint8_t)(e->value >> (8 * i));
        }
        n = 8;
    }
    if (n > PSY_STR - 1) {
        n = PSY_STR - 1;
    }
    for (i = 0; i < n && src[i] >= 0x20 && src[i] < 0x7F; i++) {
        out[i] = (char)src[i];
    }
    out[i] = '\0';
}

/**
 * Decode the `n` elements of a _BIF, or of a _BIX when `bix` is set, into
 * `out`, as Linux's extract_package: an element that should be an integer
 * and is not reads as unknown. Returns 0, or -EFAULT for a package shorter
 * than its layout, which leaves `out` as it was.
 */
static int psy_decode_info(const struct psy_elem *e, uint32_t n, int bix, struct psy_info *out)
{
    const struct psy_layout *l = bix ? &bix_layout : &bif_layout;
    struct psy_info in;

    if (n < l->count) {
        return -EFAULT;
    }
    in.unit = elem_int(&e[l->unit]);
    in.design = elem_int(&e[l->design]);
    in.full = elem_int(&e[l->full]);
    in.voltage = elem_int(&e[l->voltage]);
    in.cycles = l->cycles >= 0 ? elem_int(&e[l->cycles]) : PSY_UNKNOWN;
    elem_str(&e[l->model], in.model);
    elem_str(&e[l->serial], in.serial);
    elem_str(&e[l->type], in.type);
    elem_str(&e[l->oem], in.oem);
    *out = in;
    return 0;
}

/**
 * Decode the `n` elements of a _BST into `out`, for a battery of `unit`.
 * A rate in mA whose low 16 bits are negative is made positive, as Linux
 * does for firmware that reports a discharge as negative. Returns 0, or
 * -EFAULT for fewer than four elements.
 */
static int psy_decode_state(const struct psy_elem *e, uint32_t n, uint32_t unit,
                            struct psy_state *out)
{
    struct psy_state s;
    int32_t low;

    if (n < 4) {
        return -EFAULT;
    }
    s.state = elem_int(&e[0]);
    s.rate = elem_int(&e[1]);
    s.now = elem_int(&e[2]);
    s.voltage = elem_int(&e[3]);
    if (s.state == PSY_UNKNOWN) {
        s.state = 0;
    }
    low = (int32_t)(s.rate & 0xFFFFu);
    if (unit == 1 && s.rate != PSY_UNKNOWN && low >= 0x8000) {
        s.rate = (uint32_t)(0x10000 - low);
    }
    *out = s;
    return 0;
}

/** Whether `c` is a capacity the firmware knows: neither 0 nor unknown,
 * Linux's ACPI_BATTERY_CAPACITY_VALID. */
static int capacity_valid(uint32_t c)
{
    return c != 0 && c != PSY_UNKNOWN;
}

/** `a * b / d` rounded down, for `d` above 0, without a product past 32
 * bits: `a` and `d` are halved together until it fits, as no figure of a
 * real battery needs. */
static uint32_t mul_div(uint32_t a, uint32_t b, uint32_t d)
{
    while (b != 0 && a > 0xFFFFFFFFu / b) {
        a >>= 1;
        d >>= 1;
    }
    return d == 0 ? 0 : a * b / d;
}

/**
 * Bring a reading of `b` to what Linux reports, after a _BIF or a _BST:
 * capacities given as percentages, which a full charge of 100 with no rate
 * shows, become the design's share; and a remaining capacity above a full
 * charge worn below the design is cut to the full charge. Linux's
 * acpi_battery_quirks, but for the ThinkPad's, which needs the DMI.
 */
static void psy_quirks(struct psy_battery *b)
{
    struct psy_info *i = &b->info;
    struct psy_state *s = &b->st;

    if (!(b->quirks & QUIRK_PERCENT) && i->full == 100 && s->rate == PSY_UNKNOWN && s->now <= 100) {
        b->quirks |= QUIRK_PERCENT;
        i->full = i->design;
        s->now = mul_div(s->now, i->full, 100);
    }
    if (!(b->quirks & QUIRK_DEGRADED) && capacity_valid(i->full) && capacity_valid(i->design) &&
        i->full < i->design && s->now != PSY_UNKNOWN && s->now > i->full) {
        b->quirks |= QUIRK_DEGRADED;
    }
    if ((b->quirks & QUIRK_DEGRADED) && s->now != PSY_UNKNOWN && s->now > i->full) {
        s->now = i->full;
    }
}

/** Whether the battery holds a full charge: its remaining capacity is that
 * of the last full charge, or reaches the design's, as Linux's
 * acpi_battery_is_full. */
static int psy_is_full(const struct psy_info *i, const struct psy_state *s)
{
    if (s->now == PSY_UNKNOWN || s->now == 0) {
        return 0;
    }
    if (i->full == s->now) {
        return 1;
    }
    return capacity_valid(i->design) && i->design <= s->now;
}

/**
 * The battery's `status`, as Linux's acpi battery chooses it: a discharge
 * at no rate while the system runs on AC (`supplied`) is "Not charging",
 * as on firmware that keeps the bit after the adapter comes; a charge is
 * "Charging" unless the battery is full at no rate; with neither bit, a
 * full battery is "Full" and any other "Not charging".
 */
static const char *psy_status(const struct psy_info *i, const struct psy_state *s, int supplied)
{
    if (s->state & BST_DISCHARGING) {
        return supplied && s->rate == 0 ? "Not charging" : "Discharging";
    }
    if (s->state & BST_CHARGING) {
        return !psy_is_full(i, s) || (s->rate != PSY_UNKNOWN && s->rate > 0) ? "Charging"
                                                                             : "Not charging";
    }
    if (s->state & BST_LIMITING) {
        return "Not charging";
    }
    return psy_is_full(i, s) ? "Full" : "Not charging";
}

/** The battery's `capacity`, the remaining share of the last full charge
 * or else of the design, in per cent rounded to the nearest, which may pass
 * 100 as Linux's does; PSY_UNKNOWN when a figure is unknown. */
static uint32_t psy_capacity(const struct psy_info *i, const struct psy_state *s)
{
    uint32_t full = capacity_valid(i->full) ? i->full : i->design, twice;

    if (s->now == PSY_UNKNOWN || !capacity_valid(full)) {
        return PSY_UNKNOWN;
    }
    twice = mul_div(s->now, 200, full);
    return twice / 2 + twice % 2;
}

/** The battery's `capacity_level`: "Critical" by _BST's bit, "Full" for a
 * full battery that neither charges nor discharges, else "Normal". */
static const char *psy_capacity_level(const struct psy_info *i, const struct psy_state *s)
{
    if (s->state & BST_CRITICAL) {
        return "Critical";
    }
    if ((s->state & (BST_DISCHARGING | BST_CHARGING | BST_LIMITING)) == 0 && psy_is_full(i, s)) {
        return "Full";
    }
    return "Normal";
}

/** Whether `s` begins with `word`, whatever the case of their letters, and
 * ends there unless `prefix` is set. */
static int same_word(const char *s, const char *word, int prefix)
{
    size_t k;

    for (k = 0; word[k] != '\0'; k++) {
        if (k_tolower(s[k]) != k_tolower(word[k])) {
            return 0;
        }
    }
    return prefix || s[k] == '\0';
}

/** The battery's `technology` by its type string, as Linux's
 * acpi_battery_technology reads it. */
static const char *psy_technology(const struct psy_info *i)
{
    if (same_word(i->type, "NiCd", 0)) {
        return "NiCd";
    }
    if (same_word(i->type, "NiMH", 0)) {
        return "NiMH";
    }
    if (same_word(i->type, "LION", 0) || same_word(i->type, "LI-ION", 1)) {
        return "Li-ion";
    }
    if (same_word(i->type, "LiP", 0)) {
        return "Li-poly";
    }
    return "Unknown";
}

/** Whether the system runs on AC, as Linux's power_supply_is_system_supplied
 * answers: some adapter online, or no adapter that has answered. */
static int psy_supplied(void)
{
    int n, known = 0;

    for (n = 0; n < nadapters; n++) {
        if (adapters[n].online == 1) {
            return 1;
        }
        known |= adapters[n].online >= 0;
    }
    return !known;
}

/**
 * The power supply's name, as Linux's acpi_device_bid gives it: the
 * device's name in the namespace, the four characters at `seg`, with
 * underscores at its end taken off but for the first two characters.
 */
static void psy_name(const char *seg, char *out)
{
    int n;

    k_memcpy(out, seg, 4);
    out[4] = '\0';
    for (n = 3; n > 1 && out[n] == '_'; n--) {
        out[n] = '\0';
    }
}

/* ---- the text of the files ---- */

/* A text being written into `buf` of `cap` bytes; `len` counts what did
 * not fit too, as a sysfs show returns it. */
struct psy_text {
    char *buf;
    uint32_t cap, len;
};

/** Put `c`, when it fits, and count it. */
static void put_char(struct psy_text *t, char c)
{
    if (t->len < t->cap) {
        t->buf[t->len] = c;
    }
    t->len++;
}

/** Put the string `s`. */
static void put_str(struct psy_text *t, const char *s)
{
    for (; *s != '\0'; s++) {
        put_char(t, *s);
    }
}

/** Put `s` in capitals, as a file's name is a uevent's key. */
static void put_upper(struct psy_text *t, const char *s)
{
    for (; *s != '\0'; s++) {
        put_char(t, k_toupper(*s));
    }
}

/** Put `v` in decimal, with three zeros after it when `milli` is set and
 * it is not 0: a figure in milli-units as Linux's micro-units, with no
 * product that could pass 32 bits. */
static void put_u32(struct psy_text *t, uint32_t v, int milli)
{
    char digits[13];
    int n = 0;

    if (milli && v != 0) {
        digits[n++] = '0';
        digits[n++] = '0';
        digits[n++] = '0';
    }
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (n > 0) {
        put_char(t, digits[--n]);
    }
}

/** Whether a battery's file `attr` is one of the capacities, which a
 * battery that knows neither its full charge nor its design leaves out,
 * as Linux's full_cap_broken properties do. */
static int capacity_attr(int attr)
{
    return attr == BA_FULL_DESIGN || attr == BA_FULL || attr == BA_CAPACITY || attr == BA_LEVEL;
}

/** Whether `b`'s figures leave the capacities out. */
static int battery_broken(const struct psy_battery *b)
{
    return !capacity_valid(b->info.full) && !capacity_valid(b->info.design);
}

/**
 * Put the value of `b`'s file `attr` from the figures kept, without its
 * newline, as Linux's acpi_battery_get_property gives it: the units of
 * energy, charge, power, current and voltage in millionths. Returns 0, or
 * -ENODEV for a figure the firmware does not know, as Linux's does.
 */
static int battery_value(const struct psy_battery *b, int attr, struct psy_text *t)
{
    const struct psy_info *i = &b->info;
    const struct psy_state *s = &b->st;
    uint32_t v;
    int milli = 1;

    switch (attr) {
    case BA_STATUS:
        put_str(t, psy_status(i, s, psy_supplied()));
        return 0;
    case BA_PRESENT:
        put_u32(t, (uint32_t)b->present, 0);
        return 0;
    case BA_TECHNOLOGY:
        put_str(t, psy_technology(i));
        return 0;
    case BA_CYCLES:
        v = i->cycles;
        milli = 0;
        break;
    case BA_VOLT_DESIGN:
        v = i->voltage;
        break;
    case BA_VOLT_NOW:
        v = s->voltage;
        break;
    case BA_RATE:
        v = s->rate;
        break;
    case BA_FULL_DESIGN:
        v = capacity_valid(i->design) ? i->design : PSY_UNKNOWN;
        break;
    case BA_FULL:
        v = capacity_valid(i->full) ? i->full : PSY_UNKNOWN;
        break;
    case BA_NOW:
        v = s->now;
        break;
    case BA_CAPACITY:
        v = psy_capacity(i, s);
        milli = 0;
        break;
    case BA_LEVEL:
        put_str(t, psy_capacity_level(i, s));
        return 0;
    case BA_TYPE:
        put_str(t, "Battery");
        return 0;
    case BA_MODEL:
        put_str(t, i->model);
        return 0;
    case BA_MAKER:
        put_str(t, i->oem);
        return 0;
    case BA_SERIAL:
        put_str(t, i->serial);
        return 0;
    default:
        return -ENODEV;
    }
    if (v == PSY_UNKNOWN) {
        return -ENODEV;
    }
    put_u32(t, v, milli);
    return 0;
}

/**
 * Put the variables of `b`'s uevent, as Linux's power_supply_uevent: its
 * name and type, then each file's value as POWER_SUPPLY_NAME=value in the
 * files' order, those the firmware does not know left out. From the
 * figures kept, since a uevent's text must not wait for the firmware.
 */
static void battery_vars(const struct psy_battery *b, struct psy_text *t)
{
    uint32_t mark;
    int attr, unit = b->shown_unit;

    put_str(t, "POWER_SUPPLY_NAME=");
    put_str(t, b->name);
    put_str(t, "\nPOWER_SUPPLY_TYPE=Battery\n");
    for (attr = 0; attr < BA_COUNT; attr++) {
        if (attr == BA_TYPE || (b->shown_broken && capacity_attr(attr))) {
            continue;
        }
        mark = t->len;
        put_str(t, "POWER_SUPPLY_");
        put_upper(t, battery_names[unit][attr]);
        put_char(t, '=');
        if (battery_value(b, attr, t) < 0) {
            t->len = mark;
            continue;
        }
        put_char(t, '\n');
    }
}

/** Put the variables of `a`'s uevent: its name, its type, and whether it
 * is online once _PSR has answered. */
static void adapter_vars(const struct psy_adapter *a, struct psy_text *t)
{
    put_str(t, "POWER_SUPPLY_NAME=");
    put_str(t, a->name);
    put_str(t, "\nPOWER_SUPPLY_TYPE=Mains\n");
    if (a->online >= 0) {
        put_str(t, "POWER_SUPPLY_ONLINE=");
        put_u32(t, (uint32_t)a->online, 0);
        put_char(t, '\n');
    }
}

/* ---- the readings ---- */

/* What `take_info` decodes into. */
struct info_arg {
    struct psy_info *out;
    int bix;
};

/* What `take_state` decodes into. */
struct state_arg {
    struct psy_state *out;
    uint32_t unit;
};

/** Take an integer result into the uint64_t at `arg`. 0, or -ENODEV for
 * another. */
static int take_int(void *arg, const struct psy_elem *e, uint32_t n)
{
    if (n < 1 || e[0].kind != PSY_ELEM_INT) {
        return -ENODEV;
    }
    *(uint64_t *)arg = e[0].value;
    return 0;
}

/** Take a _BIF or a _BIX, as `psy_decode_info`. */
static int take_info(void *arg, const struct psy_elem *e, uint32_t n)
{
    struct info_arg *a = (struct info_arg *)arg;

    return psy_decode_info(e, n, a->bix, a->out);
}

/** Take a _BST, as `psy_decode_state`. */
static int take_state(void *arg, const struct psy_elem *e, uint32_t n)
{
    struct state_arg *a = (struct state_arg *)arg;

    return psy_decode_state(e, n, a->unit, a->out);
}

/** Copy `b`, its figures of one moment, to `*out`. */
static void battery_copy(const struct psy_battery *b, struct psy_battery *out)
{
    uint32_t flags = spin_lock_irqsave(&figures_lock);

    *out = *b;
    spin_unlock_irqrestore(&figures_lock, flags);
}

/** Read whether a battery is in `b`'s slot, by _STA's bit 4; a slot with
 * no _STA has none, as Linux takes its default status. 0, or -ENODEV. */
static int battery_sta(struct psy_battery *b)
{
    uint64_t sta = STA_DEFAULT;
    uint32_t flags;

    if (ops->has(b->handle, "_STA") && ops->eval(b->handle, "_STA", take_int, &sta) != 0) {
        return -ENODEV;
    }
    flags = spin_lock_irqsave(&figures_lock);
    b->present = (sta & STA_BATTERY) != 0;
    if (!b->present) {
        b->have_info = b->have_state = 0;
    }
    spin_unlock_irqrestore(&figures_lock, flags);
    return 0;
}

/** Read `b`'s _BIX, or its _BIF when it has no _BIX or that fails, as
 * Linux's acpi_battery_get_info. 0, or -ENODEV or -EFAULT with the figures
 * kept as they were. */
static int battery_info(struct psy_battery *b)
{
    struct psy_info in;
    struct info_arg a;
    uint32_t flags;
    int bix, rc = -ENODEV;

    a.out = &in;
    for (bix = b->bix; bix >= 0 && rc != 0; bix--) {
        a.bix = bix;
        rc = ops->eval(b->handle, bix ? "_BIX" : "_BIF", take_info, &a);
    }
    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&figures_lock);
    b->info = in;
    if (b->quirks & QUIRK_PERCENT) {
        b->info.full = b->info.design;
    }
    b->have_info = 1;
    psy_quirks(b);
    spin_unlock_irqrestore(&figures_lock, flags);
    return 0;
}

/** Read `b`'s _BST. 0, or -ENODEV or -EFAULT with the figures kept as
 * they were, so that a failed reading never shows as an empty battery. A
 * reader's that began before one kacpid has kept meanwhile changes nothing,
 * or a program told of a plug would read the state from before it. */
static int battery_state(struct psy_battery *b)
{
    struct psy_state s;
    struct state_arg a;
    uint32_t flags, mine;
    int rc;

    a.out = &s;
    flags = spin_lock_irqsave(&figures_lock);
    a.unit = b->info.unit;
    mine = ++b->begun;
    spin_unlock_irqrestore(&figures_lock, flags);
    rc = ops->eval(b->handle, "_BST", take_state, &a);
    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&figures_lock);
    if ((int32_t)(mine - b->kept) > 0) {
        if ((b->quirks & QUIRK_PERCENT) && s.now <= 100) {
            s.now = mul_div(s.now, b->info.full, 100);
        }
        b->st = s;
        b->have_state = 1;
        b->read_at = tick_count();
        b->kept = mine;
        psy_quirks(b);
    }
    spin_unlock_irqrestore(&figures_lock, flags);
    return 0;
}

/** Ask `a`'s _PSR into `*online`: 0, or -ENODEV. */
static int adapter_ask(const struct psy_adapter *a, int *online)
{
    uint64_t v;

    if (ops->eval(a->handle, "_PSR", take_int, &v) != 0) {
        return -ENODEV;
    }
    *online = v != 0;
    return 0;
}

/** Read `a`'s _PSR and keep it, on kacpid. 0, or -ENODEV with what it had
 * kept. */
static int adapter_read(struct psy_adapter *a)
{
    int online, rc = adapter_ask(a, &online);

    if (rc == 0) {
        a->online = online;
    }
    return rc;
}

/* ---- the files ---- */

/** The directory `name` below `parent`, made when it is not there: its
 * handle, or -errno. */
static int dir_at(int parent, const char *name)
{
    int h;

    if (parent < 0) {
        return parent;
    }
    h = sysfs_node_child(parent, name, (int)k_strlen(name));
    if (h > 0 && sysfs_node_kind(h) == SYSFS_NODE_DIR) {
        return h;
    }
    return sysfs_add_dir(parent, name);
}

/**
 * The directory of the ACPI device `hid` of number `index`, `HID:NN` in
 * hexadecimal as Linux names one, made on its first use. Linux nests it
 * as the namespace nests the device; here every one is on the system bus,
 * LNXSYSTM:00/LNXSYBUS:00, as a battery of \_SB is on Linux.
 */
static int device_dir(const char *hid, int index)
{
    static const char hex[] = "0123456789abcdef";
    char name[16];
    size_t n = k_strlen(hid);

    k_memcpy(name, hid, n);
    name[n] = ':';
    name[n + 1] = hex[(index >> 4) & 15];
    name[n + 2] = hex[index & 15];
    name[n + 3] = '\0';
    return dir_at(dir_at(dir_at(sysfs_anchor(SYSFS_DEVICES, 0), "LNXSYSTM:00"), "LNXSYBUS:00"),
                  name);
}

/** Make the power supply's directory `name` below the ACPI device `hid`'s,
 * with its links `subsystem` and `device`, and its link in the class: the
 * directory's handle in `*dir` and the link's in `*link`, and 0, or -errno
 * with nothing of it left. Its uevent and its files, and saying that sysfs
 * refused them, are the caller's. */
static int supply_make(const char *hid, int index, const char *name, int *dir, int *link)
{
    int dev = device_dir(hid, index), h;

    h = *dir = dev < 0 ? dev : sysfs_add_dir(dir_at(dev, "power_supply"), name);
    if (h >= 0) {
        h = sysfs_add_link(*dir, "subsystem", class_dir);
    }
    if (h >= 0) {
        h = sysfs_add_link(*dir, "device", dev);
    }
    if (h >= 0) {
        h = *link = sysfs_add_link(class_dir, name, *dir);
    }
    if (h < 0) {
        if (*dir > 0) {
            sysfs_remove(*dir);
        }
        *dir = *link = 0;
        return h;
    }
    return 0;
}

/** Take a power supply's files away after its uevent "remove", as Linux's
 * power_supply_unregister, once the reads of them under way have returned; no
 * lock is held, since one evaluates a method. */
static void supply_unmake(int *dir, int *link)
{
    if (*dir <= 0) {
        return;
    }
    (void)sysfs_uevent(*dir, "remove", NULL);
    sysfs_remove(*link);
    sysfs_remove(*dir);
    *dir = *link = 0;
}

static int32_t battery_uevent(void *obj, int arg, char *buf, uint32_t cap);
static int32_t adapter_uevent(void *obj, int arg, char *buf, uint32_t cap);

/** Note what `b`'s next uevent is weighed against, and send it. */
static void battery_send(struct psy_battery *b, const char *action)
{
    struct psy_battery now;

    battery_copy(b, &now);
    b->said_status = psy_status(&now.info, &now.st, psy_supplied());
    b->said_capacity = psy_capacity(&now.info, &now.st);
    (void)sysfs_uevent(b->dir, action, NULL);
}

/** Send `a`'s uevent "change". */
static void adapter_send(const struct psy_adapter *a)
{
    (void)sysfs_uevent(a->dir, "change", NULL);
}

/** Whether `b`'s status or capacity moved since its last uevent. */
static int battery_moved(const struct psy_battery *b)
{
    struct psy_battery now;

    battery_copy(b, &now);
    return !same_word(b->said_status, psy_status(&now.info, &now.st, psy_supplied()), 0) ||
           b->said_capacity != psy_capacity(&now.info, &now.st);
}

/** Make `b`'s files, in the names of its unit and without the capacities
 * it does not know, and send "add". 0, or -errno with none made, said once
 * of each battery since the refresh tries again. */
static int battery_make(struct psy_battery *b)
{
    int unit, broken, attr, h;
    struct psy_battery now;

    battery_copy(b, &now);
    unit = now.info.unit == 1;
    broken = battery_broken(&now);
    b->shown_unit = unit;
    b->shown_broken = broken;
    h = supply_make("PNP0C0A", b->index, b->name, &b->dir, &b->link);
    if (h >= 0) {
        h = sysfs_add_uevent(b->dir, battery_uevent, b, 0);
    }
    for (attr = 0; h >= 0 && attr < BA_COUNT; attr++) {
        if (!broken || !capacity_attr(attr)) {
            h = sysfs_add_attr(b->dir, &battery_attrs[unit][attr], b, attr);
        }
    }
    if (h < 0) {
        if (b->dir > 0) {
            sysfs_remove(b->link);
            sysfs_remove(b->dir);
        }
        b->dir = b->link = 0;
        if (!b->refused) {
            klog(KLOG_WARN, "acpi", "battery: %s: refused: its files: %d", b->name, h);
        }
        b->refused = 1;
        return h;
    }
    battery_send(b, "add");
    return 0;
}

/**
 * Read the battery again, as Linux's acpi_battery_update: its slot's _STA,
 * then _BIX or _BIF on the first reading or when `info` is set, then _BST.
 * Its files are made once it has answered, made again when its unit or
 * its knowledge of its capacities changed, and taken away when it is gone.
 * 0, or -errno with what it had kept.
 */
static int battery_update(struct psy_battery *b, int info)
{
    struct psy_battery now;
    int rc;

    if ((rc = battery_sta(b)) != 0) {
        return rc;
    }
    if (!b->present) {
        supply_unmake(&b->dir, &b->link);
        return 0;
    }
    if ((!b->have_info || info) && (rc = battery_info(b)) != 0) {
        return rc;
    }
    if ((rc = battery_state(b)) != 0) {
        return rc;
    }
    battery_copy(b, &now);
    if (b->dir > 0 &&
        (b->shown_unit != (now.info.unit == 1) || b->shown_broken != battery_broken(&now))) {
        supply_unmake(&b->dir, &b->link);
    }
    return b->dir > 0 ? 0 : battery_make(b);
}

/** Make `a`'s files and send "add". */
static void adapter_make(struct psy_adapter *a)
{
    int attr, h;

    h = supply_make("ACPI0003", a->index, a->name, &a->dir, &a->link);
    if (h >= 0) {
        h = sysfs_add_uevent(a->dir, adapter_uevent, a, 0);
    }
    for (attr = 0; h >= 0 && attr < AA_COUNT; attr++) {
        h = sysfs_add_attr(a->dir, &adapter_attrs[attr], a, attr);
    }
    if (h < 0) {
        if (a->dir > 0) {
            sysfs_remove(a->link);
            sysfs_remove(a->dir);
        }
        a->dir = a->link = 0;
        klog(KLOG_WARN, "acpi", "ac: %s: refused: its files: %d", a->name, h);
    } else {
        (void)sysfs_uevent(a->dir, "add", NULL);
    }
}

/* ---- what sysfs reads ---- */

/**
 * A battery's file. Its figures are read from _BST now when the last
 * reading is older than PSY_CACHE_MS, as Linux reads _BST at each read of
 * a property; the figures kept stand when that fails. Runs in the reader's
 * process, where a method may sleep. -ENODEV for a figure the firmware
 * does not know, and for any but `present` once the battery is gone.
 */
static int32_t battery_show(void *obj, int arg, char *buf, uint32_t cap)
{
    struct psy_battery *b = (struct psy_battery *)obj, now;
    struct psy_text t;

    battery_copy(b, &now);
    if (now.present &&
        (!now.have_state || tick_count() - now.read_at >= MS_TO_TICKS(PSY_CACHE_MS))) {
        (void)battery_state(b);
        battery_copy(b, &now);
    }
    if (!now.present && arg != BA_PRESENT) {
        return -ENODEV;
    }
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    if (battery_value(&now, arg, &t) < 0) {
        return -ENODEV;
    }
    put_char(&t, '\n');
    return (int32_t)t.len;
}

/** A battery's uevent file, from the figures kept, since it must not wait
 * for the firmware; a copy made under their lock. */
static int32_t battery_uevent(void *obj, int arg, char *buf, uint32_t cap)
{
    struct psy_battery now;
    struct psy_text t;

    (void)arg;
    battery_copy((const struct psy_battery *)obj, &now);
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    battery_vars(&now, &t);
    return (int32_t)t.len;
}

/** An adapter's file: `type`, or `online` from _PSR read now, as Linux's
 * get_ac_property reads it, and -ENODEV when that fails. */
static int32_t adapter_show(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct psy_adapter *a = (const struct psy_adapter *)obj;
    struct psy_text t;
    int online;

    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    if (arg == AA_TYPE) {
        put_str(&t, "Mains\n");
        return (int32_t)t.len;
    }
    if (adapter_ask(a, &online) != 0) {
        return -ENODEV;
    }
    put_u32(&t, (uint32_t)online, 0);
    put_char(&t, '\n');
    return (int32_t)t.len;
}

/** An adapter's uevent file, from what _PSR last answered. */
static int32_t adapter_uevent(void *obj, int arg, char *buf, uint32_t cap)
{
    struct psy_text t;

    (void)arg;
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    adapter_vars((const struct psy_adapter *)obj, &t);
    return (int32_t)t.len;
}

/* ---- the events ---- */

/** Read `a`'s _PSR again, and send its "change" when the answer moved. */
static void adapter_refresh(struct psy_adapter *a)
{
    int was = a->online;

    if (adapter_read(a) == 0 && a->online != was && a->dir > 0) {
        adapter_send(a);
    }
}

/** A Notify on the adapter `a`, of any value, as Linux's acpi_ac_notify:
 * read _PSR and send "change". */
static void adapter_notify(struct psy_adapter *a)
{
    (void)adapter_read(a);
    if (a->dir > 0) {
        adapter_send(a);
    }
}

/**
 * A Notify on the battery `b`, of any value, as Linux's acpi_battery_notify:
 * read _BIX or _BIF again for NOTIFY_INFO, read the slot and _BST, and send
 * "change" when the battery was there before and is still. The adapters'
 * _PSR is read first, since firmware may notify the battery alone of a
 * plug, as Linux's ac driver reads it on a battery's event.
 */
static void battery_notify(struct psy_battery *b, uint32_t value)
{
    int had = b->dir > 0, n;

    for (n = 0; n < nadapters; n++) {
        adapter_refresh(&adapters[n]);
    }
    (void)battery_update(b, value == NOTIFY_INFO);
    if (had && b->dir > 0) {
        battery_send(b, "change");
    }
}

/**
 * The refresh of every PSY_REFRESH_MS: each adapter's _PSR, and each
 * battery's slot and _BST, sending "change" for an adapter whose answer
 * moved and for a battery whose status or capacity did since its last
 * uevent, as no Notify may have told. A battery that came, or whose first
 * reading failed, is made here.
 */
static void psy_refresh(void)
{
    struct psy_battery *b;
    int n, had;

    for (n = 0; n < nadapters; n++) {
        adapter_refresh(&adapters[n]);
    }
    for (n = 0; n < nbatteries; n++) {
        b = &batteries[n];
        had = b->dir > 0;
        (void)battery_update(b, 0);
        if (had && b->dir > 0 && battery_moved(b)) {
            battery_send(b, "change");
        }
    }
}

/* ---- the devices ---- */

/** Fill the attributes of the files, which sysfs keeps, and make
 * /sys/class/power_supply, which Linux has whether a supply is there or
 * not, with `o` the way to the firmware. */
static void psy_begin(const struct psy_ops *o)
{
    int u, k;

    ops = o;
    for (u = 0; u < 2; u++) {
        for (k = 0; k < BA_COUNT; k++) {
            battery_attrs[u][k].name = battery_names[u][k];
            battery_attrs[u][k].mode = 0444u | SYSFS_SHOW_FREE;
            battery_attrs[u][k].show = battery_show;
            battery_attrs[u][k].store = NULL;
        }
    }
    for (k = 0; k < AA_COUNT; k++) {
        adapter_attrs[k].name = adapter_names[k];
        adapter_attrs[k].mode = 0444u | SYSFS_SHOW_FREE;
        adapter_attrs[k].show = adapter_show;
        adapter_attrs[k].store = NULL;
    }
    class_dir = dir_at(sysfs_anchor(SYSFS_CLASS, 0), "power_supply");
}

/** Take the adapter `handle`, whose name in the namespace is the four
 * characters at `seg`: read its _PSR and make its files. NULL when
 * PSY_ADAPTERS are taken. */
static struct psy_adapter *psy_add_adapter(void *handle, const char *seg)
{
    struct psy_adapter *a;

    if (nadapters == PSY_ADAPTERS) {
        return NULL;
    }
    a = &adapters[nadapters];
    k_memset(a, 0, sizeof(*a));
    a->handle = handle;
    a->index = nadapters++;
    a->online = -1;
    psy_name(seg, a->name);
    (void)adapter_read(a);
    adapter_make(a);
    return a;
}

/** Take the battery slot `handle`, named as `psy_add_adapter`'s, and read
 * it, trying again PSY_TRIES times in all as Linux's
 * acpi_battery_update_retry; the refresh tries again after that. NULL when
 * PSY_BATTERIES are taken. */
static struct psy_battery *psy_add_battery(void *handle, const char *seg)
{
    struct psy_battery *b;
    int tries;

    if (nbatteries == PSY_BATTERIES) {
        return NULL;
    }
    b = &batteries[nbatteries];
    k_memset(b, 0, sizeof(*b));
    b->handle = handle;
    b->index = nbatteries++;
    psy_name(seg, b->name);
    b->bix = ops->has(handle, "_BIX");
    for (tries = 1; battery_update(b, 0) != 0 && tries < PSY_TRIES; tries++) {
        ops->sleep_ms(PSY_RETRY_MS);
    }
    return b;
}

/** Record what the boot found of `b`, at `path` in the namespace. */
static void battery_record(const struct psy_battery *b, const char *path)
{
    if (!b->present) {
        klog(KLOG_DEBUG, "acpi", "battery: %s: %s: no battery in the slot", b->name, path);
    } else if (b->dir <= 0) {
        klog(KLOG_DEBUG, "acpi", "battery: %s: %s: no reading", b->name, path);
    } else {
        klog(KLOG_DEBUG, "acpi", "battery: %s: %s: %s, %s, design %u, full %u, %s %s", b->name,
             path, b->bix ? "_BIX" : "_BIF", b->info.unit == 1 ? "mAh" : "mWh", b->info.design,
             b->info.full, psy_technology(&b->info), b->info.model);
    }
}

#ifndef RACH2_HOSTTEST

static struct osl_work refresh_work;

/** Give `e` what the object `o` is: an integer, a string's or a buffer's
 * bytes, or neither. */
static void elem_from(const ACPI_OBJECT *o, struct psy_elem *e)
{
    e->kind = PSY_ELEM_NONE;
    e->value = 0;
    e->str = NULL;
    e->len = 0;
    switch (o->Type) {
    case ACPI_TYPE_INTEGER:
        e->kind = PSY_ELEM_INT;
        e->value = o->Integer.Value;
        break;
    case ACPI_TYPE_STRING:
        e->kind = PSY_ELEM_STR;
        e->str = o->String.Pointer;
        e->len = o->String.Length;
        break;
    case ACPI_TYPE_BUFFER:
        e->kind = PSY_ELEM_STR;
        e->str = (const char *)o->Buffer.Pointer;
        e->len = o->Buffer.Length;
        break;
    default:
        break;
    }
}

/** `psy_ops.eval` through ACPICA, in the caller's process. */
static int acpi_eval(void *h, const char *method,
                     int (*take)(void *arg, const struct psy_elem *e, uint32_t n), void *arg)
{
    struct psy_elem e[PSY_ELEMS];
    char name[5];
    ACPI_BUFFER ret;
    ACPI_OBJECT *o;
    uint32_t i, n;
    int rc;

    k_memcpy(name, method, 4);
    name[4] = '\0';
    ret.Length = ACPI_ALLOCATE_BUFFER;
    ret.Pointer = NULL;
    if (ACPI_FAILURE(AcpiEvaluateObject(h, name, NULL, &ret))) {
        return -ENODEV;
    }
    if (ret.Pointer == NULL) {
        return -ENODEV;
    }
    o = (ACPI_OBJECT *)ret.Pointer;
    if (o->Type == ACPI_TYPE_PACKAGE) {
        n = o->Package.Count < PSY_ELEMS ? o->Package.Count : PSY_ELEMS;
        for (i = 0; i < n; i++) {
            elem_from(&o->Package.Elements[i], &e[i]);
        }
    } else {
        n = 1;
        elem_from(o, &e[0]);
    }
    rc = take(arg, e, n);
    AcpiOsFree(ret.Pointer);
    return rc;
}

/** `psy_ops.has` through ACPICA: whether `h` has the child `method`. */
static int acpi_has(void *h, const char *method)
{
    char name[5];
    ACPI_HANDLE child;

    k_memcpy(name, method, 4);
    name[4] = '\0';
    return ACPI_SUCCESS(AcpiGetHandle(h, name, &child));
}

/** `psy_ops.sleep_ms`, ACPICA's sleep, which spins during the boot. */
static void acpi_sleep_ms(uint32_t ms)
{
    AcpiOsSleep(ms);
}

static const struct psy_ops acpi_ops = {acpi_eval, acpi_has, acpi_sleep_ms};

/** The full path of `handle` into `path`, `cap` bytes, and its own four
 * characters into `seg`, five. */
static void node_names(ACPI_HANDLE handle, char *path, ACPI_SIZE cap, char *seg)
{
    ACPI_BUFFER buf;

    buf.Length = cap;
    buf.Pointer = path;
    if (ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME_NO_TRAILING, &buf))) {
        path[0] = '\0';
    }
    buf.Length = 5;
    buf.Pointer = seg;
    if (ACPI_FAILURE(AcpiGetName(handle, ACPI_SINGLE_NAME, &buf))) {
        k_memcpy(seg, "PSY_", 5);
    }
}

/** A Notify on an adapter, on ACPICA's thread. */
static void adapter_notify_cb(ACPI_HANDLE device, UINT32 value, void *context)
{
    struct psy_adapter *a = (struct psy_adapter *)context;

    (void)device;
    klog(KLOG_DEBUG, "acpi", "ac: %s: notify 0x%x", a->name, (unsigned)value);
    adapter_notify(a);
}

/** A Notify on a battery's slot, on ACPICA's thread. */
static void battery_notify_cb(ACPI_HANDLE device, UINT32 value, void *context)
{
    struct psy_battery *b = (struct psy_battery *)context;

    (void)device;
    klog(KLOG_DEBUG, "acpi", "battery: %s: notify 0x%x", b->name, (unsigned)value);
    battery_notify(b, value);
}

/** The refresh, on ACPICA's thread, which queues itself again. */
static void refresh_run(void *context)
{
    (void)context;
    psy_refresh();
    osl_queue_work_at(&refresh_work, tick_count() + MS_TO_TICKS(PSY_REFRESH_MS));
}

/** Take an ACPI0003 that AcpiGetDevices found, and its Notify. */
static ACPI_STATUS adapter_found(ACPI_HANDLE handle, UINT32 depth, void *context, void **ret)
{
    struct psy_adapter *a;
    char path[64], seg[5];

    (void)depth;
    (void)context;
    (void)ret;
    node_names(handle, path, sizeof(path), seg);
    if ((a = psy_add_adapter(handle, seg)) == NULL) {
        return AE_CTRL_TERMINATE;
    }
    if (ACPI_FAILURE(AcpiInstallNotifyHandler(handle, ACPI_ALL_NOTIFY, adapter_notify_cb, a))) {
        klog(KLOG_WARN, "acpi", "ac: %s: %s: refused: its notify handler", a->name, path);
    }
    klog(KLOG_DEBUG, "acpi", "ac: %s: %s: online %d", a->name, path, a->online);
    return AE_OK;
}

/** Take a PNP0C0A that AcpiGetDevices found, and its Notify. */
static ACPI_STATUS battery_found(ACPI_HANDLE handle, UINT32 depth, void *context, void **ret)
{
    struct psy_battery *b;
    char path[64], seg[5];

    (void)depth;
    (void)context;
    (void)ret;
    node_names(handle, path, sizeof(path), seg);
    if ((b = psy_add_battery(handle, seg)) == NULL) {
        return AE_CTRL_TERMINATE;
    }
    if (ACPI_FAILURE(AcpiInstallNotifyHandler(handle, ACPI_ALL_NOTIFY, battery_notify_cb, b))) {
        klog(KLOG_WARN, "acpi", "battery: %s: %s: refused: its notify handler", b->name, path);
    }
    battery_record(b, path);
    return AE_OK;
}

/**
 * The adapters first, so that a battery's status knows whether the
 * system runs on AC, then the batteries; the refresh is queued once either
 * is there.
 */
void acpi_power_supply_start(void)
{
    static char ac_hid[] = "ACPI0003", battery_hid[] = "PNP0C0A";

    psy_begin(&acpi_ops);
    (void)AcpiGetDevices(ac_hid, adapter_found, NULL, NULL);
    (void)AcpiGetDevices(battery_hid, battery_found, NULL, NULL);
    if (nadapters + nbatteries > 0) {
        refresh_work.function = refresh_run;
        refresh_work.context = NULL;
        osl_queue_work_at(&refresh_work, tick_count() + MS_TO_TICKS(PSY_REFRESH_MS));
    }
}

#endif /* RACH2_HOSTTEST */
