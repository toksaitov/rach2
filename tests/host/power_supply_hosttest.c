/*
 * power_supply_hosttest.c: the ACPI batteries and AC adapters,
 * rach2/sys/acpi/power_supply.c, over a model of their methods and of the
 * run-time entries of sysfs.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/bkl_none.c
 * host-deps: tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/spinlock_host.c
 *
 * `power_supply.c` is included whole, under RACH2_HOSTTEST, which leaves out
 * its ACPICA glue. The rows check the decoding of _BIF, _BIX and _BST as
 * Linux's extract_package does it, the status, capacity and level Linux's
 * acpi battery reports, the quirks it finds by the figures, the files and
 * their names in mWh and in mAh, the uevents of a plug, an unplug, a
 * battery taken out and put back and a change of unit, the refresh, the
 * cache of _BST, and that a failed reading never shows as an empty battery.
 */
#include "acpi/power_supply.c"

extern int printf(const char *format, ...);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, size_t n);

static int fails;

#define CHECK(c)                                                               \
    do {                                                                       \
        if (!(c)) {                                                            \
            printf("power_supply_hosttest: line %d: %s\n", (int)__LINE__, #c); \
            fails++;                                                           \
        }                                                                      \
    } while (0)

/* ---- the kernel's calls ---- */

static uint64_t now_tick = 1000;
static int warnings, sleeps;

void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)subsystem;
    (void)format;
    if (level <= KLOG_WARN)
        warnings++;
}

uint64_t tick_count(void)
{
    return now_tick;
}

/** `psy_ops.sleep_ms`: count the pause. */
static void model_sleep(uint32_t ms)
{
    (void)ms;
    sleeps++;
}

/* ---- a model of sysfs's run-time entries ---- */

#define NODES 256

static struct node {
    int used, kind, parent, target;
    char name[SYSFS_NAME_MAX];
    sysfs_show_t show;
    void *obj;
    int arg;
} nodes[NODES];

/* The uevents sent: each one's action, directory name and variables. */
#define EVENTS 64
static struct event {
    char action[8];
    char dir[SYSFS_NAME_MAX];
    char vars[1024];
} events[EVENTS];
static int nevents, in_uevent, misuse;

/** Copy `s` into `out` of `cap` bytes, cut to fit. */
static void copy(char *out, const char *s, size_t cap)
{
    size_t i;

    for (i = 0; i + 1 < cap && s[i] != '\0'; i++)
        out[i] = s[i];
    out[i] = '\0';
}

/** A new entry `name` of `kind` below `parent`: its handle, or -ENOSPC. */
static int node_new(int parent, const char *name, int kind)
{
    int h;

    for (h = 1; h < NODES; h++) {
        if (!nodes[h].used) {
            k_memset(&nodes[h], 0, sizeof(nodes[h]));
            nodes[h].used = 1;
            nodes[h].kind = kind;
            nodes[h].parent = parent;
            copy(nodes[h].name, name, sizeof(nodes[h].name));
            return h;
        }
    }
    return -ENOSPC;
}

/** Whether `h` is a directory, an anchor's or one made. */
static int is_dir(int h)
{
    return h > 0 && h < NODES && nodes[h].used &&
           (nodes[h].kind == SYSFS_NODE_DIR || nodes[h].kind == SYSFS_NODE_ANCHOR);
}

int sysfs_anchor(int node, int key)
{
    char name[16];
    int h;

    name[0] = 'A';
    name[1] = (char)('0' + node / 10);
    name[2] = (char)('0' + node % 10);
    name[3] = (char)('0' + key);
    name[4] = '\0';
    for (h = 1; h < NODES; h++)
        if (nodes[h].used && nodes[h].kind == SYSFS_NODE_ANCHOR && !strcmp(nodes[h].name, name))
            return h;
    return node_new(0, name, SYSFS_NODE_ANCHOR);
}

int sysfs_node_child(int dir, const char *name, int len)
{
    int h;

    for (h = 1; h < NODES; h++)
        if (nodes[h].used && nodes[h].parent == dir && (int)k_strlen(nodes[h].name) == len &&
            memcmp(nodes[h].name, name, (size_t)len) == 0)
            return h;
    return 0;
}

int sysfs_node_kind(int handle)
{
    return handle > 0 && handle < NODES && nodes[handle].used ? nodes[handle].kind : 0;
}

/** Add `name` below the directory `parent`, as sysfs refuses a second
 * entry of one name. */
static int add(int parent, const char *name, int kind)
{
    if (!is_dir(parent))
        return -ENOENT;
    if (sysfs_node_child(parent, name, (int)k_strlen(name)) != 0)
        return -EEXIST;
    return node_new(parent, name, kind);
}

int sysfs_add_dir(int parent, const char *name)
{
    return add(parent, name, SYSFS_NODE_DIR);
}

