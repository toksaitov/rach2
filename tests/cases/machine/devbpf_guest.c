/* Exercise the BPF programs of a cgroup, of devices and of packets, a
 * socket's filter, and their maps in a disposable RAM boot and power off. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG  "/sys/fs/cgroup"
#define CTR CG "/ctr"
#define SUB CTR "/sub"

/* bpf(2)'s commands, types and flags, from <linux/bpf.h>. */
#define BPF_PROG_LOAD          5
#define BPF_PROG_ATTACH        8
#define BPF_PROG_DETACH        9
#define BPF_PROG_GET_NEXT_ID   11
#define BPF_PROG_GET_FD_BY_ID  13
#define BPF_OBJ_GET_INFO_BY_FD 15
#define BPF_PROG_QUERY         16
#define BPF_MAP_CREATE         0
#define BPF_MAP_LOOKUP_ELEM    1
#define BPF_MAP_UPDATE_ELEM    2
#define BPF_MAP_DELETE_ELEM    3
#define MAP_HASH               1
#define MAP_ARRAY              2
#define MAP_LPM                11
#define MAP_NO_PREALLOC        1
#define MAP_NOEXIST            1
#define MAP_EXIST              2
#define BPF_INET_INGRESS       0
#define BPF_INET_EGRESS        1
#define TYPE_SOCKET_FILTER     1
#define TYPE_CGROUP_SKB        8
#define TYPE_CGROUP_DEVICE     15
#define BPF_CGROUP_DEVICE      6
#define F_ALLOW_OVERRIDE       1
#define F_ALLOW_MULTI          2
#define F_REPLACE              4
#define F_QUERY_EFFECTIVE      1

/* The socket options of a filter, from <asm-generic/socket.h>:
 * SO_GET_FILTER, SO_DETACH_BPF and SO_ATTACH_BPF. */
#define OPT_GET_FILTER 26
#define OPT_DETACH_BPF 27
#define OPT_ATTACH_BPF 50

/* What a probe could open: bit 0 for /dev/null and bit 1 for /dev/zero. */
#define CAN_NULL 1
#define CAN_ZERO 2

struct insn {
    uint8_t code;
    uint8_t regs;
    int16_t off;
    int32_t imm;
};

#define I(code, dst, src, off, imm) {(code), (uint8_t)((dst) | (src) << 4), (off), (imm)}

/* The opcodes the programs use, as runc and systemd emit them. */
#define LDXW   0x61
#define AND32K 0x54
#define RSH32K 0x74
#define MOV32X 0xbc
#define MOV32K 0xb4
#define MOV64K 0xb7
#define MOV64X 0xbf
#define JNEK   0x55
#define JNEX   0x5d
#define JA     0x05
#define EXIT   0x95
#define STXW   0x63
#define CALL   0x85
#define LDDW   0x18
#define STW    0x62
#define XADDDW 0xdb
#define ADD64K 0x07
#define OR32K  0x44
#define JEQK   0x15
#define JGEK   0x35
#define LDABSW 0x20

struct load_attr {
    uint32_t type, cnt;
    uint64_t insns, license;
    uint32_t log_level, log_size;
    uint64_t log_buf;
    uint32_t kern_version, flags;
    char name[16];
};

struct attach_attr {
    uint32_t target, prog, type, flags, replace, relative;
    uint64_t revision;
};

struct query_attr {
    uint32_t target, type, qflags, aflags;
    uint64_t ids;
    uint32_t cnt, pad;
    uint64_t pflags, link_ids, link_flags, revision;
};

struct map_attr {
    uint32_t type, key, value, entries, flags, rest[7];
};

struct elem_attr {
    uint32_t fd, pad;
    uint64_t key, value, flags;
};

struct id_attr {
    uint32_t id, next, open_flags, token;
};

struct info_attr {
    uint32_t fd, len;
    uint64_t info;
};

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "DEVBPF FAIL: %s: %s\n", what, strerror(error));
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Call bpf(2). Return its result, or the negative errno. */
static long bpf(int cmd, void *attr, unsigned int size)
{
    long rc = syscall(SYS_bpf, cmd, attr, size);

    return rc < 0 ? -errno : rc;
}

/** Load a program of the given type. Return its descriptor or the negative
 * errno, with the checker's message in log when given. */
static int load_as(uint32_t type, const struct insn *insns, unsigned int n, char *log,
                   unsigned int cap)
{
    struct load_attr a;

    memset(&a, 0, sizeof(a));
    a.type = type;
    a.cnt = n;
    a.insns = (uintptr_t)insns;
    a.license = (uintptr_t)"MIT";
    if (log) {
        a.log_level = 1;
        a.log_size = cap;
        a.log_buf = (uintptr_t)log;
    }
    strcpy(a.name, "devcheck");
    return (int)bpf(BPF_PROG_LOAD, &a, sizeof(a));
}

/** Load a device program. */
static int load(const struct insn *insns, unsigned int n, char *log, unsigned int cap)
{
    return load_as(TYPE_CGROUP_DEVICE, insns, n, log, cap);
}

/** Load the program runc makes for one rule, "c MAJOR:MINOR rw", with the
 * instructions runc's device filter emits. */
static int load_rule(int major, int minor)
{
    const struct insn p[] = {
        I(LDXW, 2, 1, 0, 0),    I(AND32K, 2, 0, 0, 0xffff), I(LDXW, 3, 1, 0, 0),
        I(RSH32K, 3, 0, 0, 16), I(LDXW, 4, 1, 4, 0),        I(LDXW, 5, 1, 8, 0),
        I(JNEK, 2, 0, 7, 2),    I(MOV32X, 1, 3, 0, 0),      I(AND32K, 1, 0, 0, 6),
        I(JNEX, 1, 3, 4, 0),    I(JNEK, 4, 0, 3, major),    I(JNEK, 5, 0, 2, minor),
        I(MOV32K, 0, 0, 0, 1),  I(EXIT, 0, 0, 0, 0),        I(MOV32K, 0, 0, 0, 0),
        I(EXIT, 0, 0, 0, 0),
    };

    return load(p, sizeof(p) / sizeof(p[0]), NULL, 0);
}

