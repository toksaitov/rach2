/*
 * bpf.c: bpf(2) for the programs of a cgroup and of a socket: their load,
 * their maps, their descriptors, their attachment to groups, the device
 * policy that runs them on every open and mknod of a device (devfs.h), the
 * packet policy that runs them on every datagram and segment of a group's
 * sockets (net_hook.h), and the filters of SO_ATTACH_BPF (sockfilter.h).
 */

#include "devbpf.h"
#include "insn.h"
#include "map.h"

#include "../../arch/arch.h"
#include "../../component.h"
#include "../../fs/cgroup2/cgroup2.h"
#include "../../fs/devfs.h"
#include "../../fs/fd.h"
#include "../../fs/file.h"
#include "../../io/anon.h"
#include "../../lib/kerrno.h"
#include "../../lib/ksha256.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/pressure.h"
#include "../../mm/usercopy.h"
#include "../../network/net_hook.h"
#include "../../network/socket/sockfilter.h"
#include "../../panic.h"
#include "../../rtc.h"
#include "../../syscall.h"
#include "../cgroup/cgroup.h"
#include "../process.h"
#include "../smp.h"

/* The commands, program types, attach types and flags of Linux's
 * include/uapi/linux/bpf.h that the call takes. */
#define BPF_MAP_CREATE         0
#define BPF_MAP_LOOKUP_ELEM    1
#define BPF_MAP_UPDATE_ELEM    2
#define BPF_MAP_DELETE_ELEM    3
#define BPF_PROG_LOAD          5
#define BPF_PROG_ATTACH        8
#define BPF_PROG_DETACH        9
#define BPF_PROG_GET_NEXT_ID   11
#define BPF_PROG_GET_FD_BY_ID  13
#define BPF_OBJ_GET_INFO_BY_FD 15
#define BPF_PROG_QUERY         16

#define BPF_PROG_TYPE_SOCKET_FILTER 1u
#define BPF_PROG_TYPE_CGROUP_SKB    8u
#define BPF_PROG_TYPE_CGROUP_DEVICE 15u
#define BPF_CGROUP_INET_INGRESS     0u
#define BPF_CGROUP_INET_EGRESS      1u
#define BPF_CGROUP_DEVICE           6u

/* A group's lists of programs, one for each attach type the call takes. */
#define LIST_INGRESS 0
#define LIST_EGRESS  1
#define LIST_DEVICE  2
#define LISTS        3

#define BPF_F_ALLOW_OVERRIDE   1u
#define BPF_F_ALLOW_MULTI      2u
#define BPF_F_REPLACE          4u
#define BPF_F_QUERY_EFFECTIVE  1u
#define BPF_F_STRICT_ALIGNMENT 1u
#define BPF_F_ANY_ALIGNMENT    2u
#define BPF_LOG_MASK           15u

/* The system call's numbers, which <asm/unistd.h> gives. */
#define NR_BPF_I386   357
#define NR_BPF_X86_64 321

/* The most programs attached to one group, Linux's BPF_CGROUP_MAX_PROGS. */
#define MAX_ATTACHED 64u

/* The size of Linux 6.17's union bpf_attr, the most of an attribute the call
 * reads; the rest of a longer one must be zero. */
#define ATTR_SIZE 168u

/* The size of Linux 6.17's struct bpf_prog_info. */
#define INFO_SIZE 232u

/* The size of a program's tag and name, BPF_TAG_SIZE and BPF_OBJ_NAME_LEN. */
#define TAG_SIZE  8u
#define NAME_SIZE 16u

/* A loaded program, the object of each of its descriptors, of each group
 * it is attached to and of each socket it filters. The big lock covers it,
 * but for `late` and `late_next`, which change under `devbpf_lock`. */
struct devbpf_prog {
    struct anon_obj anon;          /* "bpf-prog"; first, as fd.h's objects have it */
    uint32_t refs;                 /* open descriptions plus attachments and sockets */
    uint32_t late;                 /* references of sockets freed without the big
                                      lock, which `late_drop` drops */
    struct devbpf_prog *late_next; /* on `late_progs` while `late` is not 0 */
    uint32_t id;
    uint32_t type; /* BPF_PROG_TYPE_ */
    uint32_t uid;  /* the real user that loaded it */
    int gpl;       /* whether its license is GPL-compatible */
    uint64_t load_ns;
    uint8_t tag[TAG_SIZE]; /* the first bytes of the SHA-256 of `code` */
    char name[NAME_SIZE];
    struct devbpf_code code;  /* each of its maps with a reference */
    struct devbpf_prog *next; /* on `progs` */
};

/* One program attached to a group. */
struct devbpf_link {
    struct devbpf_prog *prog;
    struct devbpf_link *next;
};

/* A group's programs of one attach type, in the order they were attached,
 * and the flags they were attached with: 0, BPF_F_ALLOW_OVERRIDE or
 * BPF_F_ALLOW_MULTI, one for all of them, as Linux keeps cgrp->bpf.flags.
 * `revision` counts the changes, as BPF_PROG_QUERY reports it. A packet's
 * way walks the links without the big lock, so they change under
 * `devbpf_lock`. */
struct devbpf_list {
    uint32_t flags;
    uint32_t count;
    uint64_t revision;
    struct devbpf_link *links;
};

/* A group's lists, by LIST_. */
struct devbpf_group {
    struct devbpf_list lists[LISTS];
};

/* The loaded programs, and the last id given to one. */
static struct devbpf_prog *progs;
static uint32_t last_id;

/* The programs with references to drop late (`sock_put`). */
static struct devbpf_prog *late_progs;

/* The packet programs attached to any group. The packet policy is set only
 * while there are some, so that a machine without them runs none. */
static uint32_t packet_links;

static int group_online(struct cgroup *group, void *state);
static void group_offline(struct cgroup *group, void *state);

/* The groups' state, kept for every group without a file of its own. */
static const struct cgroup_controller devbpf_controller = {
    NULL,         NULL,          0,    sizeof(struct devbpf_group),
    group_online, group_offline, NULL, NULL,
    NULL,         NULL,          NULL, NULL,
    NULL,         NULL};