int sysfs_add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg)
{
    int h = add(parent, attr->name, SYSFS_NODE_ATTR);

    if (h > 0) {
        nodes[h].show = attr->show;
        nodes[h].obj = obj;
        nodes[h].arg = arg;
    }
    return h;
}

int sysfs_add_uevent(int dir, sysfs_show_t show, void *obj, int arg)
{
    struct sysfs_attr a;

    a.name = "uevent";
    a.mode = 0644u;
    a.show = show;
    a.store = NULL;
    return sysfs_add_attr(dir, &a, obj, arg);
}

int sysfs_add_link(int parent, const char *name, int target)
{
    int h;

    if (!is_dir(target))
        return -ENOENT;
    h = add(parent, name, SYSFS_NODE_LINK);
    if (h > 0)
        nodes[h].target = target;
    return h;
}

void sysfs_remove(int handle)
{
    int h;

    if (handle <= 0 || handle >= NODES || !nodes[handle].used ||
        nodes[handle].kind == SYSFS_NODE_ANCHOR)
        return;
    for (h = 1; h < NODES; h++)
        if (nodes[h].used && nodes[h].parent == handle)
            sysfs_remove(h);
    nodes[handle].used = 0;
}

/** Read the uevent file of `dir` into `out`, as sysfs's uevent does. */
static void read_vars(int dir, char *out, uint32_t cap)
{
    int u = sysfs_node_child(dir, "uevent", 6);
    int32_t n;

    out[0] = '\0';
    if (u <= 0)
        return;
    in_uevent = 1;
    n = nodes[u].show(nodes[u].obj, nodes[u].arg, out, cap - 1);
    in_uevent = 0;
    out[n > 0 && (uint32_t)n < cap ? n : 0] = '\0';
}

int32_t sysfs_uevent(int dir, const char *action, const char *env)
{
    (void)env;
    if (!is_dir(dir))
        return -ENOENT;
    if (sysfs_node_kind(sysfs_node_child(dir, "subsystem", 9)) != SYSFS_NODE_LINK)
        misuse++;
    if (nevents < EVENTS) {
        copy(events[nevents].action, action, sizeof(events[nevents].action));
        copy(events[nevents].dir, nodes[dir].name, sizeof(events[nevents].dir));
        read_vars(dir, events[nevents].vars, sizeof(events[nevents].vars));
        nevents++;
    }
    return 0;
}

/** The entry at `path`, names apart by '/', from `dir`, through links. */
static int lookup(int dir, const char *path)
{
    char part[SYSFS_NAME_MAX];
    int h = dir, n;

    while (*path != '\0' && h > 0) {
        for (n = 0; path[n] != '\0' && path[n] != '/'; n++)
            part[n] = path[n];
        part[n] = '\0';
        path += path[n] == '/' ? n + 1 : n;
        if (nodes[h].kind == SYSFS_NODE_LINK)
            h = nodes[h].target;
        h = sysfs_node_child(h, part, n);
    }
    if (h > 0 && nodes[h].kind == SYSFS_NODE_LINK)
        h = nodes[h].target;
    return h;
}

static char text[1024];

/** Read the file at `path` below /sys/class/power_supply into `text`;
 * its show's return. */
static int32_t read_file(const char *path)
{
    int h = lookup(lookup(sysfs_anchor(SYSFS_CLASS, 0), "power_supply"), path);
    int32_t n;

    text[0] = '\0';
    if (h <= 0 || nodes[h].kind != SYSFS_NODE_ATTR)
        return -ENOENT;
    n = nodes[h].show(nodes[h].obj, nodes[h].arg, text, sizeof(text) - 1);
    text[n > 0 ? n : 0] = '\0';
    return n;
}

/** Whether the file at `path` reads as `want`. */
static int reads(const char *path, const char *want)
{
    return read_file(path) > 0 && !strcmp(text, want);
}

/** Whether `path` below /sys/class/power_supply is there. */
static int exists(const char *path)
{
    return lookup(lookup(sysfs_anchor(SYSFS_CLASS, 0), "power_supply"), path) > 0;
}

/** Whether the variables of event `n` hold the line `line`. */
static int has_var(int n, const char *line)
{
    const char *v = events[n].vars;
    size_t len = k_strlen(line);

    while (*v != '\0') {
        if (memcmp(v, line, len) == 0 && v[len] == '\n')
            return 1;
        while (*v != '\0' && *v != '\n')
            v++;
        if (*v == '\n')
            v++;
    }
    return 0;
}

/** Whether variable `key` is in event `n`, whatever its value. */
static int has_key(int n, const char *key)
{
    const char *v = events[n].vars;
    size_t len = k_strlen(key);

    while (*v != '\0') {
        if (memcmp(v, key, len) == 0 && v[len] == '=')
            return 1;
        while (*v != '\0' && *v != '\n')
            v++;
        if (*v == '\n')
            v++;
    }
    return 0;
}

/* ---- a model of the firmware ---- */