/** Load a program that refuses every device. */
static int load_deny(void)
{
    const struct insn p[] = {I(MOV64K, 0, 0, 0, 0), I(EXIT, 0, 0, 0, 0)};

    return load(p, 2, NULL, 0);
}

/** Open a directory of the cgroup tree. */
static int group_fd(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);

    check(fd >= 0, path);
    return fd;
}

/** Attach or detach a program of an attach type. Return 0 or the negative
 * errno. */
static long attach_as(uint32_t type, int cmd, int group, int prog, unsigned int flags, int replace)
{
    struct attach_attr a;

    memset(&a, 0, sizeof(a));
    a.target = (uint32_t)group;
    a.prog = (uint32_t)prog;
    a.type = type;
    a.flags = flags;
    a.replace = (uint32_t)replace;
    return bpf(cmd, &a, sizeof(a));
}

/** Attach or detach a device program. */
static long attach(int cmd, int group, int prog, unsigned int flags, int replace)
{
    return attach_as(BPF_CGROUP_DEVICE, cmd, group, prog, flags, replace);
}

/** Query a group's programs, as runc does, with room for 64 ids. Return the
 * count, the first id in *first and the attach flags in *flags. */
static int query(int group, unsigned int qflags, uint32_t *first, uint32_t *flags)
{
    struct query_attr a;
    uint32_t ids[64];

    memset(&a, 0, sizeof(a));
    memset(ids, 0, sizeof(ids));
    a.target = (uint32_t)group;
    a.type = BPF_CGROUP_DEVICE;
    a.qflags = qflags;
    a.ids = (uintptr_t)ids;
    a.cnt = 64;
    check(bpf(BPF_PROG_QUERY, &a, sizeof(a)) == 0, "query");
    if (first) {
        *first = ids[0];
    }
    if (flags) {
        *flags = a.aflags;
    }
    return (int)a.cnt;
}

/** What the caller can open now, CAN_ bits; exits 100 on an unexpected
 * error. */
static int can_open(void)
{
    int bits = 0, fd;

    fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        bits |= CAN_NULL;
        close(fd);
    } else if (errno != EPERM) {
        _exit(100);
    }
    fd = open("/dev/zero", O_RDONLY);
    if (fd >= 0) {
        bits |= CAN_ZERO;
        close(fd);
    } else if (errno != EPERM) {
        _exit(101);
    }
    return bits;
}

/**
 * Run a probe in group `path`: a child the parent moves there, which then
 * changes its user to `uid` when it is not 0, and execs this program to
 * probe when `do_exec` is set. Return what it could open.
 */
static int probe(const char *path, uid_t uid, int do_exec)
{
    char procs[128], pid[16];
    int go[2], status, fd;
    pid_t child;
    char c;

    check(pipe(go) == 0, "pipe");
    child = fork();
    check(child >= 0, "fork probe");
    if (child == 0) {
        close(go[1]);
        if (read(go[0], &c, 1) != 1) {
            _exit(102);
        }
        if (uid != 0 && setuid(uid) != 0) {
            _exit(103);
        }
        if (do_exec) {
            execl("/sbin/init", "init", "probe", (char *)NULL);
            _exit(104);
        }
        _exit(can_open());
    }
    close(go[0]);
    snprintf(procs, sizeof(procs), "%s/cgroup.procs", path);
    snprintf(pid, sizeof(pid), "%d\n", (int)child);
    fd = open(procs, O_WRONLY);
    check(fd >= 0 && write(fd, pid, strlen(pid)) == (ssize_t)strlen(pid), "move probe");
    close(fd);
    check(write(go[1], "g", 1) == 1, "start probe");
    close(go[1]);
    check(waitpid(child, &status, 0) == child && WIFEXITED(status), "reap probe");
    check(WEXITSTATUS(status) < 100, "probe error");
    return WEXITSTATUS(status);
}