/** The 32-bit field at `off` of an attribute or information buffer. */
static uint32_t get32(const uint8_t *a, uint32_t off)
{
    uint32_t v;

    k_memcpy(&v, a + off, sizeof(v));
    return v;
}

/** The 64-bit field at `off`. */
static uint64_t get64(const uint8_t *a, uint32_t off)
{
    uint64_t v;

    k_memcpy(&v, a + off, sizeof(v));
    return v;
}

/** Set the 32-bit field at `off`. */
static void put32(uint8_t *a, uint32_t off, uint32_t v)
{
    k_memcpy(a + off, &v, sizeof(v));
}

/** Set the 64-bit field at `off`. */
static void put64(uint8_t *a, uint32_t off, uint64_t v)
{
    k_memcpy(a + off, &v, sizeof(v));
}

/** Whether bytes `from` to ATTR_SIZE of the attribute `a` are zero, as
 * Linux's CHECK_ATTR asks of the fields past a command's last. */
static int tail_zero(const uint8_t *a, uint32_t from)
{
    for (; from < ATTR_SIZE; from++) {
        if (a[from] != 0) {
            return 0;
        }
    }
    return 1;
}

/** The user address in the 64-bit field at `off`. */
static void __user *uptr(const uint8_t *a, uint32_t off)
{
    return (void __user *)(uintptr_t)get64(a, off);
}

/**
 * Copy `size` bytes of a caller's structure at `src` into `dst`, which holds
 * `known` bytes, as Linux's bpf_check_uarg_tail_zero and the copy after it
 * take one: a longer structure must be zero past `known`, and a shorter one
 * leaves the rest of `dst` zero. Returns 0, -E2BIG for a size past a page
 * or a byte past `known` that is not zero, or -EFAULT.
 */
static int copy_in(uint8_t *dst, uint32_t known, const uint8_t __user *src, uint32_t size)
{
    uint8_t chunk[64];
    uint32_t at, n, i;

    if (size > 4096u) {
        return -E2BIG;
    }
    for (at = known; at < size; at += n) {
        n = size - at < sizeof(chunk) ? size - at : (uint32_t)sizeof(chunk);
        if (copy_from_user(chunk, src + at, n)) {
            return -EFAULT;
        }
        for (i = 0; i < n; i++) {
            if (chunk[i]) {
                return -E2BIG;
            }
        }
    }
    k_memset(dst, 0, known);
    return copy_from_user(dst, src, size < known ? size : known) ? -EFAULT : 0;
}

/** Write `n` bytes of `v` to the field at `off` of the caller's attribute,
 * when its `size` holds the field. Returns 0 or -EFAULT. */
static int put_out(uint8_t __user *uattr, uint32_t size, uint32_t off, const void *v, uint32_t n)
{
    if (off + n > size) {
        return 0;
    }
    return copy_to_user(uattr + off, v, n) ? -EFAULT : 0;
}

/** Whether the caller holds CAP_BPF or CAP_SYS_ADMIN, Linux's bpf_capable. */
static int bpf_capable(void)
{
    return proc_capable(current_proc, CAP_BPF) || proc_capable(current_proc, CAP_SYS_ADMIN);
}

/** Whether the caller holds CAP_NET_ADMIN or CAP_SYS_ADMIN, Linux's
 * bpf_net_capable. */
static int net_capable(void)
{
    return proc_capable(current_proc, CAP_NET_ADMIN) || proc_capable(current_proc, CAP_SYS_ADMIN);
}

/** Free a program on no list, with its references to its maps. */
static void prog_free(struct devbpf_prog *prog)
{
    uint32_t i;

    for (i = 0; i < prog->code.nmaps; i++) {
        devbpf_map_put(prog->code.maps[i]);
    }
    kfree(prog->code.maps);
    kfree(prog->code.insns);
    kfree(prog);
}

/** Drop a reference to `prog`, freeing it and its id with the last. */
static void prog_put(struct devbpf_prog *prog)
{
    struct devbpf_prog **link;

    if (--prog->refs != 0) {
        return;
    }
    for (link = &progs; *link; link = &(*link)->next) {
        if (*link == prog) {
            *link = prog->next;
            break;
        }
    }
    prog_free(prog);
}

/** Drop the references that sockets freed without the big lock left, in
 * process context under it, where the list of programs may change. */
static void late_drop(void)
{
    while (late_progs) {
        uint32_t irq = devbpf_lock();
        struct devbpf_prog *p = late_progs;
        uint32_t n = p->late;

        late_progs = p->late_next;
        p->late = 0;
        devbpf_unlock(irq);
        while (n-- != 0) {
            prog_put(p);
        }
    }
}

/** Run the program of a socket's filter `f` on `pkt`, whose bytes from
 * `data` its length and BPF_LD_ABS see, as Linux's packet_rcv and
 * sk_filter_trim_cap give it the datagram. Returns the bytes to keep, 0 to
 * drop it. */
static uint32_t sock_run(const struct sock_fprog_k *f, const struct sock_filter_pkt *pkt)
{
    const struct devbpf_prog *p = (const struct devbpf_prog *)f->ebpf;
    struct net_group_pkt on;
    uint32_t irq, keep;

    on.hdr_len = 0;
    on.data = pkt->data;
    on.len = pkt->len;
    on.protocol = pkt->protocol;
    irq = devbpf_lock();
    keep = devbpf_run(&p->code, NULL, &on);
    devbpf_unlock(irq);
    return keep;
}

/** One more socket shares the filter `f`, a connection its listener
 * accepted, which an arrival adds. */
static void sock_hold(struct sock_fprog_k *f)
{
    uint32_t irq = devbpf_lock();

    f->shares++;
    devbpf_unlock(irq);
}

/** End a socket's share of the filter `f`. The last frees it and drops its
 * reference to the program: at once in process context under the big lock, and
 * from an interrupt or an arrival, which may free a connection's socket, at the
 * next bpf(2) call or attachment, since the list of programs changes only in
 * process context under that lock. */