struct mdev {
    int has_sta, has_bix;
    uint64_t sta, psr;
    struct psy_elem bix[PSY_ELEMS], bif[13], bst[4];
    uint32_t nbix, nbif, nbst;
    int fail_bix, fail_bif, fail_bst, fail_psr; /* the next N fail */
    unsigned evals_bst, evals_bix, evals_bif, evals_psr;
};

static struct mdev ac, bat;

/** Whether the method fails now: `*count` more times, or always when
 * it is negative. */
static int fails_now(int *count)
{
    if (*count != 0) {
        if (*count > 0)
            (*count)--;
        return 1;
    }
    return 0;
}

/** `psy_ops.eval` over the model, which counts each method's runs and
 * notes a method run while a uevent's text is made. */
static int model_eval(void *h, const char *method,
                      int (*take)(void *arg, const struct psy_elem *e, uint32_t n), void *arg)
{
    struct mdev *d = (struct mdev *)h;
    struct psy_elem one;

    if (in_uevent)
        misuse++;
    one.kind = PSY_ELEM_INT;
    one.str = NULL;
    one.len = 0;
    if (!strcmp(method, "_STA")) {
        one.value = d->sta;
        return d->has_sta ? take(arg, &one, 1) : -ENODEV;
    }
    if (!strcmp(method, "_PSR")) {
        d->evals_psr++;
        one.value = d->psr;
        return fails_now(&d->fail_psr) ? -ENODEV : take(arg, &one, 1);
    }
    if (!strcmp(method, "_BIX")) {
        d->evals_bix++;
        return !d->has_bix || fails_now(&d->fail_bix) ? -ENODEV : take(arg, d->bix, d->nbix);
    }
    if (!strcmp(method, "_BIF")) {
        d->evals_bif++;
        return fails_now(&d->fail_bif) ? -ENODEV : take(arg, d->bif, d->nbif);
    }
    if (!strcmp(method, "_BST")) {
        d->evals_bst++;
        return fails_now(&d->fail_bst) ? -ENODEV : take(arg, d->bst, d->nbst);
    }
    return -ENODEV;
}

/** `psy_ops.has` over the model. */
static int model_has(void *h, const char *method)
{
    struct mdev *d = (struct mdev *)h;

    if (!strcmp(method, "_STA"))
        return d->has_sta;
    if (!strcmp(method, "_BIX"))
        return d->has_bix;
    return 1;
}

static const struct psy_ops model_ops = {model_eval, model_has, model_sleep};

/** An integer element. */
static struct psy_elem int_elem(uint64_t v)
{
    struct psy_elem e;

    e.kind = PSY_ELEM_INT;
    e.value = v;
    e.str = NULL;
    e.len = 0;
    return e;
}

/** A string element. */
static struct psy_elem str_elem(const char *s)
{
    struct psy_elem e;

    e.kind = PSY_ELEM_STR;
    e.value = 0;
    e.str = s;
    e.len = (uint32_t)k_strlen(s);
    return e;
}

/** A _BIX of `unit`, `design`, `full`, `cycles`, and the G50-70's kind of
 * strings, and the _BIF of the same. */
static void set_info(struct mdev *d, uint64_t unit, uint64_t design, uint64_t full, uint64_t cycles)
{
    uint32_t i;

    for (i = 0; i < PSY_ELEMS; i++)
        d->bix[i] = int_elem(1);
    d->nbix = 20;
    d->bix[0] = int_elem(0);
    d->bix[1] = int_elem(unit);
    d->bix[2] = int_elem(design);
    d->bix[3] = int_elem(full);
    d->bix[5] = int_elem(10800);
    d->bix[8] = int_elem(cycles);
    d->bix[16] = str_elem("L13L4A61");
    d->bix[17] = str_elem("1234");
    d->bix[18] = str_elem("LION");
    d->bix[19] = str_elem("SANYO");
    for (i = 0; i < 13; i++)
        d->bif[i] = int_elem(1);
    d->nbif = 13;
    d->bif[0] = int_elem(unit);
    d->bif[1] = int_elem(design);
    d->bif[2] = int_elem(full);
    d->bif[4] = int_elem(10800);
    d->bif[9] = str_elem("L13L4A61");
    d->bif[10] = str_elem("1234");
    d->bif[11] = str_elem("LION");
    d->bif[12] = str_elem("SANYO");
}

/** A _BST of `state`, `rate`, `now` and `volt`. */
static void set_state(struct mdev *d, uint64_t state, uint64_t rate, uint64_t now, uint64_t volt)
{
    d->bst[0] = int_elem(state);
    d->bst[1] = int_elem(rate);
    d->bst[2] = int_elem(now);
    d->bst[3] = int_elem(volt);
    d->nbst = 4;
}

/** Start again: no node, no event, no device, the firmware's adapter
 * online and its battery in its slot, discharging at 10 W from 20 of 25
 * Wh, worn from 41.44 Wh, 342 cycles, 11.1 V. */