/** The checker refuses programs it cannot prove safe. */
static void check_refusals(void)
{
    const struct insn back[] = {I(MOV64K, 0, 0, 0, 0), I(JA, 0, 0, -2, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn dead[] = {I(MOV64K, 0, 0, 0, 0), I(EXIT, 0, 0, 0, 0), I(MOV64K, 0, 0, 0, 1),
                                I(EXIT, 0, 0, 0, 0)};
    const struct insn unset[] = {I(EXIT, 0, 0, 0, 0)};
    const struct insn two[] = {I(MOV64K, 0, 0, 0, 2), I(EXIT, 0, 0, 0, 0)};
    const struct insn wild[] = {I(LDXW, 0, 2, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn past[] = {I(LDXW, 0, 1, 12, 0), I(AND32K, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn store[] = {I(MOV64K, 0, 0, 0, 0), I(STXW, 1, 0, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn call[] = {I(CALL, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn leak[] = {I(MOV64X, 0, 1, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn open_end[] = {I(MOV64K, 0, 0, 0, 0)};
    const struct insn sel[] = {I(LDXW, 2, 1, 0, 0), I(JNEK, 2, 0, 1, 0), I(MOV64K, 0, 0, 0, 2),
                               I(EXIT, 0, 0, 0, 0)};
    struct load_attr a;
    char log[128];

    check(load(back, 3, NULL, 0) == -EINVAL, "refuse a back jump");
    check(load(dead, 4, NULL, 0) == -EINVAL, "refuse an unreachable instruction");
    check(load(unset, 1, NULL, 0) == -EACCES, "refuse an unset R0");
    check(load(two, 2, NULL, 0) == -EINVAL, "refuse a return of 2");
    check(load(wild, 2, NULL, 0) == -EACCES, "refuse a load through an unset register");
    check(load(past, 3, NULL, 0) == -EACCES, "refuse a load past the context");
    check(load(store, 3, NULL, 0) == -EACCES, "refuse a store to the context");
    check(load(call, 2, NULL, 0) == -EACCES, "refuse a lookup in other than a map");
    check(load(leak, 2, NULL, 0) == -EACCES, "refuse a return of the context");
    check(load(open_end, 1, NULL, 0) == -EINVAL, "refuse a program without an exit");
    check(load(sel, 4, NULL, 0) == -EACCES, "refuse an unset R0 on one path");
    memset(log, 'x', sizeof(log));
    check(load(two, 2, log, sizeof(log)) == -EINVAL && strncmp(log, "insn 1: ", 8) == 0 &&
              memchr(log, 0, sizeof(log)) != NULL,
          "write the reason to the log");
    memset(&a, 0, sizeof(a));
    a.type = 3;
    a.cnt = 2;
    a.insns = (uintptr_t)two;
    a.license = (uintptr_t)"GPL";
    check(bpf(BPF_PROG_LOAD, &a, sizeof(a)) == -EINVAL, "refuse another program type");
}

/** Make a map. Return its descriptor or the negative errno. */
static int map_make(uint32_t type, uint32_t key, uint32_t entries, uint32_t flags)
{
    struct map_attr a;

    memset(&a, 0, sizeof(a));
    a.type = type;
    a.key = key;
    a.value = 8;
    a.entries = entries;
    a.flags = flags;
    return (int)bpf(BPF_MAP_CREATE, &a, sizeof(a));
}

/** Look a key up in a map, or update it. Return 0 or the negative errno. */
static long elem(int cmd, int map, const void *key, uint64_t *value, uint64_t flags)
{
    struct elem_attr a;

    memset(&a, 0, sizeof(a));
    a.fd = (uint32_t)map;
    a.key = (uintptr_t)key;
    a.value = (uintptr_t)value;
    a.flags = flags;
    return bpf(cmd, &a, sizeof(a));
}

/** A trie's key: the first `bits` bits of an IPv4 address. */
struct prefix {
    uint32_t bits;
    uint8_t addr[4];
};

/** Give a prefix of a trie a value. Return 0 or the negative errno. */
static long prefix_put(int map, uint32_t bits, uint32_t addr, uint64_t value, uint64_t flags)
{
    struct prefix key;

    addr = htonl(addr);
    key.bits = bits;
    memcpy(key.addr, &addr, 4);
    return elem(BPF_MAP_UPDATE_ELEM, map, &key, &value, flags);
}

/** The value of the longest prefix of an address in a trie, or the negative
 * errno. */
static long prefix_get(int map, uint32_t addr)
{
    struct prefix key;
    uint64_t value = 0;
    long rc;

    addr = htonl(addr);
    key.bits = 32;
    memcpy(key.addr, &addr, 4);
    rc = elem(BPF_MAP_LOOKUP_ELEM, map, &key, &value, 0);
    return rc ? rc : (long)value;
}

/** A hash keeps the keys it has room for, each with its value, until one
 * is deleted. */
static void check_hash(void)
{
    uint32_t first = 0x0a000001, second = 0x0a000002, third = 0x0a000003;
    uint64_t value = 5;
    int hash;

    check(map_make(MAP_HASH, 0, 2, 0) == -EINVAL, "refuse a hash with no key");
    hash = map_make(MAP_HASH, 4, 2, 0);
    check(hash >= 0, "make a hash");
    check(elem(BPF_MAP_LOOKUP_ELEM, hash, &first, &value, 0) == -ENOENT,
          "an empty hash has no key");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &first, &value, MAP_EXIST) == -ENOENT,
          "refuse to change a key the hash has not");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &first, &value, MAP_NOEXIST) == 0, "add a key");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &first, &value, MAP_NOEXIST) == -EEXIST,
          "refuse to add a key twice");
    value = 6;
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &second, &value, 0) == 0, "add a second key");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &third, &value, 0) == -E2BIG,
          "refuse a key past the hash's room");
    value = 0;
    check(elem(BPF_MAP_LOOKUP_ELEM, hash, &first, &value, 0) == 0 && value == 5,
          "read the first key's value");
    check(elem(BPF_MAP_DELETE_ELEM, hash, &first, NULL, 0) == 0, "delete a key");
    check(elem(BPF_MAP_DELETE_ELEM, hash, &first, NULL, 0) == -ENOENT,
          "a second delete finds none");
    check(elem(BPF_MAP_LOOKUP_ELEM, hash, &second, &value, 0) == 0 && value == 6,
          "the other key keeps its value");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &third, &value, MAP_NOEXIST) == 0,
          "add a key in the room a delete made");
    close(hash);
}

/** An array keeps its values, a hash its keys, and a trie answers with its
 * longest prefix. */