static void sock_put(struct sock_fprog_k *f)
{
    struct devbpf_prog *p = (struct devbpf_prog *)f->ebpf;
    uint32_t irq = devbpf_lock();
    int last = --f->shares == 0;

    devbpf_unlock(irq);
    if (!last) {
        return;
    }
    kfree(f);
    if (!in_interrupt() && bkl_held()) {
        late_drop();
        prog_put(p);
        return;
    }
    irq = devbpf_lock();
    if (p->late++ == 0) {
        p->late_next = late_progs;
        late_progs = p;
    }
    devbpf_unlock(irq);
}

static const struct sock_filter_ops sock_ops = {sock_run, sock_hold, sock_put};

/** The last close of a program's description drops its reference. */
static void prog_close(fd_entry_t *e)
{
    if (e->priv) {
        prog_put((struct devbpf_prog *)e->priv);
        e->priv = NULL;
    }
}

/** The last close of a map's description drops its reference. */
static void map_close(fd_entry_t *e)
{
    if (e->priv) {
        devbpf_map_put((struct devbpf_map *)e->priv);
        e->priv = NULL;
    }
}

static const struct file_ops prog_ops = {NULL, NULL, NULL, NULL, prog_close, NULL, NULL, 0};
static const struct file_ops map_ops = {NULL, NULL, NULL, NULL, map_close, NULL, NULL, 0};

/** Open a new descriptor of `object`, a program or a map whose operations
 * are `ops`, for the caller, read-write and close-on-exec as Linux's
 * bpf_prog_new_fd and bpf_map_new_fd make it. Returns the descriptor, which
 * then owns the caller's reference, or a negative errno. */
static long object_install(const struct file_ops *ops, void *object)
{
    fd_entry_t *e;
    int fd = fd_alloc(current_proc->fds);

    if (fd < 0) {
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = ops;
    e->priv = object;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE | FD_FLAG_CLOEXEC;
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Open a new descriptor of `prog` for the caller, taking a reference.
 * Returns the descriptor or a negative errno, having dropped the reference,
 * which frees a program no one else holds. */
static long prog_install(struct devbpf_prog *prog)
{
    long fd;

    prog->refs++;
    fd = object_install(&prog_ops, prog);
    if (fd < 0) {
        prog_put(prog);
    }
    return fd;
}

/** The map the caller's descriptor `fd` is open on, in `*out`. Returns 0,
 * -EBADF for no such descriptor or -EINVAL for one of something else. */
static int map_of_fd(int fd, struct devbpf_map **out)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    if (!e) {
        return -EBADF;
    }
    if (e->ops != &map_ops || !e->priv) {
        return -EINVAL;
    }
    *out = (struct devbpf_map *)e->priv;
    return 0;
}

/** The program the caller's descriptor `fd` is open on, in `*out`. Returns
 * 0, -EBADF for no such descriptor or -EINVAL for one of something else, as
 * Linux's bpf_prog_get_type answers. */
static int prog_of_fd(int fd, struct devbpf_prog **out)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    if (!e) {
        return -EBADF;
    }
    if (e->ops != &prog_ops || !e->priv) {
        return -EINVAL;
    }
    *out = (struct devbpf_prog *)e->priv;
    return 0;
}

/** The loaded program whose id is `id`, or NULL. */
static struct devbpf_prog *prog_by_id(uint32_t id)
{
    struct devbpf_prog *p;

    for (p = progs; p; p = p->next) {
        if (p->id == id) {
            return p;
        }
    }
    return NULL;
}

/** Set the packet policy while a packet program is attached anywhere, and
 * clear it when none is, after the count changed by `by` for a change of
 * list `list`. Called under `devbpf_lock`. */
static void packet_links_add(int list, int by);

/** Start a new group's state with no programs. */
static int group_online(struct cgroup *group, void *state)
{
    unsigned int i;

    (void)group;
    for (i = 0; i < LISTS; i++) {
        ((struct devbpf_group *)state)->lists[i].revision = 1;
    }
    return 0;
}

/** Take the link `*at` off the list `s`, the list `list` of its group, and
 * drop its reference to its program. */
static void link_drop(struct devbpf_list *s, int list, struct devbpf_link **at)
{
    struct devbpf_link *l = *at;
    uint32_t irq = devbpf_lock();

    *at = l->next;
    s->count--;
    packet_links_add(list, -1);
    devbpf_unlock(irq);
    prog_put(l->prog);
    kfree(l);
}

/** Drop the programs of a group whose last reference went. */
static void group_offline(struct cgroup *group, void *state)
{
    struct devbpf_group *g = state;
    int i;

    (void)group;
    for (i = 0; i < LISTS; i++) {
        while (g->lists[i].links) {
            link_drop(&g->lists[i], i, &g->lists[i].links);
        }
    }
}

/** The list `list` of a group's programs. */
static struct devbpf_list *group_list(const struct cgroup *group, int list)
{
    return &((struct devbpf_group *)cgroup_state(group, &devbpf_controller))->lists[list];
}

/** The list that the programs of an attach type are on, or -1 for a type
 * the call does not take. */
static int list_of(uint32_t attach_type)
{
    switch (attach_type) {
    case BPF_CGROUP_INET_INGRESS:
        return LIST_INGRESS;
    case BPF_CGROUP_INET_EGRESS:
        return LIST_EGRESS;
    case BPF_CGROUP_DEVICE:
        return LIST_DEVICE;
    default:
        return -1;
    }
}

/* What the programs of a walk are run on: a device's access, or a packet. */
struct devbpf_subject {
    uint32_t ctx[3];
    const struct net_group_pkt *pkt;
};

/**
 * Walk the programs of the list `list` that judge the members of `group`,
 * Linux's effective programs: the group's own, then each ancestor's while
 * none were found or the ancestor attached them with BPF_F_ALLOW_MULTI.
 * Store the first `cap` ids in `ids` and return the count; with `on`, run
 * every program on it instead, as Linux does though one has refused, and
 * return 1 when one refuses, else 0.
 */
static uint32_t effective(struct cgroup *group, int list, uint32_t *ids, uint32_t cap,
                          const struct devbpf_subject *on)
{
    struct cgroup *p;
    uint32_t count = 0, refused = 0;

    for (p = group; p; p = cgroup_parent(p)) {
        struct devbpf_list *s = group_list(p, list);
        struct devbpf_link *l;

        if (count > 0 && !(s->flags & BPF_F_ALLOW_MULTI)) {
            continue;
        }
        for (l = s->links; l; l = l->next) {
            if (on && !devbpf_run(&l->prog->code, on->ctx, on->pkt)) {
                refused = 1;
            }
            if (ids && count < cap) {
                ids[count] = l->prog->id;
            }
            count++;
        }
    }
    return on ? refused : count;
}