static void fresh(void)
{
    k_memset(nodes, 0, sizeof(nodes));
    k_memset(&ac, 0, sizeof(ac));
    k_memset(&bat, 0, sizeof(bat));
    nevents = misuse = warnings = sleeps = 0;
    nadapters = nbatteries = 0;
    class_dir = 0;
    ac.has_sta = 1;
    ac.sta = 0x0F;
    ac.psr = 1;
    bat.has_sta = 1;
    bat.has_bix = 1;
    bat.sta = 0x1F;
    set_info(&bat, 0, 41440, 25000, 342);
    set_state(&bat, BST_DISCHARGING, 10000, 20000, 11100);
    psy_begin(&model_ops);
}

/** The ACPI0003 `AC__` and the PNP0C0A `BAT0`, as the boot takes them. */
static void boot(void)
{
    (void)psy_add_adapter(&ac, "AC__");
    (void)psy_add_battery(&bat, "BAT0");
}

/* ---- the rows ---- */

/** The decoding of the packages, element by element, as Linux's
 * extract_package keeps them. */
static void test_decode(void)
{
    struct psy_elem e[PSY_ELEMS];
    struct psy_info in;
    struct psy_state st;
    char out[PSY_STR];
    uint32_t i;

    fresh();
    set_info(&bat, 1, 4400, 3000, 7);
    CHECK(psy_decode_info(bat.bif, 13, 0, &in) == 0);
    CHECK(in.unit == 1 && in.design == 4400 && in.full == 3000 && in.voltage == 10800);
    CHECK(in.cycles == PSY_UNKNOWN);
    CHECK(!strcmp(in.model, "L13L4A61") && !strcmp(in.serial, "1234") && !strcmp(in.type, "LION") &&
          !strcmp(in.oem, "SANYO"));
    CHECK(psy_decode_info(bat.bix, 20, 1, &in) == 0 && in.cycles == 7 && in.full == 3000);
    in.design = 99;
    CHECK(psy_decode_info(bat.bif, 12, 0, &in) == -EFAULT && in.design == 99);
    CHECK(psy_decode_info(bat.bix, 19, 1, &in) == -EFAULT && in.design == 99);

    /* An element that should be an integer and is not is unknown; one too
     * wide keeps its low 32 bits. */
    bat.bif[1] = str_elem("x");
    bat.bif[2] = int_elem(0x100000BB8ull);
    CHECK(psy_decode_info(bat.bif, 13, 0, &in) == 0 && in.design == PSY_UNKNOWN && in.full == 3000);

    /* A string may be a buffer, ends at a NUL or an unprintable byte and
     * is cut at 63 bytes; an integer gives its bytes from the lowest. */
    e[0] = int_elem(0x41424344);
    elem_str(&e[0], out);
    CHECK(!strcmp(out, "DCBA"));
    e[0].kind = PSY_ELEM_STR;
    e[0].str = "AB\001CD";
    e[0].len = 5;
    elem_str(&e[0], out);
    CHECK(!strcmp(out, "AB"));
    e[0].str = "0123456789012345678901234567890123456789012345678901234567890123456789";
    e[0].len = 70;
    elem_str(&e[0], out);
    CHECK(k_strlen(out) == PSY_STR - 1);
    e[0].kind = PSY_ELEM_NONE;
    elem_str(&e[0], out);
    CHECK(out[0] == '\0');

    /* _BST: an unknown state is none, and a negative rate in mA is made
     * positive, as Linux does; in mW it is not. */
    for (i = 0; i < 4; i++)
        e[i] = int_elem(1);
    e[0] = str_elem("x");
    e[1] = int_elem(0xFC18);
    CHECK(psy_decode_state(e, 4, 1, &st) == 0 && st.state == 0 && st.rate == 1000);
    CHECK(psy_decode_state(e, 4, 0, &st) == 0 && st.rate == 0xFC18);
    e[1] = int_elem(PSY_UNKNOWN);
    CHECK(psy_decode_state(e, 4, 1, &st) == 0 && st.rate == PSY_UNKNOWN);
    CHECK(psy_decode_state(e, 3, 1, &st) == -EFAULT);
}