static void check_maps(void)
{
    uint32_t index = 1;
    uint64_t value = 7;
    int array, trie;

    check(map_make(3, 4, 2, 0) == -EINVAL, "refuse a map of another type");
    check(map_make(MAP_ARRAY, 8, 2, 0) == -EINVAL, "refuse an array with a long key");
    check(map_make(MAP_LPM, 8, 2, 0) == -EINVAL, "refuse a trie without its flag");
    array = map_make(MAP_ARRAY, 4, 2, 0);
    check(array >= 0, "make an array");
    check(elem(BPF_MAP_LOOKUP_ELEM, array, &index, &value, 0) == 0 && value == 0,
          "an array starts with zeros");
    value = 0x1122334455667788ull;
    check(elem(BPF_MAP_UPDATE_ELEM, array, &index, &value, 0) == 0, "update an array");
    check(elem(BPF_MAP_UPDATE_ELEM, array, &index, &value, MAP_NOEXIST) == -EEXIST,
          "an array's entries exist");
    value = 0;
    check(elem(BPF_MAP_LOOKUP_ELEM, array, &index, &value, 0) == 0 &&
              value == 0x1122334455667788ull,
          "read an array's value back");
    index = 2;
    check(elem(BPF_MAP_LOOKUP_ELEM, array, &index, &value, 0) == -ENOENT, "look past an array");
    check(elem(BPF_MAP_UPDATE_ELEM, array, &index, &value, 0) == -E2BIG, "write past an array");
    check(elem(BPF_MAP_DELETE_ELEM, array, &index, NULL, 0) == -EINVAL,
          "an array's entries cannot be deleted");
    close(array);
    check_hash();

    trie = map_make(MAP_LPM, 8, 6, MAP_NO_PREALLOC);
    check(trie >= 0, "make a trie");
    check(prefix_get(trie, 0x0a010203) == -ENOENT, "an empty trie has no prefix");
    check(prefix_put(trie, 24, 0x0a010200, 24, 0) == 0 &&
              prefix_put(trie, 8, 0x0a000000, 8, 0) == 0 &&
              prefix_put(trie, 16, 0x0a010000, 16, 0) == 0 &&
              prefix_put(trie, 32, 0x0a010203, 32, 0) == 0 &&
              prefix_put(trie, 9, 0xc0800000, 9, 0) == 0,
          "add prefixes in no order");
    check(prefix_get(trie, 0x0a010203) == 32 && prefix_get(trie, 0x0a010204) == 24 &&
              prefix_get(trie, 0x0a010304) == 16 && prefix_get(trie, 0x0a020304) == 8 &&
              prefix_get(trie, 0xc0ffffff) == 9,
          "find the longest prefix");
    check(prefix_get(trie, 0xc07fffff) == -ENOENT && prefix_get(trie, 0x0b000000) == -ENOENT,
          "find no prefix");
    check(prefix_put(trie, 8, 0x0a000000, 88, MAP_NOEXIST) == -EEXIST &&
              prefix_put(trie, 7, 0x0a000000, 7, MAP_EXIST) == -ENOENT &&
              prefix_put(trie, 33, 0x0a000000, 7, 0) == -EINVAL,
          "refuse an update");
    check(prefix_put(trie, 8, 0x0a000000, 88, MAP_EXIST) == 0 && prefix_get(trie, 0x0a020304) == 88,
          "change a prefix's value");
    check(prefix_put(trie, 0, 0, 1, 0) == 0 && prefix_get(trie, 0x0b000000) == 1,
          "add the default");
    check(prefix_put(trie, 20, 0x0a000000, 20, 0) == -ENOSPC, "fill the trie");
    close(trie);
}

/**
 * Load systemd's packet filter: refuse a packet whose address at `off` of
 * the IPv4 header is in `trie`, and count in `array` the packets and bytes
 * of the others.
 */
static int load_filter(int trie, int array, int off)
{
    const struct insn p[] = {
        I(MOV64X, 6, 1, 0, 0),     I(LDXW, 7, 6, 16, 0),   I(MOV32K, 8, 0, 0, 0),
        I(JNEK, 7, 0, 14, 0x0008), I(MOV64X, 1, 6, 0, 0),  I(MOV32K, 2, 0, 0, off),
        I(MOV64X, 3, 10, 0, 0),    I(ADD64K, 3, 0, 0, -4), I(MOV32K, 4, 0, 0, 4),
        I(CALL, 0, 0, 0, 26),      I(LDDW, 1, 1, 0, trie), I(0, 0, 0, 0, 0),
        I(MOV64X, 2, 10, 0, 0),    I(ADD64K, 2, 0, 0, -8), I(STW, 2, 0, 0, 32),
        I(CALL, 0, 0, 0, 1),       I(JEQK, 0, 0, 1, 0),    I(OR32K, 8, 0, 0, 2),
        I(MOV64K, 0, 0, 0, 1),     I(JNEK, 8, 0, 1, 2),    I(MOV64K, 0, 0, 0, 0),
        I(JEQK, 0, 0, 21, 0),      I(MOV64K, 0, 0, 0, 0),  I(STXW, 10, 0, -4, 0),
        I(MOV64X, 2, 10, 0, 0),    I(ADD64K, 2, 0, 0, -4), I(LDDW, 1, 1, 0, array),
        I(0, 0, 0, 0, 0),          I(CALL, 0, 0, 0, 1),    I(JEQK, 0, 0, 2, 0),
        I(MOV64K, 1, 0, 0, 1),     I(XADDDW, 0, 1, 0, 0),  I(MOV64K, 0, 0, 0, 1),
        I(STXW, 10, 0, -4, 0),     I(MOV64X, 2, 10, 0, 0), I(ADD64K, 2, 0, 0, -4),
        I(LDDW, 1, 1, 0, array),   I(0, 0, 0, 0, 0),       I(CALL, 0, 0, 0, 1),
        I(JEQK, 0, 0, 2, 0),       I(LDXW, 1, 6, 0, 0),    I(XADDDW, 0, 1, 0, 0),
        I(MOV64K, 0, 0, 0, 1),     I(EXIT, 0, 0, 0, 0),
    };

    return load_as(TYPE_CGROUP_SKB, p, sizeof(p) / sizeof(p[0]), NULL, 0);
}

/** The checker refuses a program of packets that misuses a map or the
 * stack. */