/** The device policy (devfs.h): the caller's group's effective programs,
 * each of which must allow the access, as Linux's
 * __cgroup_bpf_check_dev_permission asks them. */
static int devbpf_policy(int block, uint32_t major, uint32_t minor, unsigned access)
{
    struct devbpf_subject on;
    uint32_t irq, refused;

    on.ctx[0] = (uint32_t)access << 16 | (block ? 1u : 2u);
    on.ctx[1] = major;
    on.ctx[2] = minor;
    on.pkt = NULL;
    irq = devbpf_lock();
    refused = effective(cgroup_member(current_proc), LIST_DEVICE, NULL, 0, &on);
    devbpf_unlock(irq);
    return refused ? -EPERM : 0;
}

/** The packet policy (net_hook.h): the effective programs of the socket's
 * group, each of which must allow the packet, as Linux's
 * __cgroup_bpf_run_filter_skb asks them. */
static int packet_policy(struct cgroup *group, int egress, const struct net_group_pkt *pkt)
{
    struct devbpf_subject on;
    uint32_t irq, refused;

    k_memset(on.ctx, 0, sizeof(on.ctx));
    on.pkt = pkt;
    irq = devbpf_lock();
    refused = effective(group, egress ? LIST_EGRESS : LIST_INGRESS, NULL, 0, &on);
    devbpf_unlock(irq);
    return !refused;
}

/** As its declaration above says. */
static void packet_links_add(int list, int by)
{
    if (list != LIST_DEVICE) {
        packet_links += (uint32_t)by;
        net_group_set(packet_links ? packet_policy : NULL);
    }
}

/** Whether a program may be attached to `group` as Linux's
 * hierarchy_allows_attach decides: no ancestor holds one program attached
 * without BPF_F_ALLOW_OVERRIDE before one attached with BPF_F_ALLOW_MULTI. */
static int hierarchy_allows(struct cgroup *group, int list)
{
    struct cgroup *p;

    for (p = cgroup_parent(group); p; p = cgroup_parent(p)) {
        struct devbpf_list *s = group_list(p, list);

        if (s->flags & BPF_F_ALLOW_MULTI) {
            return 1;
        }
        if (s->count) {
            return (s->flags & BPF_F_ALLOW_OVERRIDE) != 0;
        }
    }
    return 1;
}

/** Whether `s` is one of the licenses Linux's license_is_gpl_compatible
 * names. */
static int gpl_license(const char *s)
{
    static const char *const gpl[] = {"GPL",          "GPL v2",       "GPL and additional rights",
                                      "Dual BSD/GPL", "Dual MIT/GPL", "Dual MPL/GPL"};
    unsigned int i;

    for (i = 0; i < sizeof(gpl) / sizeof(gpl[0]); i++) {
        const char *a = gpl[i], *b = s;

        while (*a && *a == *b) {
            a++;
            b++;
        }
        if (*a == *b) {
            return 1;
        }
    }
    return 0;
}

/** Copy the name at `src`, NAME_SIZE bytes, into `dst` as Linux's
 * bpf_obj_name_cpy does: letters, digits, '_' and '.' up to a NUL within
 * the field. Returns 0 or -EINVAL. */
static int copy_name(char *dst, const uint8_t *src)
{
    uint32_t i;

    k_memset(dst, 0, NAME_SIZE);
    for (i = 0; i < NAME_SIZE; i++) {
        uint8_t c = src[i];

        if (c == 0) {
            return 0;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '.')) {
            return -EINVAL;
        }
        dst[i] = (char)c;
    }
    return -EINVAL;
}

/** Write the checker's message `msg` to the caller's log of `log_size`
 * bytes at `log_buf`, cut to fit with its NUL, and its true size to the
 * attribute's log_true_size. Returns 0 or -EFAULT. */
static int write_log(uint8_t __user *uattr, uint32_t size, const uint8_t *a, const char *msg)
{
    char __user *buf = uptr(a, 32);
    uint32_t cap = get32(a, 28), n = (uint32_t)k_strlen(msg) + 1u;
    uint8_t zero = 0;

    if (cap > n) {
        cap = n;
    }
    if (copy_to_user(buf, msg, cap - 1u) || copy_to_user(buf + cap - 1u, &zero, 1)) {
        return -EFAULT;
    }
    return put_out(uattr, size, 140, &n, sizeof(n));
}

/** Whether the call takes a program of type `type` whose load expects the
 * attach type `expected`, which counts only for a cgroup's program of
 * packets, as Linux's bpf_prog_load_check_attach has it. */
static int load_type_ok(uint32_t type, uint32_t expected)
{
    return type == BPF_PROG_TYPE_CGROUP_DEVICE || type == BPF_PROG_TYPE_SOCKET_FILTER ||
           (type == BPF_PROG_TYPE_CGROUP_SKB &&
            (expected == BPF_CGROUP_INET_INGRESS || expected == BPF_CGROUP_INET_EGRESS));
}

/** Check a BPF_PROG_LOAD attribute before the program is read: its flags,
 * the fields of what the call does not take, the caller's capabilities,
 * CAP_BPF and, but for a socket's filter, CAP_NET_ADMIN, the type, the size
 * and the log. Returns 0 or the errno Linux gives. */
static long load_attr_check(const uint8_t *a)
{
    static const uint32_t unsupported[] = {64, 72, 88, 104, 108, 112, 116, 136, 144, 148, 160, 164};
    uint32_t cnt = get32(a, 4), level = get32(a, 24), log_size = get32(a, 28);
    int log_buf = get64(a, 32) != 0;
    unsigned int i;

    if (get32(a, 44) & ~(BPF_F_STRICT_ALIGNMENT | BPF_F_ANY_ALIGNMENT)) {
        return -EINVAL;
    }
    for (i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
        if (get32(a, unsupported[i]) != 0) {
            return -EINVAL;
        }
    }
    if (get64(a, 152) != 0) {
        return -EINVAL;
    }
    if (!bpf_capable() || (get32(a, 0) != BPF_PROG_TYPE_SOCKET_FILTER && !net_capable())) {
        return -EPERM;
    }
    if (cnt == 0 || !load_type_ok(get32(a, 0), get32(a, 68))) {
        return -EINVAL;
    }
    if (cnt > DEVBPF_MAX_INSNS) {
        return -E2BIG;
    }
    if (log_buf != (log_size != 0) || (log_buf && level == 0) || (level & ~BPF_LOG_MASK) ||
        log_size > 0xffffffffu >> 2) {
        return -EINVAL;
    }
    return 0;
}

