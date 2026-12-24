/*
 * mountapi.c: the system calls that make a mount in steps: fsopen, fsconfig,
 * fsmount and fspick, which make or change a file system through a context
 * behind a descriptor, open_tree and move_mount, which hold mounts outside
 * the tree and put them in it, and mount_setattr.
 *
 * The calls, their flags and the order of their checks are those of Linux
 * 6.12's fs/fsopen.c and fs/namespace.c. The mounts themselves are vfs.c's:
 * a file system that has no mount yet is a base no namespace sees
 * (`vfs_fs_make`), and a mount or a tree that has no place is in a mount
 * namespace of its own, which its descriptor holds (`mntns_detached`).
 *
 * The calls run without the big lock. A context has a lock of its own, and
 * what is mounted where changes under the locks of vfs.c, which takes the big
 * lock for a type that is made, changed or ended under it.
 */

#include "vfs.h"
#include "../io/anon.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/smp.h"
#include "../syscall.h"
#include "fd.h"
#include "file.h"
#include "krffs.h"
#include "pathbuf.h"
#include "sleeplock.h"
#include "walkseq.h"
#include "../syscall_internal.h"

/* The *at flags the calls share. */
#define AT_SYMLINK_NOFOLLOW 0x100u
#define AT_NO_AUTOMOUNT     0x800u
#define AT_EMPTY_PATH       0x1000u
#define AT_RECURSIVE        0x8000u

#define O_CLOEXEC_FLAG 02000000

/* fsconfig(2)'s commands. */
#define FSCONFIG_SET_FLAG        0u
#define FSCONFIG_SET_STRING      1u
#define FSCONFIG_SET_BINARY      2u
#define FSCONFIG_SET_PATH        3u
#define FSCONFIG_SET_PATH_EMPTY  4u
#define FSCONFIG_SET_FD          5u
#define FSCONFIG_CMD_CREATE      6u
#define FSCONFIG_CMD_RECONFIGURE 7u
#define FSCONFIG_CMD_CREATE_EXCL 8u

#define CONFIG_AT_FDCWD   (-100)
#define CONFIG_BINARY_MAX (1024 * 1024)

/* fspick(2)'s flags. */
#define FSPICK_CLOEXEC          1u
#define FSPICK_SYMLINK_NOFOLLOW 2u
#define FSPICK_NO_AUTOMOUNT     4u
#define FSPICK_EMPTY_PATH       8u

/* open_tree(2)'s flags beside the AT_ ones, and move_mount(2)'s. */
#define OPEN_TREE_CLONE         1u
#define MOVE_MOUNT_F_SYMLINKS   0x01u
#define MOVE_MOUNT_F_AUTOMOUNTS 0x02u
#define MOVE_MOUNT_F_EMPTY_PATH 0x04u
#define MOVE_MOUNT_T_SYMLINKS   0x10u
#define MOVE_MOUNT_T_AUTOMOUNTS 0x20u
#define MOVE_MOUNT_T_EMPTY_PATH 0x40u
#define MOVE_MOUNT_KNOWN        0x77u

/* The attributes of a mount that fsmount(2) and mount_setattr(2) take. */
#define ATTR_RDONLY      0x1u
#define ATTR_NOSUID      0x2u
#define ATTR_NODEV       0x4u
#define ATTR_NOEXEC      0x8u
#define ATTR_ATIME       0x70u /* the field of the three below */
#define ATTR_RELATIME    0x00u
#define ATTR_NOATIME     0x10u
#define ATTR_STRICTATIME 0x20u
#define ATTR_NODIRATIME  0x80u
#define ATTR_NOSYMFOLLOW 0x200000u
#define ATTR_KNOWN                                                                         \
    (ATTR_RDONLY | ATTR_NOSUID | ATTR_NODEV | ATTR_NOEXEC | ATTR_ATIME | ATTR_NODIRATIME | \
     ATTR_NOSYMFOLLOW)

/* The flag that keeps the access time as it was last read (VFS_MS_RELATIME
 * or VFS_MS_NOATIME), one of which a mount has unless it is strictatime. */
#define ATIME_FLAGS (VFS_MS_RELATIME | VFS_MS_NOATIME)

/* mount_setattr(2)'s structure, the same in both ABIs. */
struct mount_attr {
    uint64_t attr_set;
    uint64_t attr_clr;
    uint64_t propagation;
    uint64_t userns_fd; /* for an idmapped mount, which is refused */
};