static void check_map_refusals(int array)
{
    const struct insn unproved[] = {
        I(STW, 10, 0, -4, 0),    I(MOV64X, 2, 10, 0, 0), I(ADD64K, 2, 0, 0, -4),
        I(LDDW, 1, 1, 0, array), I(0, 0, 0, 0, 0),       I(CALL, 0, 0, 0, 1),
        I(LDXW, 1, 0, 0, 0),     I(MOV64K, 0, 0, 0, 1),  I(EXIT, 0, 0, 0, 0)};
    const struct insn unwritten[] = {
        I(MOV64X, 2, 10, 0, 0), I(ADD64K, 2, 0, 0, -4), I(LDDW, 1, 1, 0, array), I(0, 0, 0, 0, 0),
        I(CALL, 0, 0, 0, 1),    I(MOV64K, 0, 0, 0, 1),  I(EXIT, 0, 0, 0, 0)};
    const struct insn past[] = {I(STW, 10, 0, -4, 0),   I(MOV64X, 2, 10, 0, 0),
                                I(ADD64K, 2, 0, 0, -4), I(LDDW, 1, 1, 0, array),
                                I(0, 0, 0, 0, 0),       I(CALL, 0, 0, 0, 1),
                                I(JEQK, 0, 0, 1, 0),    I(LDXW, 1, 0, 8, 0),
                                I(MOV64K, 0, 0, 0, 1),  I(EXIT, 0, 0, 0, 0)};
    const struct insn below[] = {I(STW, 10, 0, -516, 0), I(MOV64K, 0, 0, 0, 1),
                                 I(EXIT, 0, 0, 0, 0)};
    const struct insn above[] = {I(STW, 10, 0, 0, 0), I(MOV64K, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn middle[] = {I(MOV64K, 0, 0, 0, 1), I(JEQK, 0, 0, 1, 1), I(LDDW, 1, 0, 0, 5),
                                  I(0, 0, 0, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn no_map[] = {I(LDDW, 1, 1, 0, 0), I(0, 0, 0, 0, 0), I(MOV64K, 0, 0, 0, 1),
                                  I(EXIT, 0, 0, 0, 0)};

    check(load_as(TYPE_CGROUP_SKB, unproved, 9, NULL, 0) == -EACCES,
          "refuse a lookup's answer not compared with 0");
    check(load_as(TYPE_CGROUP_SKB, unwritten, 7, NULL, 0) == -EACCES, "refuse a key not written");
    check(load_as(TYPE_CGROUP_SKB, past, 10, NULL, 0) == -EACCES, "refuse a load past a value");
    check(load_as(TYPE_CGROUP_SKB, below, 3, NULL, 0) == -EACCES, "refuse a store below the stack");
    check(load_as(TYPE_CGROUP_SKB, above, 3, NULL, 0) == -EACCES, "refuse a store above the stack");
    check(load_as(TYPE_CGROUP_SKB, middle, 5, NULL, 0) == -EINVAL, "refuse a jump into a constant");
    check(load_as(TYPE_CGROUP_SKB, no_map, 4, NULL, 0) == -EINVAL, "refuse a map that is a file");
}

/** Send one byte by UDP from `from` to `to`, both in 127/8, at `port`. Return
 * 0 or the negative errno. */
static int send_udp(uint32_t from, uint32_t to, uint16_t port)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), rc = 0;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(from);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        return -errno;
    }
    a.sin_addr.s_addr = htonl(to);
    a.sin_port = port;
    if (sendto(fd, "x", 1, 0, (struct sockaddr *)&a, sizeof(a)) != 1) {
        rc = -errno;
    }
    close(fd);
    return rc;
}

/** In the group the programs judge: send past the filter, then make a
 * socket, whose port goes to `out`, and report who sent what reached it. */
static int packet_child(int in, int out)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int fd;
    char c;

    if (read(in, &c, 1) != 1) {
        return 2;
    }
    if (send_udp(0x7f000001, 0x7f000002, htons(9)) != -EPERM) {
        return 3;
    }
    if (send_udp(0x7f000001, 0x7f000001, htons(9)) != 0) {
        return 4;
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, len) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &len) != 0 || write(out, &a.sin_port, 2) != 2) {
        return 5;
    }
    if (recvfrom(fd, &c, 1, 0, (struct sockaddr *)&a, &len) != 1) {
        return 6;
    }
    return a.sin_addr.s_addr == htonl(0x7f000003) ? 0 : 7;
}

/** The packets of a group's sockets are judged and counted by its programs,
 * and those of other groups are not. */