/** The status, capacity and level Linux's acpi battery reports. */
static void test_rules(void)
{
    struct psy_info i;
    struct psy_state s;

    k_memset(&i, 0, sizeof(i));
    i.design = 40000;
    i.full = 30000;
    s.state = BST_DISCHARGING;
    s.rate = 5000;
    s.now = 15000;
    s.voltage = 11000;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Discharging"));
    s.rate = 0;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));
    CHECK(!strcmp(psy_status(&i, &s, 0), "Discharging"));
    s.state = BST_CHARGING;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Charging"));
    s.now = 30000;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));
    s.rate = 100;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Charging"));
    s.state = 0;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Full"));
    CHECK(!strcmp(psy_capacity_level(&i, &s), "Full"));
    s.now = 29999;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));
    s.state = BST_LIMITING;
    s.now = 30000;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));
    s.state = BST_DISCHARGING | BST_CRITICAL;
    CHECK(!strcmp(psy_capacity_level(&i, &s), "Critical"));
    s.state = BST_DISCHARGING;
    CHECK(!strcmp(psy_capacity_level(&i, &s), "Normal"));

    /* Full by the design when the last full charge says otherwise, never
     * by an unknown design or an empty battery. */
    s.state = 0;
    s.now = 40000;
    i.full = 45000;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Full"));
    i.design = PSY_UNKNOWN;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));
    s.now = 0;
    i.full = 0;
    CHECK(!strcmp(psy_status(&i, &s, 1), "Not charging"));

    /* The capacity is of the last full charge, else of the design, rounded
     * to the nearest; unknown when either is. */
    i.design = 40000;
    i.full = 30000;
    s.now = 15000;
    CHECK(psy_capacity(&i, &s) == 50);
    s.now = 149;
    i.full = 1000;
    CHECK(psy_capacity(&i, &s) == 15);
    s.now = 144;
    CHECK(psy_capacity(&i, &s) == 14);
    i.full = PSY_UNKNOWN;
    s.now = 20000;
    CHECK(psy_capacity(&i, &s) == 50);
    i.design = 0;
    CHECK(psy_capacity(&i, &s) == PSY_UNKNOWN);
    i.full = 30000;
    s.now = PSY_UNKNOWN;
    CHECK(psy_capacity(&i, &s) == PSY_UNKNOWN);
    s.now = 4000000000u;
    i.full = 4000000000u;
    CHECK(psy_capacity(&i, &s) == 100);

    k_memcpy(i.type, "lion", 5);
    CHECK(!strcmp(psy_technology(&i), "Li-ion"));
    k_memcpy(i.type, "Li-ion 4", 9);
    CHECK(!strcmp(psy_technology(&i), "Li-ion"));
    k_memcpy(i.type, "LIP", 4);
    CHECK(!strcmp(psy_technology(&i), "Li-poly"));
    k_memcpy(i.type, "NIMH", 5);
    CHECK(!strcmp(psy_technology(&i), "NiMH"));
    k_memcpy(i.type, "LIONS", 6);
    CHECK(!strcmp(psy_technology(&i), "Unknown"));
}

/** The names Linux's acpi_device_bid gives, and the figures' text. */
static void test_names(void)
{
    struct psy_text t;
    char name[8], buf[32];

    psy_name("AC__", name);
    CHECK(!strcmp(name, "AC"));
    psy_name("BAT_", name);
    CHECK(!strcmp(name, "BAT"));
    psy_name("A___", name);
    CHECK(!strcmp(name, "A_"));
    psy_name("ADP1", name);
    CHECK(!strcmp(name, "ADP1"));
    t.buf = buf;
    t.cap = sizeof(buf);
    t.len = 0;
    put_u32(&t, 0, 1);
    put_char(&t, ' ');
    put_u32(&t, 41440, 1);
    put_char(&t, ' ');
    put_u32(&t, 4294967294u, 1);
    put_char(&t, ' ');
    put_u32(&t, 7, 0);
    put_char(&t, '\0');
    CHECK(!strcmp(buf, "0 41440000 4294967294000 7"));
    t.cap = 4;
    t.len = 0;
    put_str(&t, "abcdef");
    CHECK(t.len == 6 && memcmp(buf, "abcd", 4) == 0);
}

/** The boot: the adapter and the battery in mWh, and their directories
 * and links, as Linux's sysfs has them. */
static void test_boot(void)
{
    int devs, h;

    fresh();
    boot();
    CHECK(nadapters == 1 && nbatteries == 1 && misuse == 0 && warnings == 0);
    devs = lookup(sysfs_anchor(SYSFS_DEVICES, 0), "LNXSYSTM:00/LNXSYBUS:00");
    CHECK(lookup(devs, "ACPI0003:00/power_supply/AC/online") > 0);
    CHECK(lookup(devs, "PNP0C0A:00/power_supply/BAT0/energy_now") > 0);
    h = lookup(devs, "PNP0C0A:00/power_supply/BAT0/subsystem");
    CHECK(h == lookup(sysfs_anchor(SYSFS_CLASS, 0), "power_supply"));
    h = lookup(devs, "PNP0C0A:00/power_supply/BAT0/device");
    CHECK(h == lookup(devs, "PNP0C0A:00"));
    CHECK(lookup(sysfs_anchor(SYSFS_CLASS, 0), "power_supply/BAT0") ==
          lookup(devs, "PNP0C0A:00/power_supply/BAT0"));
}