/* The longest key or value of fsconfig(2), its NUL among them, and the
 * longest text the options of one file system make. */
#define CONFIG_TEXT_MAX    256u
#define CONFIG_OPTIONS_MAX 4096u
#define CONFIG_LOG_MAX     320u

/* What a context waits for. */
enum fs_phase {
    FS_CREATE_PARAMS, /* options, or the order to make the file system */
    FS_AWAITING_MOUNT,
    FS_AWAITING_RECONF, /* made and mounted, or picked: options again */
    FS_RECONF_PARAMS,   /* options, or the order to change it */
    FS_FAILED           /* nothing: its making or its change failed */
};

/* What fsopen(2) and fspick(2) give a descriptor of, Linux's struct
 * fs_context. The text of the options is built as mount(2) takes it, and a
 * change starts from none. */
struct fs_context {
    struct anon_obj anon;
    struct sleep_lock lock; /* held by the call that works on it */
    enum fs_phase phase;
    struct vfs_mount *base; /* the file system, held, or NULL */
    int picked;             /* `base` came from `vfs_fs_pick` */
    uint32_t flags;         /* the VFS_MS_ flags of the file system given, */
    uint32_t mask;          /* and which were */
    char type[32];
    char *source; /* NULL until given */
    char *options;
    char log[CONFIG_LOG_MAX]; /* the message a read takes, or "" */
};

static struct sleep_lock_record context_lock_record = SLEEP_LOCK_RECORD("fs context");

/** Whether the texts `a` and `b` are the same. */
static int text_is(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Append `s` to the text `out` of `cap` bytes, cut to fit. */
static void text_add(char *out, const char *s, uint32_t cap)
{
    uint32_t n = (uint32_t)k_strlen(out);

    k_strncpy(out + n, s, cap - n);
}

/** Leave the message "e TYPE: WHAT 'KEY'" for a read of the context, in
 * place of an unread one, and return -EINVAL. */
static int context_refuse(struct fs_context *fc, const char *what, const char *key)
{
    k_strncpy(fc->log, "e ", sizeof(fc->log));
    text_add(fc->log, fc->type, sizeof(fc->log));
    text_add(fc->log, ": ", sizeof(fc->log));
    text_add(fc->log, what, sizeof(fc->log));
    text_add(fc->log, " '", sizeof(fc->log));
    text_add(fc->log, key, sizeof(fc->log));
    text_add(fc->log, "'\n", sizeof(fc->log));
    return -EINVAL;
}

/** A read of a context takes its message, whole: -ENODATA for none,
 * -EMSGSIZE for a buffer it does not fit, and -EINTR for a caller killed while
 * another call works on the context. */
static int32_t context_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct fs_context *fc = e->priv;
    uint32_t n;
    int32_t rc = sleep_lock_take_killable(&fc->lock);

    if (rc != 0) {
        return rc;
    }
    n = (uint32_t)k_strlen(fc->log);
    rc = n == 0 ? -ENODATA : n > count ? -EMSGSIZE : (int32_t)n;
    if (rc > 0) {
        if (copy_to_user(buf, fc->log, n) != 0) {
            rc = -EFAULT;
        }
        fc->log[0] = '\0';
    }
    sleep_lock_give(&fc->lock);
    return rc;
}

/** Free the context `fc` with its file system, which an unmounted one
 * goes with. */
static void context_free(struct fs_context *fc)
{
    if (fc->base) {
        vfs_fs_put(fc->base, fc->picked);
    }
    kfree(fc->source);
    kfree(fc->options);
    kfree(fc);
}

/** The last close of a context's descriptor. */
static void context_close(fd_entry_t *e)
{
    context_free(e->priv);
    e->priv = NULL;
}

static const struct file_ops context_ops = {context_read,  NULL, NULL, NULL,
                                            context_close, NULL, NULL, FILE_OPS_UNLOCKED};

/** A context of the type `type`, waiting in `phase`; NULL when the heap has
 * no room. */
static struct fs_context *context_new(const char *type, enum fs_phase phase)
{
    struct fs_context *fc = kzalloc(sizeof(*fc));

    if (!fc) {
        return NULL;
    }
    fc->options = kzalloc(CONFIG_OPTIONS_MAX);
    if (!fc->options) {
        kfree(fc);
        return NULL;
    }
    fc->anon.name = "[fscontext]";
    fc->phase = phase;
    k_strncpy(fc->type, type, sizeof(fc->type));
    sleep_lock_init(&fc->lock, &context_lock_record, 0);
    return fc;
}