/** Find `map` among the `*n` maps at `maps`, adding it with a reference
 * when it is new. Returns its place, or -E2BIG for one more than
 * DEVBPF_MAX_MAPS. */
static int map_place(struct devbpf_map **maps, uint32_t *n, struct devbpf_map *map)
{
    uint32_t i;

    for (i = 0; i < *n; i++) {
        if (maps[i] == map) {
            return (int)i;
        }
    }
    if (i == DEVBPF_MAX_MAPS) {
        return -E2BIG;
    }
    map->refs++;
    maps[i] = map;
    ++*n;
    return (int)i;
}

/**
 * Give the program each map its instructions load by a descriptor, as
 * Linux's resolve_pseudo_ldimm64 does, the instruction's constant becoming
 * the map's place in `code->maps`, and take the program's tag before it: the
 * start of the SHA-256 of its instructions with those constants 0. Returns
 * 0, the error of `map_of_fd`, -E2BIG past DEVBPF_MAX_MAPS or -ENOMEM; the
 * caller frees what `code` holds then too.
 */
static int prog_maps(struct devbpf_prog *prog)
{
    struct devbpf_code *code = &prog->code;
    uint8_t digest[KSHA256_LEN];
    struct ksha256 sha;
    struct devbpf_map *map;
    uint32_t i;
    int at;

    code->maps = kzalloc(DEVBPF_MAX_MAPS * sizeof(struct devbpf_map *));
    if (!code->maps) {
        return -ENOMEM;
    }
    ksha256_init(&sha);
    for (i = 0; i < code->len; i++) {
        struct devbpf_insn *insn = &code->insns[i], hashed = *insn;
        int wide = insn->code == DEVBPF_LD_IMM64 && i + 1u < code->len;

        if (wide && SRC(insn) == DEVBPF_SRC_MAP) {
            at = map_of_fd(insn->imm, &map);
            at = at ? at : map_place(code->maps, &code->nmaps, map);
            if (at < 0) {
                return at;
            }
            insn->imm = at;
            hashed.imm = 0;
        }
        ksha256_update(&sha, &hashed, sizeof(hashed));
        if (wide) {
            ksha256_update(&sha, &code->insns[++i], sizeof(hashed));
        }
    }
    ksha256_final(&sha, digest);
    k_memcpy(prog->tag, digest, TAG_SIZE);
    return 0;
}

/** Copy the program of a BPF_PROG_LOAD into `prog`, its name, license and
 * instructions, and check it, with the checker's reason written to the
 * caller's log. Returns 0 or a negative errno. */
static long prog_take(struct devbpf_prog *prog, uint8_t __user *uattr, uint32_t size,
                      const uint8_t *a)
{
    uint32_t cnt = get32(a, 4);
    char license[128], why[96];
    long rc;

    if (copy_name(prog->name, a + 48)) {
        return -EINVAL;
    }
    rc = strncpy_from_user(license, uptr(a, 16), sizeof(license));
    if (rc == -ENAMETOOLONG) {
        license[sizeof(license) - 1] = 0;
    } else if (rc < 0) {
        return rc;
    }
    prog->gpl = gpl_license(license);
    prog->type = get32(a, 0);
    prog->code.filter = prog->type == BPF_PROG_TYPE_SOCKET_FILTER;
    prog->code.packet = prog->type == BPF_PROG_TYPE_CGROUP_SKB || prog->code.filter;
    prog->code.len = cnt;
    prog->code.insns = kmalloc(cnt * sizeof(*prog->code.insns));
    if (!prog->code.insns) {
        return -ENOMEM;
    }
    if (copy_from_user(prog->code.insns, uptr(a, 8), cnt * sizeof(*prog->code.insns))) {
        return -EFAULT;
    }
    rc = prog_maps(prog);
    if (rc) {
        return rc;
    }
    rc = devbpf_check(&prog->code, why, sizeof(why));
    if (get32(a, 28)) {
        long wrote = write_log(uattr, size, a, rc ? why : "");

        rc = rc ? rc : wrote;
    }
    return rc;
}

/** BPF_PROG_LOAD: check a cgroup's program of devices or packets, or a
 * socket's filter, and open a descriptor of it. */
static long prog_load(uint8_t __user *uattr, uint32_t size, const uint8_t *a)
{
    struct devbpf_prog *prog;
    long rc = load_attr_check(a);

    if (rc) {
        return rc;
    }
    prog = kzalloc(sizeof(*prog));
    if (!prog) {
        return -ENOMEM;
    }
    rc = prog_take(prog, uattr, size, a);
    if (rc) {
        prog_free(prog);
        return rc;
    }
    prog->anon.name = "bpf-prog";
    prog->uid = current_proc->cred->ruid;
    prog->load_ns = (uint64_t)rtc_monotonic_ns();
    do {
        last_id = last_id >= 0x7fffffffu ? 1 : last_id + 1;
    } while (prog_by_id(last_id));
    prog->id = last_id;
    prog->next = progs;
    progs = prog;
    return prog_install(prog);
}

/** BPF_MAP_CREATE: make a map and open a descriptor of it. The fields of
 * what no map here has, an inner map, a NUMA node, a device, BTF types and
 * extra flags, must be zero. */