/** The files of the boot's adapter and battery, in Linux's units. */
static void test_files(void)
{
    fresh();
    boot();
    CHECK(reads("AC/online", "1\n") && reads("AC/type", "Mains\n"));
    CHECK(reads("BAT0/type", "Battery\n") && reads("BAT0/present", "1\n"));
    CHECK(reads("BAT0/status", "Discharging\n"));
    CHECK(reads("BAT0/technology", "Li-ion\n") && reads("BAT0/cycle_count", "342\n"));
    CHECK(reads("BAT0/voltage_min_design", "10800000\n") &&
          reads("BAT0/voltage_now", "11100000\n"));
    CHECK(reads("BAT0/power_now", "10000000\n"));
    CHECK(reads("BAT0/energy_full_design", "41440000\n") &&
          reads("BAT0/energy_full", "25000000\n") && reads("BAT0/energy_now", "20000000\n"));
    CHECK(reads("BAT0/capacity", "80\n") && reads("BAT0/capacity_level", "Normal\n"));
    CHECK(reads("BAT0/model_name", "L13L4A61\n") && reads("BAT0/manufacturer", "SANYO\n") &&
          reads("BAT0/serial_number", "1234\n"));
    CHECK(!exists("BAT0/charge_now") && !exists("BAT0/current_now"));
    CHECK(bat.evals_bix == 1 && bat.evals_bif == 0);
}

/** The boot's "add" uevents, with the variables upower reads. */
static void test_add(void)
{
    fresh();
    boot();
    CHECK(nevents == 2);
    CHECK(!strcmp(events[0].action, "add") && !strcmp(events[0].dir, "AC"));
    CHECK(has_var(0, "POWER_SUPPLY_NAME=AC") && has_var(0, "POWER_SUPPLY_TYPE=Mains") &&
          has_var(0, "POWER_SUPPLY_ONLINE=1"));
    CHECK(!strcmp(events[1].action, "add") && !strcmp(events[1].dir, "BAT0"));
    CHECK(has_var(1, "POWER_SUPPLY_NAME=BAT0") && has_var(1, "POWER_SUPPLY_TYPE=Battery") &&
          has_var(1, "POWER_SUPPLY_STATUS=Discharging") && has_var(1, "POWER_SUPPLY_PRESENT=1") &&
          has_var(1, "POWER_SUPPLY_ENERGY_FULL_DESIGN=41440000") &&
          has_var(1, "POWER_SUPPLY_ENERGY_FULL=25000000") &&
          has_var(1, "POWER_SUPPLY_ENERGY_NOW=20000000") &&
          has_var(1, "POWER_SUPPLY_POWER_NOW=10000000") && has_var(1, "POWER_SUPPLY_CAPACITY=80") &&
          has_var(1, "POWER_SUPPLY_CYCLE_COUNT=342") &&
          has_var(1, "POWER_SUPPLY_MODEL_NAME=L13L4A61") &&
          has_var(1, "POWER_SUPPLY_MANUFACTURER=SANYO"));
}

/** A battery of _BIF alone, in mAh: the charge's names, no cycle count, a
 * negative rate made positive. */
static void test_charge(void)
{
    fresh();
    bat.has_bix = 0;
    set_info(&bat, 1, 4400, 3000, 0);
    set_state(&bat, BST_DISCHARGING, 0xFC18, 1500, 11100);
    boot();
    CHECK(bat.evals_bix == 0 && bat.evals_bif == 1);
    CHECK(reads("BAT0/charge_full_design", "4400000\n") && reads("BAT0/charge_full", "3000000\n") &&
          reads("BAT0/charge_now", "1500000\n"));
    CHECK(reads("BAT0/current_now", "1000000\n") && reads("BAT0/capacity", "50\n"));
    CHECK(!exists("BAT0/energy_now") && !exists("BAT0/power_now"));
    CHECK(read_file("BAT0/cycle_count") == -ENODEV);
    CHECK(has_var(1, "POWER_SUPPLY_CHARGE_NOW=1500000") && !has_key(1, "POWER_SUPPLY_CYCLE_COUNT"));

    /* A _BIX that fails falls back to _BIF, as Linux's does. */
    fresh();
    bat.fail_bix = -1;
    boot();
    CHECK(bat.evals_bix == 1 && bat.evals_bif == 1 && reads("BAT0/capacity", "80\n"));
}

/** Figures the firmware does not know are left out, never shown as 0. */
static void test_unknown(void)
{
    fresh();
    set_state(&bat, BST_DISCHARGING, PSY_UNKNOWN, PSY_UNKNOWN, PSY_UNKNOWN);
    boot();
    CHECK(read_file("BAT0/energy_now") == -ENODEV && read_file("BAT0/capacity") == -ENODEV);
    CHECK(read_file("BAT0/power_now") == -ENODEV && read_file("BAT0/voltage_now") == -ENODEV);
    CHECK(reads("BAT0/status", "Discharging\n") && reads("BAT0/energy_full", "25000000\n"));
    CHECK(!has_key(1, "POWER_SUPPLY_CAPACITY") && !has_key(1, "POWER_SUPPLY_ENERGY_NOW") &&
          !has_key(1, "POWER_SUPPLY_POWER_NOW") &&
          has_var(1, "POWER_SUPPLY_CAPACITY_LEVEL=Normal"));

    /* Neither the full charge nor the design known: no capacities at all,
     * as Linux's full_cap_broken properties. */
    fresh();
    set_info(&bat, 0, PSY_UNKNOWN, 0, 1);
    boot();
    CHECK(!exists("BAT0/energy_full") && !exists("BAT0/energy_full_design") &&
          !exists("BAT0/capacity") && !exists("BAT0/capacity_level"));
    CHECK(reads("BAT0/energy_now", "20000000\n"));
    CHECK(!has_key(1, "POWER_SUPPLY_CAPACITY_LEVEL") && !has_key(1, "POWER_SUPPLY_ENERGY_FULL"));
}