/** Give the caller a descriptor of `fc`, which is freed on an error. */
static long context_install(struct fs_context *fc, int cloexec)
{
    int fd = fd_alloc(current_proc->fds);
    fd_entry_t *e;

    if (fd < 0) {
        context_free(fc);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = &context_ops;
    e->priv = fc;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE | (cloexec ? FD_FLAG_CLOEXEC : 0u);
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Take the context of the caller's descriptor `fd` for one call, into
 * `*fc`, locked, with the description held in `held` for `context_give`. 0,
 * -EBADF, -EINVAL for a descriptor of something else, or -EINTR for a caller
 * killed while another call works on it. */
static int context_take(int fd, fd_entry_t *held, struct fs_context **fc)
{
    int rc;

    if (fd_peek_hold(current_proc, fd, held) != 0) {
        return -EBADF;
    }
    if (held->type != FD_TYPE_ANON || held->ops != &context_ops) {
        fd_peek_drop(held);
        return -EINVAL;
    }
    *fc = held->priv;
    rc = sleep_lock_take_killable(&(*fc)->lock);
    if (rc != 0) {
        fd_peek_drop(held);
    }
    return rc;
}

/** Give back what `context_take` took. */
static void context_give(struct fs_context *fc, fd_entry_t *held)
{
    sleep_lock_give(&fc->lock);
    fd_peek_drop(held);
}

/** Have the context forget the options and flags it was given, for the
 * next change, and wait in `phase`. */
static void context_clean(struct fs_context *fc, enum fs_phase phase)
{
    fc->options[0] = '\0';
    fc->flags = 0;
    fc->mask = 0;
    fc->phase = phase;
}

/**
 * fsopen(2) takes the name of a file system type and FSOPEN_CLOEXEC or 0,
 * and returns a descriptor of a context to make one in. -EPERM for a caller
 * that may not mount, -EINVAL for another flag, -EFAULT, or -ENODEV for no
 * such type.
 */
static long sys_fsopen(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 1);
    int (*option)(const char *key, const char *value);
    struct fs_context *fc;
    char type[sizeof(fc->type)];
    int rc;

    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if (flags & ~1u) {
        return -EINVAL;
    }
    rc = strncpy_from_user(type, (const char __user *)SC_ARG(params, 0), sizeof(type));
    if (rc < 0) {
        return rc == -ENAMETOOLONG ? -ENODEV : rc;
    }
    rc = vfs_type_options(type, &option);
    if (rc != 0) {
        return rc;
    }
    fc = context_new(type, FS_CREATE_PARAMS);
    return fc ? context_install(fc, flags != 0) : -ENOMEM;
}

/** Whether the arguments of fsconfig(2) are those `cmd` takes: 0, -EINVAL,
 * or -EOPNOTSUPP for a command there is not. */
static int config_args(uint32_t cmd, int key, int value, int aux)
{
    switch (cmd) {
    case FSCONFIG_SET_FLAG:
        return key && !value && aux == 0 ? 0 : -EINVAL;
    case FSCONFIG_SET_STRING:
        return key && value && aux == 0 ? 0 : -EINVAL;
    case FSCONFIG_SET_BINARY:
        return key && value && aux > 0 && aux <= CONFIG_BINARY_MAX ? 0 : -EINVAL;
    case FSCONFIG_SET_PATH:
    case FSCONFIG_SET_PATH_EMPTY:
        return key && value && (aux == CONFIG_AT_FDCWD || aux >= 0) ? 0 : -EINVAL;
    case FSCONFIG_SET_FD:
        return key && !value && aux >= 0 ? 0 : -EINVAL;
    case FSCONFIG_CMD_CREATE:
    case FSCONFIG_CMD_CREATE_EXCL:
    case FSCONFIG_CMD_RECONFIGURE:
        return !key && !value && aux == 0 ? 0 : -EINVAL;
    default:
        return -EOPNOTSUPP;
    }
}

/** Take the option `key` as a flag every file system has: 1, or 0 for one
 * that is none of those. lazytime and mand, which change nothing here, are
 * taken as they are on Linux. */
static int config_flag(struct fs_context *fc, const char *key)
{
    static const struct {
        const char *name;
        uint32_t set, clear;
    } flags[] = {{"ro", VFS_MS_RDONLY, 0},
                 {"rw", 0, VFS_MS_RDONLY},
                 {"sync", VFS_MS_SYNCHRONOUS, 0},
                 {"async", 0, VFS_MS_SYNCHRONOUS},
                 {"dirsync", VFS_MS_DIRSYNC, 0},
                 {"lazytime", 0, 0},
                 {"nolazytime", 0, 0},
                 {"mand", 0, 0},
                 {"nomand", 0, 0}};
    uint32_t i;

    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (text_is(flags[i].name, key)) {
            fc->flags = (fc->flags & ~flags[i].clear) | flags[i].set;
            fc->mask |= flags[i].set | flags[i].clear;
            return 1;
        }
    }
    return 0;
}

