/* synthopt.c: the mount options of proc, devpts and devtmpfs. */
#include "synthopt.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/ns.h"

/** Whether the strings `a` and `b` are equal. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/**
 * Give each option of `options`, words with a comma between, to `take`
 * with `to`: its name and its value, NULL for a bare one, until one is
 * refused. An empty word is passed over, as on Linux. 0, what `take`
 * answered, or -ENOMEM.
 */
static int options_each(const char *options,
                        int (*take)(void *to, const char *key, const char *value), void *to)
{
    uint32_t size = options ? (uint32_t)k_strlen(options) + 1u : 0u;
    char *text, *p, *next;
    int rc = 0;

    if (size <= 1) {
        return 0;
    }
    text = kmalloc(size);
    if (!text) {
        return -ENOMEM;
    }
    k_memcpy(text, options, size);
    for (p = text; p && rc == 0; p = next) {
        char *value = NULL;
        char *c;

        for (c = p; *c && *c != ','; c++) {
            if (*c == '=' && !value) {
                *c = '\0';
                value = c + 1;
            }
        }
        next = *c ? c + 1 : NULL;
        *c = '\0';
        rc = *p || value ? take(to, p, value) : 0;
    }
    kfree(text);
    return rc;
}

/** The number `value` writes in `base`, 8 or 10, at most `max`; or -EINVAL,
 * as for no value. */
static int64_t number(const char *value, uint32_t base, uint32_t max)
{
    uint64_t n = 0;

    if (!value || !*value) {
        return -EINVAL;
    }
    for (; *value; value++) {
        uint32_t digit = (uint32_t)(unsigned char)*value - '0';

        if (digit >= base) {
            return -EINVAL;
        }
        n = n * base + digit;
        if (n > max) {
            return -EINVAL;
        }
    }
    return (int64_t)n;
}

/** The kernel's id of the user, or with `group` the group, the caller's
 * user namespace numbers `value`; or -EINVAL. */
static int64_t owner(const char *value, int group)
{
    int64_t id = number(value, 10, 0xfffffffeu);

    if (id >= 0) {
        id = group ? gid_named((uint32_t)id) : uid_named((uint32_t)id);
    }
    return id < 0 ? -EINVAL : id;
}

/* The values of hidepid=, each by its name and by its number. */
static const struct {
    const char *name;
    const char *digit;
    uint32_t value;
} hidepid[] = {{"off", "0", PROC_HIDE_OFF},
               {"noaccess", "1", PROC_HIDE_NOACCESS},
               {"invisible", "2", PROC_HIDE_INVISIBLE},
               {"ptraceable", "4", PROC_HIDE_PTRACEABLE}};

/** Take one option of proc into the view `to`. */
static int proc_take(void *to, const char *key, const char *value)
{
    struct synth_view *v = to;
    uint32_t i;

    if (same(key, "gid")) {
        int64_t gid = owner(value, 1);

        v->hide_gid = (uint32_t)gid;
        return gid < 0 ? -EINVAL : 0;
    }
    if (same(key, "subset") && value && same(value, "pid")) {
        v->only_pids = 1;
        return 0;
    }
    for (i = 0; same(key, "hidepid") && value && i < sizeof(hidepid) / sizeof(hidepid[0]); i++) {
        if (same(value, hidepid[i].name) || same(value, hidepid[i].digit)) {
            v->hidepid = hidepid[i].value;
            return 0;
        }
    }
    return -EINVAL;
}

int proc_options_take(const char *options, struct synth_view *v)
{
    struct synth_view to = *v;
    int rc = options_each(options, proc_take, &to);

    if (rc == 0) {
        *v = to;
    }
    return rc;
}

int proc_option(const char *key, const char *value)
{
    struct synth_view v = {0, 0, 0, 0, 0};

    return proc_take(&v, key, value);
}

void proc_options_emit(const struct synth_view *v, vfs_option_emit emit, void *out)
{
    static const char *const word[] = {"", "hidepid=noaccess", "hidepid=invisible", "",
                                       "hidepid=ptraceable"};

    if (v->hide_gid != 0) {
        emit(out, "gid", gid_seen(v->hide_gid), VFS_OPT_DEC);
    }
    if (v->hidepid != PROC_HIDE_OFF) {
        emit(out, word[v->hidepid], 0, VFS_OPT_WORD);
    }
    if (v->only_pids) {
        emit(out, "subset=pid", 0, VFS_OPT_WORD);
    }
}

/** Take one option of devpts into the options `to`. */
static int devpts_take(void *to, const char *key, const char *value)
{
    struct pts_options *o = to;
    int64_t n = 0;

    if (same(key, "uid")) {
        n = o->uid = owner(value, 0);
    } else if (same(key, "gid")) {
        n = o->gid = owner(value, 1);
    } else if (same(key, "mode")) {
        n = number(value, 8, 0xffffffffu);
        o->mode = (uint16_t)(n & 0777);
    } else if (same(key, "ptmxmode")) {
        n = number(value, 8, 0xffffffffu);
        o->ptmxmode = (uint16_t)(n & 0777);
    } else if (same(key, "max")) {
        n = number(value, 10, PTY_KERNEL_INDEX);
        o->max = (uint32_t)n;
    } else if (!same(key, "newinstance") || value) {
        return -EINVAL;
    }
    return n < 0 ? -EINVAL : 0;
}

int devpts_options_take(const char *options, struct pts_options *o)
{
    struct pts_options to = {-1, -1, 0600, 0, PTY_KERNEL_INDEX};
    int rc = options_each(options, devpts_take, &to);

    if (rc == 0) {
        *o = to;
    }
    return rc;
}

int devpts_option(const char *key, const char *value)
{
    struct pts_options o = {-1, -1, 0, 0, 0};

    return devpts_take(&o, key, value);
}

void devpts_options_emit(const struct pts_options *o, vfs_option_emit emit, void *out)
{
    if (o->uid >= 0) {
        emit(out, "uid", uid_seen((uint32_t)o->uid), VFS_OPT_DEC);
    }
    if (o->gid >= 0) {
        emit(out, "gid", gid_seen((uint32_t)o->gid), VFS_OPT_DEC);
    }
    emit(out, "mode", o->mode, VFS_OPT_OCT3);
    emit(out, "ptmxmode", o->ptmxmode, VFS_OPT_OCT3);
    if (o->max < PTY_KERNEL_INDEX) {
        emit(out, "max", o->max, VFS_OPT_DEC);
    }
}

/** Judge one option of devtmpfs. */
static int devtmpfs_take(void *to, const char *key, const char *value)
{
    (void)to;
    return value && (same(key, "mode") || same(key, "size") || same(key, "nr_inodes")) ? 0
                                                                                       : -EINVAL;
}

int devtmpfs_options_take(const char *options)
{
    return options_each(options, devtmpfs_take, NULL);
}

int devtmpfs_option(const char *key, const char *value)
{
    return devtmpfs_take(NULL, key, value);
}