static void check_packets(int group)
{
    int trie = map_make(MAP_LPM, 8, 4, MAP_NO_PREALLOC), sent = map_make(MAP_ARRAY, 4, 2, 0);
    int got = map_make(MAP_ARRAY, 4, 2, 0), egress, ingress, down[2], up[2], fd, status;
    uint32_t packets = 0, bytes = 1;
    uint64_t value;
    uint16_t port;
    char pid[16];
    pid_t child;

    check(trie >= 0 && sent >= 0 && got >= 0, "make the filter's maps");
    check_map_refusals(sent);
    check(prefix_put(trie, 32, 0x7f000002, 1, 0) == 0, "deny 127.0.0.2");
    egress = load_filter(trie, sent, 16);
    ingress = load_filter(trie, got, 12);
    check(egress >= 0 && ingress >= 0, "load systemd's filter");
    check(attach(BPF_PROG_ATTACH, group, egress, F_ALLOW_MULTI, -1) == -EINVAL,
          "refuse a packet program for devices");
    check(attach_as(BPF_INET_EGRESS, BPF_PROG_ATTACH, group, egress, F_ALLOW_MULTI, -1) == 0 &&
              attach_as(BPF_INET_INGRESS, BPF_PROG_ATTACH, group, ingress, F_ALLOW_MULTI, -1) == 0,
          "attach the filter");
    close(trie);
    check(pipe(down) == 0 && pipe(up) == 0, "pipe");
    child = fork();
    check(child >= 0, "fork the group's process");
    if (child == 0) {
        _exit(packet_child(down[0], up[1]));
    }
    snprintf(pid, sizeof(pid), "%d\n", (int)child);
    fd = open(CTR "/cgroup.procs", O_WRONLY);
    check(fd >= 0 && write(fd, pid, strlen(pid)) == (ssize_t)strlen(pid), "move the process");
    close(fd);
    close(up[1]);
    check(write(down[1], "g", 1) == 1, "start the process");
    if (read(up[0], &port, 2) == 2) {
        check(send_udp(0x7f000002, 0x7f000001, port) == 0, "the root group sends from 127.0.0.2");
        check(send_udp(0x7f000003, 0x7f000001, port) == 0, "and from 127.0.0.3");
    }
    check(waitpid(child, &status, 0) == child && WIFEXITED(status), "reap the process");
    errno = WEXITSTATUS(status);
    check(errno == 0, "the process sends and receives by the filter");
    check(elem(BPF_MAP_LOOKUP_ELEM, sent, &packets, &value, 0) == 0 && value == 1 &&
              elem(BPF_MAP_LOOKUP_ELEM, sent, &bytes, &value, 0) == 0 && value == 29,
          "count what it sent");
    check(elem(BPF_MAP_LOOKUP_ELEM, got, &packets, &value, 0) == 0 && value == 1 &&
              elem(BPF_MAP_LOOKUP_ELEM, got, &bytes, &value, 0) == 0 && value == 29,
          "count what it was given");
    check(attach_as(BPF_INET_EGRESS, BPF_PROG_DETACH, group, egress, 0, -1) == 0 &&
              attach_as(BPF_INET_INGRESS, BPF_PROG_DETACH, group, ingress, 0, -1) == 0,
          "detach the filter");
    close(down[0]);
    close(down[1]);
    close(up[0]);
    close(egress);
    close(ingress);
    close(sent);
    close(got);
}

/**
 * Load a socket's filter as NetworkManager's n-acd loads its own: keep the
 * UDP header and two bytes of a datagram whose first word of payload, read
 * by BPF_LD_ABS, is a key of `hash`, and drop the rest.
 */
static int load_sock_filter(int hash)
{
    const struct insn p[] = {
        I(MOV64X, 6, 1, 0, 0),  I(LDXW, 0, 6, 0, 0),    I(JGEK, 0, 0, 2, 12),
        I(MOV64K, 0, 0, 0, 0),  I(EXIT, 0, 0, 0, 0),    I(LDABSW, 0, 0, 0, 8),
        I(STXW, 10, 0, -4, 0),  I(MOV64X, 2, 10, 0, 0), I(ADD64K, 2, 0, 0, -4),
        I(LDDW, 1, 1, 0, hash), I(0, 0, 0, 0, 0),       I(CALL, 0, 0, 0, 1),
        I(JNEK, 0, 0, 2, 0),    I(MOV64K, 0, 0, 0, 0),  I(EXIT, 0, 0, 0, 0),
        I(MOV64K, 0, 0, 0, 10), I(EXIT, 0, 0, 0, 0),
    };

    return load_as(TYPE_SOCKET_FILTER, p, sizeof(p) / sizeof(p[0]), NULL, 0);
}

/** Send `word`, in network order, and three bytes more by UDP to `port` of
 * 127.0.0.1. */
static void send_word(uint16_t port, uint32_t word)
{
    struct sockaddr_in a;
    char data[8] = "....pad";
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    word = htonl(word);
    memcpy(data, &word, 4);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001);
    a.sin_port = port;
    check(fd >= 0 && sendto(fd, data, 7, 0, (struct sockaddr *)&a, sizeof(a)) == 7,
          "send to the filtered socket");
    close(fd);
}

/** Receive the next datagram that passed the filter of `fd`: its length,
 * with its first byte in `*first`. */
static long next_datagram(int fd, unsigned char *first)
{
    unsigned char buf[16];
    long got = recv(fd, buf, sizeof(buf), 0);

    check(got > 0, "receive past the filter");
    *first = buf[0];
    return got;
}

/** Attach a filter of the descriptor `prog` to `fd`. Return 0 or the
 * negative errno. */
static int attach_filter(int fd, int prog, socklen_t len)
{
    return setsockopt(fd, SOL_SOCKET, OPT_ATTACH_BPF, &prog, len) == 0 ? 0 : -errno;
}

/** The checker refuses BPF_LD_ABS but in a socket's filter with the context
 * in R6, and a register it clobbered. */