/** Add the option `key`, with `value` or NULL for a bare one, to the text of
 * the context's options. 0 or -EINVAL for one it cannot hold. */
static int config_add(struct fs_context *fc, const char *key, const char *value)
{
    uint32_t n = (uint32_t)k_strlen(fc->options);
    uint32_t more = (uint32_t)k_strlen(key) + (value ? (uint32_t)k_strlen(value) + 1u : 0u) + 1u;
    const char *c;

    for (c = value; c && *c; c++) {
        if (*c == ',') {
            return context_refuse(fc, "Option contained comma", key);
        }
    }
    if (n + more >= CONFIG_OPTIONS_MAX) {
        return context_refuse(fc, "Too many options at", key);
    }
    if (n) {
        text_add(fc->options, ",", CONFIG_OPTIONS_MAX);
    }
    text_add(fc->options, key, CONFIG_OPTIONS_MAX);
    if (value) {
        text_add(fc->options, "=", CONFIG_OPTIONS_MAX);
        text_add(fc->options, value, CONFIG_OPTIONS_MAX);
    }
    return 0;
}

/** Give the context its source: 0, -ENOMEM, or -EINVAL for a second one. */
static int config_source(struct fs_context *fc, const char *value)
{
    uint32_t n;

    if (fc->source || !value) {
        return context_refuse(fc, "Bad value for", "source");
    }
    n = (uint32_t)k_strlen(value) + 1u;
    fc->source = kmalloc(n);
    if (!fc->source) {
        return -ENOMEM;
    }
    k_memcpy(fc->source, value, n);
    return 0;
}

/**
 * Give the context the option `key`, in the order Linux's
 * `vfs_parse_fs_param` tries one: a flag of every file system, one of the
 * type's own, judged at once where the type can (`option` of struct
 * vfs_type), or the source. A file system that is already made gives its
 * type itself, since mount(2) knows /dev's by another name than its own. An
 * option of `cmd` that is neither a flag nor a string is one no type here
 * has.
 */
static int config_param(struct fs_context *fc, uint32_t cmd, const char *key, const char *value)
{
    int (*option)(const char *key, const char *value) = NULL;
    int text = cmd == FSCONFIG_SET_FLAG || cmd == FSCONFIG_SET_STRING;
    int rc = 0;

    if (fc->base) {
        option = fc->base->type->option;
    } else {
        rc = vfs_type_options(fc->type, &option);
    }
    if (rc != 0) {
        return rc;
    }
    if (!text && !option) {
        return -EOPNOTSUPP;
    }
    if (fc->phase != FS_CREATE_PARAMS && fc->phase != FS_RECONF_PARAMS) {
        return -EBUSY;
    }
    if (text && config_flag(fc, key)) {
        return 0;
    }
    if (text && text_is(key, "source")) {
        return config_source(fc, value);
    }
    if (!text) {
        return context_refuse(fc, "Unknown parameter", key);
    }
    rc = option ? option(key, value) : 0;
    if (rc != 0) {
        return rc == -EINVAL ? context_refuse(fc, "Bad option", key) : rc;
    }
    return config_add(fc, key, value);
}

/** FSCONFIG_CMD_CREATE: make the file system the context describes. */
static int config_create(struct fs_context *fc)
{
    int rc;

    if (fc->phase != FS_CREATE_PARAMS) {
        return -EBUSY;
    }
    if (!mount_privileged(fc->type)) {
        return -EPERM;
    }
    rc = vfs_fs_make(fc->type, fc->source ? fc->source : "none", fc->flags, fc->options, &fc->base);
    fc->phase = rc == 0 ? FS_AWAITING_MOUNT : FS_FAILED;
    return rc;
}

/** FSCONFIG_CMD_RECONFIGURE: change the file system as the context says. One
 * that was picked needs the privilege a remount does. The change runs under the
 * big lock, as that of mount(2) with MS_REMOUNT does. */