/** A failed reading never shows as an empty battery: the first is tried
 * PSY_TRIES times and leaves no files, the refresh makes them later, and
 * one that fails after keeps the figures read before. */
static void test_failures(void)
{
    fresh();
    bat.fail_bst = -1;
    boot();
    CHECK(bat.evals_bst == PSY_TRIES && sleeps == PSY_TRIES - 1);
    CHECK(!exists("BAT0") && exists("AC") && nevents == 1);
    bat.fail_bst = 0;
    psy_refresh();
    CHECK(exists("BAT0") && reads("BAT0/capacity", "80\n"));
    CHECK(nevents == 2 && !strcmp(events[1].action, "add"));

    set_state(&bat, BST_DISCHARGING, 10000, 0, 11100);
    bat.fail_bst = -1;
    now_tick += 1000;
    CHECK(reads("BAT0/capacity", "80\n") && reads("BAT0/energy_now", "20000000\n"));
    battery_notify(&batteries[0], 0x80);
    CHECK(reads("BAT0/capacity", "80\n") && has_var(nevents - 1, "POWER_SUPPLY_CAPACITY=80"));
    bat.fail_bst = 0;
    now_tick += 1000;
    CHECK(reads("BAT0/capacity", "0\n"));

    /* An adapter whose _PSR fails reads -ENODEV and says nothing of its
     * state in its uevent, and the batteries take the system as on AC. */
    fresh();
    ac.fail_psr = -1;
    boot();
    CHECK(read_file("AC/online") == -ENODEV && !has_key(0, "POWER_SUPPLY_ONLINE"));
    CHECK(psy_supplied() == 1 && misuse == 0);
}

/** A plug and an unplug: the adapter's Notify gives its "change"; the
 * battery's gives its own and the adapter's when firmware notifies the
 * battery alone. */
static void test_plug(void)
{
    int before;

    fresh();
    boot();
    ac.psr = 0;
    before = nevents;
    adapter_notify(&adapters[0]);
    CHECK(nevents == before + 1 && !strcmp(events[before].action, "change") &&
          !strcmp(events[before].dir, "AC") && has_var(before, "POWER_SUPPLY_ONLINE=0"));
    CHECK(reads("AC/online", "0\n"));

    /* The battery notified alone: the adapter's change comes first, then
     * the battery's, whose status the new state of AC decides. */
    ac.psr = 1;
    set_state(&bat, BST_DISCHARGING, 0, 20000, 11100);
    before = nevents;
    battery_notify(&batteries[0], 0x80);
    CHECK(nevents == before + 2);
    CHECK(!strcmp(events[before].dir, "AC") && has_var(before, "POWER_SUPPLY_ONLINE=1"));
    CHECK(!strcmp(events[before + 1].action, "change") && !strcmp(events[before + 1].dir, "BAT0") &&
          has_var(before + 1, "POWER_SUPPLY_STATUS=Not charging"));
    set_state(&bat, BST_CHARGING, 20000, 21000, 12000);
    before = nevents;
    battery_notify(&batteries[0], 0x80);
    CHECK(nevents == before + 1 && has_var(before, "POWER_SUPPLY_STATUS=Charging") &&
          has_var(before, "POWER_SUPPLY_CAPACITY=84"));
    CHECK(misuse == 0);
}