static long map_create(const uint8_t *a)
{
    struct devbpf_map *map;
    char name[NAME_SIZE];
    uint32_t i;
    long rc;

    for (i = 20; i < ATTR_SIZE; i++) {
        if ((i < 28 || i >= 28 + NAME_SIZE) && a[i] != 0) {
            return -EINVAL;
        }
    }
    if (copy_name(name, a + 28)) {
        return -EINVAL;
    }
    if (!bpf_capable()) {
        return -EPERM;
    }
    rc = devbpf_map_make(get32(a, 0), get32(a, 4), get32(a, 8), get32(a, 12), get32(a, 16), &map);
    if (rc) {
        return rc;
    }
    rc = object_install(&map_ops, map);
    if (rc < 0) {
        devbpf_map_put(map);
    }
    return rc;
}

/**
 * BPF_MAP_LOOKUP_ELEM, or with `update` BPF_MAP_UPDATE_ELEM: copy the value
 * of the caller's key out of a map or into it. The map keeps a reference
 * through the copies, which may sleep while another thread closes its
 * descriptor. Returns 0, the errors of `map_of_fd` and `devbpf_map_set`,
 * -EINVAL for a flag a lookup has not, -ENOENT for no such key, -ENOMEM or
 * -EFAULT.
 */
static long map_elem(const uint8_t *a, int update)
{
    uint64_t flags = get64(a, 24);
    uint8_t key[DEVBPF_KEY_MAX];
    struct devbpf_map *map;
    uint8_t *value;
    uint32_t irq;
    long rc = map_of_fd((int)get32(a, 0), &map);

    if (!tail_zero(a, 32) || flags > (update ? BPF_EXIST : 0u)) {
        return -EINVAL;
    }
    if (rc) {
        return rc;
    }
    map->refs++;
    value = kmalloc(map->value_size);
    if (!value) {
        rc = -ENOMEM;
    } else if (copy_from_user(key, uptr(a, 8), map->key_size)) {
        rc = -EFAULT;
    } else if (update) {
        rc = copy_from_user(value, uptr(a, 16), map->value_size)
                 ? -EFAULT
                 : devbpf_map_set(map, key, value, (uint32_t)flags);
    } else {
        const void *found;

        irq = devbpf_lock();
        found = devbpf_map_find(map, key);
        if (found) {
            k_memcpy(value, found, map->value_size);
        }
        devbpf_unlock(irq);
        rc = !found ? -ENOENT : copy_to_user(uptr(a, 16), value, map->value_size) ? -EFAULT : 0;
    }
    devbpf_map_put(map);
    kfree(value);
    return rc;
}

/** BPF_MAP_DELETE_ELEM: take the caller's key and its value out of a map.
 * The map keeps a reference through the copy, as `map_elem` says. Returns
 * 0, the errors of `map_of_fd` and `devbpf_map_delete`, -EINVAL for a field
 * past the key in use, or -EFAULT. */
static long map_delete(const uint8_t *a)
{
    uint8_t key[DEVBPF_KEY_MAX];
    struct devbpf_map *map;
    long rc = map_of_fd((int)get32(a, 0), &map);

    if (!tail_zero(a, 16)) {
        return -EINVAL;
    }
    if (rc) {
        return rc;
    }
    map->refs++;
    rc = copy_from_user(key, uptr(a, 8), map->key_size) ? -EFAULT : devbpf_map_delete(map, key);
    devbpf_map_put(map);
    return rc;
}

/** Find the attachment of the group `s` that `prog` takes the place of, as
 * Linux's find_attach_entry does: the one program without
 * BPF_F_ALLOW_MULTI, `old` with BPF_F_REPLACE, else none, in `*out`.
 * Returns 0, -EINVAL when `prog` is attached already, or -ENOENT when
 * `old` is not. */
static int attach_slot(struct devbpf_list *s, uint32_t flags, struct devbpf_prog *prog,
                       struct devbpf_prog *old, struct devbpf_link **out)
{
    struct devbpf_link *l;

    *out = NULL;
    if (!(flags & BPF_F_ALLOW_MULTI)) {
        *out = s->links;
        return 0;
    }
    for (l = s->links; l; l = l->next) {
        if (l->prog == prog && prog != old) {
            return -EINVAL;
        }
    }
    if (old) {
        for (l = s->links; l && l->prog != old; l = l->next) {
        }
        if (!l) {
            return -ENOENT;
        }
        *out = l;
    }
    return 0;
}

/** Attach `prog` after the other programs of `s`, the list `list` of its
 * group, taking a reference. Returns 0, -E2BIG when the list holds
 * MAX_ATTACHED, or -ENOMEM. */
static int attach_add(struct devbpf_list *s, int list, struct devbpf_prog *prog)
{
    struct devbpf_link *l, **end;
    uint32_t irq;

    if (s->count >= MAX_ATTACHED) {
        return -E2BIG;
    }
    l = kzalloc(sizeof(*l));
    if (!l) {
        return -ENOMEM;
    }
    l->prog = prog;
    prog->refs++;
    for (end = &s->links; *end; end = &(*end)->next) {
    }
    irq = devbpf_lock();
    *end = l;
    s->count++;
    packet_links_add(list, 1);
    devbpf_unlock(irq);
    return 0;
}

/** Whether `prog` may go on the list `list`: a program of devices on that of
 * devices and a cgroup's program of packets on the other two. */
static int prog_fits(const struct devbpf_prog *prog, int list)
{
    return prog->type ==
           (list == LIST_DEVICE ? BPF_PROG_TYPE_CGROUP_DEVICE : BPF_PROG_TYPE_CGROUP_SKB);
}

/** BPF_PROG_ATTACH: attach a program to a group, as Linux's
 * cgroup_bpf_prog_attach does. */