static int config_change(struct fs_context *fc)
{
    int big, rc;

    if (fc->phase != FS_RECONF_PARAMS) {
        return -EBUSY;
    }
    if (fc->picked ? !cred_privileged() : !mount_privileged(fc->type)) {
        return -EPERM;
    }
    big = !bkl_held();
    if (big) {
        bkl_enter();
    }
    rc = vfs_fs_reconfigure(fc->base, fc->flags, fc->mask, fc->options);
    if (big) {
        bkl_exit();
    }
    if (rc != 0) {
        fc->phase = FS_FAILED;
        return rc;
    }
    context_clean(fc, FS_AWAITING_RECONF);
    return 0;
}

/** Carry out `cmd` of fsconfig(2) on the context, with the texts of the
 * call, NULL for none. */
static int config_run(struct fs_context *fc, uint32_t cmd, const char *key, const char *value)
{
    if (fc->phase == FS_AWAITING_RECONF) {
        context_clean(fc, FS_RECONF_PARAMS);
    }
    switch (cmd) {
    case FSCONFIG_CMD_CREATE:
    case FSCONFIG_CMD_CREATE_EXCL:
        return config_create(fc);
    case FSCONFIG_CMD_RECONFIGURE:
        return config_change(fc);
    default:
        return config_param(fc, cmd, key, value);
    }
}

/** Copy a text of fsconfig(2) into `out`, of CONFIG_TEXT_MAX bytes: 0,
 * -EFAULT, or -EINVAL for a longer one. */
static int config_text(char *out, unsigned long from)
{
    int rc = strncpy_from_user(out, (const char __user *)from, CONFIG_TEXT_MAX);

    return rc >= 0 ? 0 : rc == -ENAMETOOLONG ? -EINVAL : rc;
}

/**
 * fsconfig(2) takes the descriptor of a context, a command, a key, a value
 * and a number, and gives the context an option or has it make or change its
 * file system. 0, -EINVAL for arguments the command does not take, an
 * option the type does not have or a descriptor of something else,
 * -EOPNOTSUPP for an unknown command, or a kind of option that a type which
 * judges its options at the mount does not take, -EBUSY for a context that
 * waits for something else, -EBADF, -EPERM, or what the file system answers.
 */
static long sys_fsconfig(isr_params_t *params)
{
    uint32_t cmd = (uint32_t)SC_ARG(params, 1);
    unsigned long ukey = SC_ARG(params, 2), uvalue = SC_ARG(params, 3);
    int fd = (int)SC_ARG(params, 0);
    struct fs_context *fc;
    fd_entry_t held;
    char *key, *value;
    int rc;

    if (fd < 0) {
        return -EINVAL;
    }
    rc = config_args(cmd, ukey != 0, uvalue != 0, (int)SC_ARG(params, 4));
    if (rc != 0) {
        return rc;
    }
    key = kmalloc(2u * CONFIG_TEXT_MAX);
    if (!key) {
        return -ENOMEM;
    }
    value = key + CONFIG_TEXT_MAX;
    rc = context_take(fd, &held, &fc);
    if (rc == 0) {
        rc = ukey ? config_text(key, ukey) : 0;
        if (rc == 0 && cmd == FSCONFIG_SET_STRING) {
            rc = config_text(value, uvalue);
        }
        if (rc == 0) {
            rc = config_run(fc, cmd, key, cmd == FSCONFIG_SET_STRING ? value : NULL);
        }
        context_give(fc, &held);
    }
    kfree(key);
    return rc;
}

/** The VFS_MS_ flags of the mount attributes `attr`, but for the access
 * time's, which `attr_atime` gives. */
static uint32_t attr_flags(uint32_t attr)
{
    static const uint32_t map[][2] = {
        {ATTR_RDONLY, VFS_MS_RDONLY},         {ATTR_NOSUID, VFS_MS_NOSUID},
        {ATTR_NODEV, VFS_MS_NODEV},           {ATTR_NOEXEC, VFS_MS_NOEXEC},
        {ATTR_NODIRATIME, VFS_MS_NODIRATIME}, {ATTR_NOSYMFOLLOW, VFS_MS_NOSYMFOLLOW}};
    uint32_t i, flags = 0;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (attr & map[i][0]) {
            flags |= map[i][1];
        }
    }
    return flags;
}

/** The VFS_MS_ flag of the access time field of `attr`, into `*flags`: 0, or
 * -EINVAL for a value it does not have. */