/** The battery taken out and put back, and a change of unit on 0x81. */
static void test_slot(void)
{
    int before;

    fresh();
    boot();
    bat.sta = 0x0F;
    before = nevents;
    battery_notify(&batteries[0], 0x81);
    CHECK(nevents == before + 1 && !strcmp(events[before].action, "remove") &&
          has_var(before, "POWER_SUPPLY_NAME=BAT0"));
    CHECK(!exists("BAT0") && batteries[0].dir == 0);
    bat.sta = 0x1F;
    before = nevents;
    battery_notify(&batteries[0], 0x81);
    CHECK(nevents == before + 1 && !strcmp(events[before].action, "add") && exists("BAT0"));
    CHECK(bat.evals_bix == 2);

    /* The firmware turns to mAh: the files are made again in its names, and
     * the Notify's "change" follows, as Linux's re-made battery sends it. */
    set_info(&bat, 1, 4400, 3000, 342);
    set_state(&bat, BST_DISCHARGING, 1000, 1500, 11100);
    before = nevents;
    battery_notify(&batteries[0], 0x81);
    CHECK(nevents == before + 3 && !strcmp(events[before].action, "remove") &&
          !strcmp(events[before + 1].action, "add") &&
          !strcmp(events[before + 2].action, "change"));
    CHECK(exists("BAT0/charge_now") && !exists("BAT0/energy_now"));
    CHECK(reads("BAT0/charge_now", "1500000\n"));

    /* A 0x80 does not read _BIX again. */
    before = (int)bat.evals_bix;
    battery_notify(&batteries[0], 0x80);
    CHECK((int)bat.evals_bix == before);

    /* A slot with no _STA has no battery, as Linux takes it. */
    fresh();
    bat.has_sta = 0;
    boot();
    CHECK(!exists("BAT0") && batteries[0].present == 0 && bat.evals_bst == 0);
}

/** The quirks Linux finds by the figures. */
static void test_quirks(void)
{
    /* Percentages: a full charge of 100 and no rate. */
    fresh();
    set_info(&bat, 0, 40000, 100, 1);
    set_state(&bat, BST_DISCHARGING, PSY_UNKNOWN, 55, 11100);
    boot();
    CHECK(reads("BAT0/energy_full", "40000000\n") && reads("BAT0/energy_now", "22000000\n"));
    CHECK(reads("BAT0/capacity", "55\n"));
    set_state(&bat, BST_DISCHARGING, PSY_UNKNOWN, 50, 11100);
    now_tick += 1000;
    CHECK(reads("BAT0/capacity", "50\n") && reads("BAT0/energy_now", "20000000\n"));

    /* A worn battery that reads more than its full charge. */
    fresh();
    set_info(&bat, 0, 40000, 20000, 1);
    set_state(&bat, BST_CHARGING, 1000, 21000, 11100);
    boot();
    CHECK(reads("BAT0/energy_now", "20000000\n") && reads("BAT0/capacity", "100\n"));
}

/** The refresh sends "change" for what moved without a Notify, and
 * nothing when nothing did; a read within PSY_CACHE_MS takes the figures
 * kept. */
static void test_refresh(void)
{
    int before;
    unsigned bst;

    fresh();
    boot();
    before = nevents;
    psy_refresh();
    CHECK(nevents == before);
    set_state(&bat, BST_DISCHARGING, 10000, 19000, 11000);
    psy_refresh();
    CHECK(nevents == before + 1 && !strcmp(events[before].dir, "BAT0") &&
          has_var(before, "POWER_SUPPLY_CAPACITY=76"));
    set_state(&bat, BST_DISCHARGING, 10000, 18900, 11000);
    psy_refresh();
    CHECK(nevents == before + 1);
    ac.psr = 0;
    psy_refresh();
    CHECK(nevents == before + 2 && !strcmp(events[before + 1].dir, "AC"));

    bst = bat.evals_bst;
    CHECK(reads("BAT0/energy_now", "18900000\n"));
    CHECK(reads("BAT0/capacity", "76\n") && bat.evals_bst == bst);
    now_tick += MS_TO_TICKS(PSY_CACHE_MS);
    CHECK(reads("BAT0/capacity", "76\n") && bat.evals_bst == bst + 1);
    CHECK(misuse == 0);
}

/** A second battery, and devices past the tables. */
static void test_many(void)
{
    static struct mdev more[PSY_BATTERIES];
    int n;

    fresh();
    boot();
    for (n = 0; n < PSY_BATTERIES; n++) {
        more[n] = bat;
        if (n < PSY_BATTERIES - 1)
            CHECK(psy_add_battery(&more[n], "BAT1") != NULL);
        else
            CHECK(psy_add_battery(&more[n], "BAT1") == NULL);
    }
    CHECK(exists("BAT1") && batteries[1].dir > 0 && batteries[2].dir == 0);
    CHECK(lookup(lookup(sysfs_anchor(SYSFS_DEVICES, 0), "LNXSYSTM:00/LNXSYBUS:00"),
                 "PNP0C0A:01/power_supply/BAT1") > 0);
    CHECK(warnings == 2 && sleeps == 2 * (PSY_TRIES - 1));
    psy_refresh();
    CHECK(warnings == 2);
    battery_record(&batteries[0], "\\_SB_.BAT0");
    battery_record(&batteries[2], "\\_SB_.BAT1");
    CHECK(warnings == 2);
}

int main(void)
{
    test_decode();
    test_rules();
    test_names();
    test_boot();
    test_files();
    test_add();
    test_charge();
    test_unknown();
    test_failures();
    test_plug();
    test_slot();
    test_quirks();
    test_refresh();
    test_many();
    printf("power_supply_hosttest: %s\n", fails ? "FAIL" : "ok");
    return fails ? 1 : 0;
}