static long prog_attach(const uint8_t *a)
{
    uint32_t flags = get32(a, 12);
    struct devbpf_prog *prog, *old = NULL;
    struct devbpf_link *l;
    struct devbpf_list *s;
    struct cgroup *group = NULL;
    int rc, list = list_of(get32(a, 8));

    if (!tail_zero(a, 32)) {
        return -EINVAL;
    }
    if (!net_capable()) {
        return -EPERM;
    }
    if (list < 0 || (flags & ~(BPF_F_ALLOW_OVERRIDE | BPF_F_ALLOW_MULTI | BPF_F_REPLACE)) ||
        get32(a, 20) || get64(a, 24)) {
        return -EINVAL;
    }
    rc = prog_of_fd((int)get32(a, 4), &prog);
    if (rc == 0) {
        rc = cgroup2_fd_group((int)get32(a, 0), &group);
    }
    if (rc == 0 && (flags & BPF_F_ALLOW_MULTI) && (flags & BPF_F_REPLACE)) {
        rc = prog_of_fd((int)get32(a, 16), &old);
    }
    if (rc) {
        return rc;
    }
    if (((flags & BPF_F_ALLOW_OVERRIDE) && (flags & BPF_F_ALLOW_MULTI)) ||
        ((flags & BPF_F_REPLACE) && !(flags & BPF_F_ALLOW_MULTI))) {
        return -EINVAL;
    }
    if (!prog_fits(prog, list)) {
        return -EINVAL;
    }
    s = group_list(group, list);
    if (!hierarchy_allows(group, list)) {
        return -EPERM;
    }
    flags &= BPF_F_ALLOW_OVERRIDE | BPF_F_ALLOW_MULTI;
    if (s->links && s->flags != flags) {
        return -EPERM;
    }
    rc = attach_slot(s, flags, prog, old, &l);
    if (rc) {
        return rc;
    }
    if (l) {
        uint32_t irq;

        prog->refs++;
        irq = devbpf_lock();
        old = l->prog;
        l->prog = prog;
        devbpf_unlock(irq);
        prog_put(old);
    } else {
        rc = attach_add(s, list, prog);
        if (rc) {
            return rc;
        }
    }
    s->flags = flags;
    s->revision++;
    return 0;
}

/** BPF_PROG_DETACH: detach a program from a group, as Linux's
 * cgroup_bpf_prog_detach does: with BPF_F_ALLOW_MULTI the descriptor names
 * the program, and otherwise the group's one program goes whatever it
 * names. */
static long prog_detach(const uint8_t *a)
{
    struct devbpf_prog *prog = NULL;
    struct devbpf_link **link;
    struct devbpf_list *s;
    struct cgroup *group;
    int rc, list = list_of(get32(a, 8));

    if (!tail_zero(a, 32)) {
        return -EINVAL;
    }
    if (!net_capable()) {
        return -EPERM;
    }
    if (list < 0 || get32(a, 12) || get32(a, 20) || get64(a, 24)) {
        return -EINVAL;
    }
    rc = cgroup2_fd_group((int)get32(a, 0), &group);
    if (rc) {
        return rc;
    }
    if (prog_of_fd((int)get32(a, 4), &prog)) {
        prog = NULL;
    }
    s = group_list(group, list);
    link = &s->links;
    if (!*link) {
        return -ENOENT;
    }
    if (s->flags & BPF_F_ALLOW_MULTI) {
        if (!prog) {
            return -EINVAL;
        }
        while (*link && (*link)->prog != prog) {
            link = &(*link)->next;
        }
        if (!*link) {
            return -ENOENT;
        }
    }
    link_drop(s, list, link);
    if (!s->links) {
        s->flags = 0;
    }
    s->revision++;
    return 0;
}

/** BPF_PROG_QUERY: the ids of the programs attached to a group, or with
 * BPF_F_QUERY_EFFECTIVE of those that judge its members, as Linux's
 * __cgroup_bpf_query reports them. */
static long prog_query(uint8_t __user *uattr, uint32_t size, const uint8_t *a)
{
    uint32_t qflags = get32(a, 8), want = get32(a, 24), total, out, i, *ids;
    uint32_t __user *uids = uptr(a, 16);
    uint32_t __user *uflags = uptr(a, 32);
    struct devbpf_list *s;
    struct cgroup *group;
    int list = list_of(get32(a, 4));
    long rc;

    if (!tail_zero(a, 64)) {
        return -EINVAL;
    }
    if (!net_capable()) {
        return -EPERM;
    }
    if (list < 0 || (qflags & ~BPF_F_QUERY_EFFECTIVE)) {
        return -EINVAL;
    }
    rc = cgroup2_fd_group((int)get32(a, 0), &group);
    if (rc) {
        return rc;
    }
    if ((qflags & BPF_F_QUERY_EFFECTIVE) && uflags) {
        return -EINVAL;
    }
    s = group_list(group, list);
    total = (qflags & BPF_F_QUERY_EFFECTIVE) ? effective(group, list, NULL, 0, NULL) : s->count;
    out = (qflags & BPF_F_QUERY_EFFECTIVE) ? 0 : s->flags;
    if (put_out(uattr, size, 12, &out, 4) || put_out(uattr, size, 24, &total, 4) ||
        put_out(uattr, size, 56, &s->revision, 8)) {
        return -EFAULT;
    }
    if (want == 0 || !uids || total == 0) {
        return 0;
    }
    rc = 0;
    if (want < total) {
        total = want;
        rc = -ENOSPC;
    }
    ids = kmalloc(total * sizeof(*ids));
    if (!ids) {
        return -ENOMEM;
    }
    if (qflags & BPF_F_QUERY_EFFECTIVE) {
        effective(group, list, ids, total, NULL);
    } else {
        struct devbpf_link *l = s->links;

        for (i = 0; i < total; i++, l = l->next) {
            ids[i] = l->prog->id;
        }
    }
    if (copy_to_user(uids, ids, total * sizeof(*ids))) {
        rc = -EFAULT;
    }
    for (i = 0; uflags && rc != -EFAULT && i < total; i++) {
        if (copy_to_user(uflags + i, &s->flags, sizeof(s->flags))) {
            rc = -EFAULT;
        }
    }
    kfree(ids);
    return rc;
}

/** BPF_PROG_GET_FD_BY_ID: open a descriptor of a loaded program. */
static long prog_get_fd_by_id(const uint8_t *a)
{
    struct devbpf_prog *prog;

    if (!tail_zero(a, 16)) {
        return -EINVAL;
    }
    if (!proc_capable(current_proc, CAP_SYS_ADMIN)) {
        return -EPERM;
    }
    if (get32(a, 8) != 0) {
        return -EINVAL;
    }
    prog = prog_by_id(get32(a, 0));
    return prog ? prog_install(prog) : -ENOENT;
}

/** BPF_PROG_GET_NEXT_ID: the least id of a loaded program above the one
 * given. */