static int attr_atime(uint32_t attr, uint32_t *flags)
{
    switch (attr & ATTR_ATIME) {
    case ATTR_RELATIME:
        *flags |= VFS_MS_RELATIME;
        return 0;
    case ATTR_NOATIME:
        *flags |= VFS_MS_NOATIME;
        return 0;
    case ATTR_STRICTATIME:
        return 0;
    default:
        return -EINVAL;
    }
}

/** Open the root of `m`, the mount `made` of the detached namespace `ns`,
 * O_PATH, with the namespace given to the description; with `rc`, the error
 * of the mount's making, or on one here, the namespace ends and the mount
 * with it. So it does when another thread has closed the descriptor since it
 * was there to close, whose number may be another file's by now. */
static long tree_install(struct mntns *ns, struct vfs_mount *m, int rc, int cloexec)
{
    fd_entry_t held;

    if (rc == 0) {
        rc = mount_open_root(m, cloexec ? O_CLOEXEC_FLAG : 0);
    }
    if (rc >= 0 && fd_peek_hold(current_proc, rc, &held) == 0) {
        if (held.ofd && (held.ofd->vmnt == m || held.ofd->synth_mnt == m)) {
            held.ofd->tree = ns;
            ns = NULL;
        }
        fd_peek_drop(&held);
    }
    if (ns) {
        vfs_tree_closed(ns);
    }
    return rc;
}

/**
 * fsmount(2) takes the descriptor of a context whose file system is made,
 * FSMOUNT_CLOEXEC or 0, and the mount's attributes, and returns an O_PATH
 * descriptor of the root of a mount of it that has no place yet, for
 * move_mount(2); the mount goes with the descriptor if it is never given
 * one. -EPERM, -EINVAL for a flag, a descriptor of something else or a
 * context with no file system, -EBADF, or -EBUSY for a context that waits
 * for something else.
 */
static long sys_fsmount(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 1), attr = (uint32_t)SC_ARG(params, 2);
    uint32_t own = attr_flags(attr);
    struct vfs_mount *m = NULL;
    struct fs_context *fc;
    struct mntns *ns;
    fd_entry_t held;
    long fd;
    int rc;

    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if ((flags & ~1u) || (attr & ~ATTR_KNOWN) || attr_atime(attr, &own) != 0) {
        return -EINVAL;
    }
    rc = context_take((int)SC_ARG(params, 0), &held, &fc);
    if (rc != 0) {
        return rc;
    }
    rc = !fc->base ? -EINVAL : fc->phase != FS_AWAITING_MOUNT ? -EBUSY : 0;
    ns = rc == 0 ? mntns_detached() : NULL;
    if (!ns) {
        context_give(fc, &held);
        return rc ? rc : -ENOMEM;
    }
    rc = vfs_fs_mount(fc->base, own, ns, &m);
    fd = tree_install(ns, m, rc, flags != 0);
    if (fd >= 0) {
        context_clean(fc, FS_AWAITING_RECONF);
    }
    context_give(fc, &held);
    return fd;
}

/** Find the mount whose root the place `at` names, of the caller's
 * namespace or a detached tree, into `ref` and `*kept` as
 * `vfs_place_resolve` gives them, with the walk's stamp in `st`. 0, or
 * -EINVAL for a place that is no mount's root, or the walk's error. */
static int mount_root_take(const struct vfs_place *at, struct vfs_ref *ref, struct fd_kept **kept,
                           struct vfs_stamp *st)
{
    int rc = vfs_place_resolve(at, VFS_WALK_MOUNT | VFS_WALK_TREE, ref, kept);

    if (rc < 0) {
        return rc;
    }
    vfs_stamp_get(st);
    if (ref->node == ref->mnt->root && (vfs_mount_seen(ref->mnt) || vfs_mount_detached(ref->mnt))) {
        return 0;
    }
    vfs_ref_release(ref);
    fd_unkeep(*kept);
    return -EINVAL;
}

/**
 * fspick(2) takes a directory's descriptor, a path and flags, and returns a
 * descriptor of a context to change the file system mounted there in.
 * -EPERM, -EINVAL for an unknown flag or a place that is no mount's root, or
 * the errors of the walk.
 */