static void check_filter_refusals(void)
{
    const struct insn in_group[] = {I(MOV64X, 6, 1, 0, 0), I(LDABSW, 0, 0, 0, 0),
                                    I(MOV64K, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn no_ctx[] = {I(LDABSW, 0, 0, 0, 0), I(MOV64K, 0, 0, 0, 1),
                                  I(EXIT, 0, 0, 0, 0)};
    const struct insn clobbered[] = {I(MOV64X, 6, 1, 0, 0), I(LDABSW, 0, 0, 0, 0),
                                     I(MOV64X, 0, 1, 0, 0), I(EXIT, 0, 0, 0, 0)};

    check(load_as(TYPE_CGROUP_SKB, in_group, 4, NULL, 0) == -EINVAL,
          "refuse BPF_LD_ABS in a group's program");
    check(load_as(TYPE_SOCKET_FILTER, no_ctx, 3, NULL, 0) == -EINVAL,
          "refuse BPF_LD_ABS without the context in R6");
    check(load_as(TYPE_SOCKET_FILTER, clobbered, 4, NULL, 0) == -EACCES,
          "refuse R1 after BPF_LD_ABS");
}

/** A socket's filter keeps the bytes its program answers of a datagram
 * whose key is in its hash, drops the others, follows the hash's changes,
 * outlives its descriptor and goes with SO_DETACH_BPF. */
static void check_filters(void)
{
    uint32_t a = 0x0a000001, b = 0x0b000001;
    uint64_t one = 1;
    int hash = map_make(MAP_HASH, 4, 8, 0), prog, deny = load_deny(), fd;
    struct sockaddr_in at;
    socklen_t len = sizeof(at);
    unsigned char first;
    char insns[64];

    check_filter_refusals();
    check(hash >= 0 && deny >= 0, "make the filter's hash");
    check(elem(BPF_MAP_UPDATE_ELEM, hash, &a, &one, 0) == 0 &&
              elem(BPF_MAP_UPDATE_ELEM, hash, &b, &one, 0) == 0,
          "fill the hash");
    prog = load_sock_filter(hash);
    check(prog >= 0, "load n-acd's kind of filter");
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(0x7f000001);
    check(fd >= 0 && bind(fd, (struct sockaddr *)&at, len) == 0 &&
              getsockname(fd, (struct sockaddr *)&at, &len) == 0,
          "bind the filtered socket");
    check(attach_filter(fd, hash, sizeof(int)) == -EINVAL &&
              attach_filter(fd, deny, sizeof(int)) == -EINVAL &&
              attach_filter(fd, -1, sizeof(int)) == -EBADF && attach_filter(fd, prog, 2) == -EINVAL,
          "refuse a map, a group's program, no descriptor and a short option");
    check(attach_filter(fd, prog, sizeof(int)) == 0, "attach the filter");
    send_word(at.sin_port, a);
    check(next_datagram(fd, &first) == 2 && first == 0x0a, "keep two bytes of a key's datagram");
    send_word(at.sin_port, 0x0c000001);
    send_word(at.sin_port, b);
    check(next_datagram(fd, &first) == 2 && first == 0x0b, "drop a datagram of no key");
    len = sizeof(insns);
    check(getsockopt(fd, SOL_SOCKET, OPT_GET_FILTER, insns, &len) != 0 && errno == EACCES,
          "an eBPF filter has no classic program to give");
    check(elem(BPF_MAP_DELETE_ELEM, hash, &b, NULL, 0) == 0, "take a key out");
    close(prog);
    send_word(at.sin_port, b);
    send_word(at.sin_port, a);
    check(next_datagram(fd, &first) == 2 && first == 0x0a,
          "the filter follows its hash after its descriptor closed");
    check(setsockopt(fd, SOL_SOCKET, OPT_DETACH_BPF, &one, sizeof(int)) == 0, "detach the filter");
    send_word(at.sin_port, 0x0c000001);
    check(next_datagram(fd, &first) == 7 && first == 0x0c, "a detached socket takes all");
    close(fd);
    close(deny);
    close(hash);
}

/** The maps, the packet programs of the group `ctr` and a socket's filter,
 * each part ended by its line. */
static void check_data(int ctr)
{
    check_maps();
    dprintf(1, "devbpf: maps passed\n");
    check_packets(ctr);
    dprintf(1, "devbpf: packets passed\n");
    check_filters();
    dprintf(1, "devbpf: filters passed\n");
}

/** Check that a child without privilege gets EPERM on load and query. */
static void check_unprivileged(int group)
{
    pid_t child = fork();
    int status;

    check(child >= 0, "fork unprivileged");
    if (child == 0) {
        struct query_attr q;

        if (setuid(1000) != 0) {
            _exit(1);
        }
        memset(&q, 0, sizeof(q));
        q.target = (uint32_t)group;
        q.type = BPF_CGROUP_DEVICE;
        _exit(load_deny() == -EPERM && bpf(BPF_PROG_QUERY, &q, sizeof(q)) == -EPERM ? 0 : 1);
    }
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "refuse an unprivileged caller");
}

/** The program a descriptor names is the one the id finds, and its
 * information is a device program's. */
static void check_ids(uint32_t id)
{
    uint64_t addr;
    struct id_attr ida;
    struct info_attr ia;
    uint8_t info[232];
    struct insn insns[16];
    uint32_t v;
    int fd;

    memset(&ida, 0, sizeof(ida));
    ida.id = id;
    fd = (int)bpf(BPF_PROG_GET_FD_BY_ID, &ida, sizeof(ida));
    check(fd >= 0, "open a program by its id");
    memset(info, 0, sizeof(info));
    v = sizeof(insns);
    memcpy(info + 20, &v, 4);
    addr = (uintptr_t)insns;
    memcpy(info + 32, &addr, sizeof(addr));
    memset(&ia, 0, sizeof(ia));
    ia.fd = (uint32_t)fd;
    ia.len = sizeof(info);
    ia.info = (uintptr_t)info;
    check(bpf(BPF_OBJ_GET_INFO_BY_FD, &ia, sizeof(ia)) == 0, "read a program's information");
    memcpy(&v, info, 4);
    check(v == TYPE_CGROUP_DEVICE, "information gives the type");
    memcpy(&v, info + 4, 4);
    check(v == id, "information gives the id");
    memcpy(&v, info + 20, 4);
    check(v == sizeof(insns) && insns[15].code == EXIT, "information gives the instructions");
    check(strcmp((char *)info + 64, "devcheck") == 0, "information gives the name");
    memset(&ida, 0, sizeof(ida));
    ida.id = id - 1;
    check(bpf(BPF_PROG_GET_NEXT_ID, &ida, sizeof(ida)) == 0 && ida.next == id, "find the next id");
    memset(&ia, 0, sizeof(ia));
    ia.fd = 0;
    ia.len = sizeof(info);
    ia.info = (uintptr_t)info;
    check(bpf(BPF_OBJ_GET_INFO_BY_FD, &ia, sizeof(ia)) == -EINVAL, "refuse information of a file");
    close(fd);
}

int main(int argc, char **argv)
{
    uint32_t id, id2, flags;
    int fd, ctr, sub, rule, zero, deny;

    if (argc > 1 && strcmp(argv[1], "probe") == 0) {
        return can_open();
    }
    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    check_refusals();
    dprintf(1, "devbpf: checker refusals passed\n");

    check(mkdir(CTR, 0755) == 0 && mkdir(SUB, 0755) == 0, "make groups");
    ctr = group_fd(CTR);
    sub = group_fd(SUB);
    check(query(ctr, 0, NULL, &flags) == 0 && flags == 0, "an empty group has no programs");
    check_unprivileged(ctr);
    check_data(ctr);

    /* runc's probe for replacement: a replace descriptor of -1 is EBADF. */
    deny = load_deny();
    check(deny >= 0, "load a program that refuses all");
    check(attach(BPF_PROG_ATTACH, -1, deny, F_ALLOW_MULTI | F_REPLACE, -1) == -EBADF,
          "probe replacement with no group");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_ALLOW_MULTI | F_REPLACE, -1) == -EBADF,
          "probe replacement with no old program");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_REPLACE, -1) == -EINVAL,
          "refuse replacement without multi");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_ALLOW_MULTI | F_ALLOW_OVERRIDE, -1) == -EINVAL,
          "refuse multi with override");
    check(attach(BPF_PROG_ATTACH, 0, deny, F_ALLOW_MULTI, -1) == -EBADF,
          "refuse a target that is no group");
    check(probe(CTR, 0, 0) == (CAN_NULL | CAN_ZERO), "open both without a program");

    rule = load_rule(1, 3);
    check(rule >= 0, "load runc's rule for /dev/null");
    check(attach(BPF_PROG_ATTACH, ctr, rule, F_ALLOW_MULTI, -1) == 0, "attach the rule");
    check(attach(BPF_PROG_ATTACH, ctr, rule, F_ALLOW_MULTI, -1) == -EINVAL,
          "refuse a second attachment of one program");
    check(attach(BPF_PROG_ATTACH, ctr, deny, 0, -1) == -EPERM, "refuse a change of flags");
    check(query(ctr, 0, &id, &flags) == 1 && flags == F_ALLOW_MULTI, "query the rule");
    check_ids(id);
    check(probe(CTR, 0, 0) == CAN_NULL, "refuse /dev/zero by the rule");
    check(probe(CTR, 1000, 1) == CAN_NULL, "refuse /dev/zero after exec and a change of user");
    check(probe(SUB, 0, 0) == CAN_NULL, "a child group inherits the rule");
    check(query(sub, F_QUERY_EFFECTIVE, &id2, NULL) == 1 && id2 == id,
          "the child group's effective program is the parent's");
    check(probe(CG, 0, 0) == (CAN_NULL | CAN_ZERO), "the root is not limited");
    dprintf(1, "devbpf: rule passed\n");

    /* Replace the rule, as runc does on an update, and drop the descriptors:
     * the attachment holds the program. */
    zero = load_rule(1, 5);
    check(zero >= 0, "load the rule for /dev/zero");
    check(attach(BPF_PROG_ATTACH, ctr, zero, F_ALLOW_MULTI | F_REPLACE, rule) == 0,
          "replace the rule");
    check(query(ctr, 0, &id2, NULL) == 1 && id2 != id, "the new rule replaced the old");
    close(rule);
    check(probe(CTR, 0, 0) == CAN_ZERO, "refuse /dev/null after the replacement");
    check(probe(CTR, 1000, 1) == CAN_ZERO, "the replacement holds after exec and a new user");
    dprintf(1, "devbpf: replacement passed\n");

    /* A child group's own program adds to the parent's. */
    check(attach(BPF_PROG_ATTACH, sub, deny, F_ALLOW_MULTI, -1) == 0, "attach to the child");
    check(query(sub, F_QUERY_EFFECTIVE, NULL, NULL) == 2, "two effective programs in the child");
    check(probe(SUB, 0, 0) == 0, "the child's program refuses all");
    check(probe(CTR, 0, 0) == CAN_ZERO, "the child's program leaves the parent alone");
    dprintf(1, "devbpf: child passed\n");

    /* Detach as systemd does. */
    check(attach(BPF_PROG_DETACH, ctr, zero, 0, -1) == 0, "detach the rule");
    check(attach(BPF_PROG_DETACH, ctr, zero, 0, -1) == -ENOENT, "a second detach finds none");
    check(query(ctr, 0, NULL, NULL) == 0, "the parent has no programs");
    check(probe(CTR, 0, 0) == (CAN_NULL | CAN_ZERO), "open both after the detach");
    check(probe(SUB, 0, 0) == 0, "the child still refuses all");
    check(attach(BPF_PROG_DETACH, sub, deny, 0, -1) == 0, "detach from the child");
    check(probe(SUB, 0, 0) == (CAN_NULL | CAN_ZERO), "open both in the emptied child");

    /* A group holding one program without override admits none below. */
    check(attach(BPF_PROG_ATTACH, ctr, deny, 0, -1) == 0, "attach without flags");
    check(attach(BPF_PROG_ATTACH, sub, zero, F_ALLOW_MULTI, -1) == -EPERM,
          "refuse an attachment below one without override");
    check(attach(BPF_PROG_DETACH, ctr, -1, 0, -1) == 0, "detach the lone program by no name");
    close(zero);
    close(deny);
    close(sub);
    close(ctr);
    check(rmdir(SUB) == 0 && rmdir(CTR) == 0, "remove the groups");
    dprintf(1, "DEVBPF OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