static long prog_get_next_id(uint8_t __user *uattr, uint32_t size, const uint8_t *a)
{
    uint32_t start = get32(a, 0), next = 0;
    struct devbpf_prog *p;

    if (!tail_zero(a, 8)) {
        return -EINVAL;
    }
    if (!proc_capable(current_proc, CAP_SYS_ADMIN)) {
        return -EPERM;
    }
    for (p = progs; p; p = p->next) {
        if (p->id > start && (next == 0 || p->id < next)) {
            next = p->id;
        }
    }
    if (next == 0) {
        return -ENOENT;
    }
    return put_out(uattr, size, 4, &next, 4);
}

/** BPF_OBJ_GET_INFO_BY_FD: a program's struct bpf_prog_info, as Linux's
 * bpf_prog_get_info_by_fd fills it for a program with no BTF or machine
 * code; it names no maps, which have no ids here. */
static long obj_get_info(uint8_t __user *uattr, uint32_t size, const uint8_t *a)
{
    uint8_t info[INFO_SIZE];
    uint8_t __user *uinfo = uptr(a, 8);
    uint32_t len = get32(a, 4), want;
    struct devbpf_prog *prog;
    fd_entry_t *e;
    int rc;

    if (!tail_zero(a, 16)) {
        return -EINVAL;
    }
    e = fd_get(current_proc->fds, (int)get32(a, 0));
    if (!e) {
        return -EBADFD;
    }
    if (e->ops != &prog_ops || !e->priv) {
        return -EINVAL;
    }
    prog = (struct devbpf_prog *)e->priv;
    rc = copy_in(info, INFO_SIZE, uinfo, len);
    if (rc) {
        return rc;
    }
    if (len > INFO_SIZE) {
        len = INFO_SIZE;
    }
    put32(info, 0, prog->type);
    put32(info, 4, prog->id);
    k_memcpy(info + 8, prog->tag, TAG_SIZE);
    put32(info, 16, 0);
    want = get32(info, 20);
    put32(info, 20, bpf_capable() ? prog->code.len * (uint32_t)sizeof(*prog->code.insns) : 0);
    if (want && get32(info, 20)) {
        want = want < get32(info, 20) ? want : get32(info, 20);
        if (copy_to_user(uptr(info, 32), prog->code.insns, want)) {
            return -EFAULT;
        }
    }
    put64(info, 40, prog->load_ns);
    put32(info, 48, prog->uid);
    put32(info, 52, 0);
    k_memcpy(info + 64, prog->name, NAME_SIZE);
    put32(info, 80, 0);
    put32(info, 84, prog->gpl ? 1u : 0u);
    put64(info, 88, 0);
    put64(info, 96, 0);
    put32(info, 104, 0);
    put32(info, 108, 0);
    put32(info, 128, 0);
    put32(info, 144, 0);
    put32(info, 148, 0);
    put32(info, 168, 0);
    if (get32(info, 180) && copy_to_user(uptr(info, 184), prog->tag, TAG_SIZE)) {
        return -EFAULT;
    }
    put32(info, 180, 1);
    put64(info, 192, 0);
    put64(info, 200, 0);
    put64(info, 208, 0);
    put32(info, 216, prog->code.len);
    put32(info, 220, 0);
    put32(info, 224, 0);
    if (copy_to_user(uinfo, info, len)) {
        return -EFAULT;
    }
    return put_out(uattr, size, 4, &len, 4);
}

int devbpf_sock_filter(int fd, struct sock_fprog_k **out)
{
    struct devbpf_prog *prog;
    struct sock_fprog_k *f;
    int rc = prog_of_fd(fd, &prog);

    if (rc == 0 && prog->type != BPF_PROG_TYPE_SOCKET_FILTER) {
        rc = -EINVAL;
    }
    if (rc) {
        return rc;
    }
    f = kzalloc(sizeof(*f));
    if (!f) {
        return -ENOMEM;
    }
    late_drop();
    prog->refs++;
    f->ops = &sock_ops;
    f->ebpf = prog;
    f->shares = 1;
    *out = f;
    return 0;
}

/**
 * bpf(2): the commands a cgroup's device rules and packet filters need, as
 * Docker's runc and systemd give them, and a socket's filter, as
 * NetworkManager's n-acd gives it; every other command, and every other
 * program type, is EINVAL, as on a kernel built without them.
 */
static long sys_bpf(isr_params_t *params)
{
    int cmd = (int)SC_ARG(params, 0);
    uint8_t __user *uattr = (uint8_t __user *)(uintptr_t)SC_ARG(params, 1);
    uint32_t size = (uint32_t)SC_ARG(params, 2);
    uint8_t a[ATTR_SIZE];
    long rc = copy_in(a, ATTR_SIZE, uattr, size);

    if (rc) {
        return rc;
    }
    late_drop();
    switch (cmd) {
    case BPF_MAP_CREATE:
        return map_create(a);
    case BPF_MAP_LOOKUP_ELEM:
        return map_elem(a, 0);
    case BPF_MAP_UPDATE_ELEM:
        return map_elem(a, 1);
    case BPF_MAP_DELETE_ELEM:
        return map_delete(a);
    case BPF_PROG_LOAD:
        return prog_load(uattr, size, a);
    case BPF_PROG_ATTACH:
        return prog_attach(a);
    case BPF_PROG_DETACH:
        return prog_detach(a);
    case BPF_PROG_QUERY:
        return prog_query(uattr, size, a);
    case BPF_PROG_GET_FD_BY_ID:
        return prog_get_fd_by_id(a);
    case BPF_PROG_GET_NEXT_ID:
        return prog_get_next_id(uattr, size, a);
    case BPF_OBJ_GET_INFO_BY_FD:
        return obj_get_info(uattr, size, a);
    default:
        return -EINVAL;
    }
}

static const struct syscall_def bpf_def = {"bpf", NR_BPF_I386, NR_BPF_X86_64, sys_bpf, NULL, 0};

/** Register bpf(2), the groups' program lists and the device policy. */
void device_bpf_start(void)
{
    if (syscall_register(&bpf_def) || cgroup_register(&devbpf_controller) ||
        devfs_set_policy(devbpf_policy)) {
        k_panic("devbpf: cannot register");
    }
}