static long sys_fspick(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    int how = (flags & FSPICK_EMPTY_PATH ? PLACE_EMPTY : 0) |
              (flags & FSPICK_SYMLINK_NOFOLLOW ? PLACE_NOFOLLOW : 0);
    struct fs_context *fc = NULL;
    struct vfs_stamp st;
    struct vfs_place at;
    struct fd_kept *kept;
    struct vfs_ref ref;
    char *page;
    int rc;

    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if (flags &
        ~(FSPICK_CLOEXEC | FSPICK_SYMLINK_NOFOLLOW | FSPICK_NO_AUTOMOUNT | FSPICK_EMPTY_PATH)) {
        return -EINVAL;
    }
    rc = mount_place_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1), how,
                               &at, &page);
    if (rc != 0) {
        return rc;
    }
    rc = mount_root_take(&at, &ref, &kept, &st);
    if (rc == 0) {
        fc = context_new(vfs_mount_base(ref.mnt)->type->name, FS_RECONF_PARAMS);
        rc = fc ? 0 : -ENOMEM;
        if (fc) {
            fc->base = vfs_fs_pick(ref.mnt);
            fc->picked = 1;
        }
        vfs_ref_release(&ref);
        fd_unkeep(kept);
    }
    path_buf_put(page);
    return fc ? context_install(fc, (flags & FSPICK_CLOEXEC) != 0) : rc;
}

/**
 * open_tree(2) takes a directory's descriptor, a path and flags. Without
 * OPEN_TREE_CLONE it returns an O_PATH descriptor of the place, as
 * openat(2) does. With it, the descriptor is of a copy of the mount there,
 * rooted at the place, that has no place itself, as a bind would show it,
 * and with AT_RECURSIVE of the mounts below it too; the copy goes with the
 * descriptor unless move_mount(2) puts it somewhere. -EINVAL for an unknown
 * flag, AT_RECURSIVE alone, or a mount that may not be copied, -EPERM for a
 * copy by a caller that may not mount, or the errors of the walk.
 */
static long sys_open_tree(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    int how = (flags & AT_EMPTY_PATH ? PLACE_EMPTY : 0) |
              (flags & AT_SYMLINK_NOFOLLOW ? PLACE_NOFOLLOW : 0);
    int cloexec = (flags & O_CLOEXEC_FLAG) != 0;
    struct vfs_mount *m = NULL;
    struct vfs_place at;
    struct mntns *ns;
    char *page;
    long rc;

    if ((flags & ~(OPEN_TREE_CLONE | O_CLOEXEC_FLAG | AT_EMPTY_PATH | AT_NO_AUTOMOUNT |
                   AT_RECURSIVE | AT_SYMLINK_NOFOLLOW)) ||
        (flags & (AT_RECURSIVE | OPEN_TREE_CLONE)) == AT_RECURSIVE) {
        return -EINVAL;
    }
    if ((flags & OPEN_TREE_CLONE) && !mount_privileged(NULL)) {
        return -EPERM;
    }
    rc = mount_place_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1), how,
                               &at, &page);
    if (rc != 0) {
        return rc;
    }
    if (!(flags & OPEN_TREE_CLONE)) {
        rc = mount_place_open(&at, page, cloexec ? O_CLOEXEC_FLAG : 0);
    } else if ((ns = mntns_detached()) == NULL) {
        rc = -ENOMEM;
    } else {
        int made = vfs_tree_open(&at, (flags & AT_RECURSIVE) != 0, ns, &m);

        rc = tree_install(ns, m, made, cloexec);
    }
    path_buf_put(page);
    return rc;
}

/**
 * move_mount(2) takes a directory's descriptor and a path for the mount to
 * move, the same two for the place it goes to, and flags. The mount has a
 * place in the caller's tree or is the root of a detached one
 * (`vfs_do_move`). 0, -EPERM, -EINVAL for an unknown flag, and for
 * MOVE_MOUNT_SET_GROUP and MOVE_MOUNT_BENEATH, which are not done here, or
 * the errors of the walks and of `vfs_do_move`.
 */
static long sys_move_mount(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 4);
    int from_how = (flags & MOVE_MOUNT_F_EMPTY_PATH ? PLACE_EMPTY : 0) |
                   (flags & MOVE_MOUNT_F_SYMLINKS ? 0 : PLACE_NOFOLLOW);
    int to_how = (flags & MOVE_MOUNT_T_EMPTY_PATH ? PLACE_EMPTY : 0) |
                 (flags & MOVE_MOUNT_T_SYMLINKS ? 0 : PLACE_NOFOLLOW);
    struct vfs_place from, to;
    char *from_page, *to_page;
    int rc;

    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if (flags & ~MOVE_MOUNT_KNOWN) {
        return -EINVAL;
    }
    rc = mount_place_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                               from_how, &from, &from_page);
    if (rc != 0) {
        return rc;
    }
    rc = mount_place_from_user((int)SC_ARG(params, 2), (const char __user *)SC_ARG(params, 3),
                               to_how, &to, &to_page);
    if (rc == 0) {
        rc = vfs_do_move(&from, &to);
        path_buf_put(to_page);
    }
    path_buf_put(from_page);
    return rc;
}

/** What the attributes `attr` of mount_setattr(2) ask, into `ch`: 0, or
 * -EINVAL for a flag there is not, more than one change of propagation, an
 * idmapped mount, or a setting of the access time that does not clear the
 * whole field first, as Linux has it. */
static int attr_change(const struct mount_attr *attr, struct vfs_attr_change *ch)
{
    const uint64_t types = VFS_MS_SHARED | VFS_MS_PRIVATE | VFS_MS_SLAVE | VFS_MS_UNBINDABLE;
    uint64_t type = attr->propagation;
    uint32_t set = (uint32_t)attr->attr_set, clear = (uint32_t)attr->attr_clr;

    if ((type & ~types) || (type & (type - 1u)) ||
        ((attr->attr_set | attr->attr_clr) & ~(uint64_t)ATTR_KNOWN)) {
        return -EINVAL;
    }
    ch->propagation = (uint32_t)type;
    ch->set = attr_flags(set);
    ch->clear = attr_flags(clear);
    if (!(clear & ATTR_ATIME)) {
        return set & ATTR_ATIME ? -EINVAL : 0;
    }
    if ((clear & ATTR_ATIME) != ATTR_ATIME) {
        return -EINVAL;
    }
    ch->clear |= ATIME_FLAGS;
    return attr_atime(set, &ch->set);
}

/**
 * mount_setattr(2) takes a directory's descriptor, a path, flags, and a
 * struct mount_attr with its size, and changes the flags and the propagation
 * of the mount whose root is there, and with AT_RECURSIVE of those below it,
 * all or none (`vfs_mount_setattr`). 0, -EINVAL for an unknown flag, a size
 * below the structure's, a request `attr_change` refuses or a place that is
 * no mount's root, -E2BIG for a structure with more in it than this kernel
 * knows, -EPERM, or the errors of the walk and of the change.
 */
static long sys_mount_setattr(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    unsigned long size = SC_ARG(params, 4);
    int how = (flags & AT_EMPTY_PATH ? PLACE_EMPTY : 0) |
              (flags & AT_SYMLINK_NOFOLLOW ? PLACE_NOFOLLOW : 0);
    struct vfs_attr_change ch;
    struct mount_attr attr;
    struct vfs_stamp st;
    struct vfs_place at;
    struct fd_kept *kept;
    struct vfs_ref ref;
    char *page;
    int rc;

    if ((flags & ~(AT_EMPTY_PATH | AT_RECURSIVE | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT)) ||
        size < sizeof(attr)) {
        return -EINVAL;
    }
    if (!mount_privileged(NULL)) {
        return size > 4096u ? -E2BIG : -EPERM;
    }
    rc = struct_from_user(&attr, sizeof(attr), SC_ARG(params, 3), size);
    if (rc != 0 || (attr.attr_set == 0 && attr.attr_clr == 0 && attr.propagation == 0)) {
        return rc;
    }
    rc = attr_change(&attr, &ch);
    if (rc != 0) {
        return rc;
    }
    ch.rec = (flags & AT_RECURSIVE) != 0;
    rc = mount_place_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1), how,
                               &at, &page);
    if (rc != 0) {
        return rc;
    }
    do {
        rc = mount_root_take(&at, &ref, &kept, &st);
        if (rc == 0) {
            rc = vfs_mount_setattr(ref.mnt, &ch, cred_privileged(), &st);
            vfs_ref_release(&ref);
            fd_unkeep(kept);
        }
    } while (rc == 1);
    path_buf_put(page);
    return rc;
}

void mountapi_start(void)
{
    static const struct syscall_def calls[] = {
        {"open_tree", 428, 428, sys_open_tree, NULL, 1},
        {"move_mount", 429, 429, sys_move_mount, NULL, 1},
        {"fsopen", 430, 430, sys_fsopen, NULL, 1},
        {"fsconfig", 431, 431, sys_fsconfig, NULL, 1},
        {"fsmount", 432, 432, sys_fsmount, NULL, 1},
        {"fspick", 433, 433, sys_fspick, NULL, 1},
        {"mount_setattr", 442, 442, sys_mount_setattr, NULL, 1}};
    uint32_t i;

    for (i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        (void)syscall_register(&calls[i]);
    }
}
