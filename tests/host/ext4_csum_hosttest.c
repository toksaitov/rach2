/*
 * ext4_csum_hosttest.c: the superblock, the group descriptors, the checksums
 * and the map of the volume's own blocks of the ext2 driver on ext4 volumes
 * (rach2/sys/fs/ext2_super.c, ext2_meta.c, ext4_csum.c), which the host's
 * mke2fs makes.
 *
 * host-tools: mke2fs e2fsck debugfs dumpe2fs
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/ext2_volume_host.c
 * host-deps: tests/host/compat/sparse_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_seek.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * host-deps: rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/work_one.c
 * host-deps: rach2/sys/fs/ext2_sync.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext2_refused.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/jbd2_abort_host.c
 * host-deps: tests/host/compat/filemap_none.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * made: a volume with each feature alone and with all together, of blocks of 1
 * and 4 KiB, is mounted, and what the driver has of it is held against what
 * dumpe2fs and debugfs say: the counts, each group's descriptor, whether each
 * block of the volume may be a file's, and the files' bytes.
 *
 * broken: one volume for each number the mount or a read judges, with that
 * number changed and the checksums made right again, or with a checksum alone
 * changed; the driver must refuse the mount, only read the volume, or refuse
 * the file, and say why.
 *
 * attributes: a value that debugfs put in a block of attributes is read, and
 * refused once a byte of it has changed under the block's checksum.
 *
 * large: sparse volumes at 16 TiB and past it, where a block's number has more
 * than 32 bits.
 *
 * Each group runs alone with --NAME-only. The test includes no hosted header,
 * as ext2_hosttest.c does not.
 */
#include "ext2_volume_host.h"
#include "command_host.h"
#include "fixdir_host.h"
#include "sparse_host.h"

extern int sscanf(const char *s, const char *fmt, ...);
extern char *strchr(const char *s, int c);

/* ---- the volumes ---- */

/* What mke2fs makes: the block size, the features beside `none`, the blocks of
 * a group, the groups of a flexible one, the extended options, or NULL, and the
 * size in MiB. */
struct shape {
    const char *name;
    int block;
    const char *features;
    int group, flex;
    const char *extended;
    int mib;
};

/* The features of a plain volume with a journal, and those that mke2fs 1.47
 * gives an ext4 volume by default. */
#define PLAIN "has_journal,ext_attr,dir_index,filetype,sparse_super,large_file"
#define ALL                                                                             \
    PLAIN ",extent,huge_file,flex_bg,metadata_csum,metadata_csum_seed,64bit,dir_nlink," \
          "extra_isize,orphan_file"

static const struct shape shapes[] = {
    {"plain", 4096, PLAIN, 512, 0, 0, 16},
    {"extent", 4096, PLAIN ",extent", 512, 0, 0, 16},
    {"64bit", 4096, PLAIN ",64bit,extent", 512, 0, 0, 16},
    {"64bit 1K", 1024, PLAIN ",64bit,extent", 1024, 0, 0, 12},
    {"desc 128", 1024, PLAIN ",64bit,extent", 1024, 0, "desc-size=128", 12},
    {"desc 1024", 1024, PLAIN ",64bit,extent", 1024, 0, "desc-size=1024", 12},
    {"flex_bg", 4096, PLAIN ",flex_bg", 512, 4, 0, 16},
    {"flex_bg 1K", 1024, PLAIN ",flex_bg,resize_inode", 512, 2, 0, 12},
    {"resize_inode", 4096, PLAIN ",resize_inode", 512, 0, 0, 16},
    {"huge_file", 4096, PLAIN ",huge_file", 512, 0, 0, 16},
    {"extra_isize", 4096, PLAIN ",extra_isize,dir_nlink", 512, 0, 0, 16},
    {"metadata_csum", 4096, PLAIN ",extent,metadata_csum", 512, 0, 0, 16},
    {"csum 1K", 1024, PLAIN ",extent,metadata_csum", 1024, 0, 0, 12},
    {"csum seed", 4096, PLAIN ",extent,metadata_csum,metadata_csum_seed", 512, 0, 0, 16},
    {"uninit_bg", 4096, PLAIN ",extent,uninit_bg", 512, 0, 0, 16},
    {"uninit_bg 1K", 1024, PLAIN ",extent,uninit_bg,64bit,flex_bg", 1024, 4, "desc-size=128", 12},
    {"orphan_file", 4096, PLAIN ",extent,metadata_csum,orphan_file", 512, 0, 0, 16},
    {"no sparse_super", 1024, "has_journal,filetype,extent,64bit", 1024, 0, 0, 12},
    {"sparse_super2", 4096, "has_journal,filetype,extent,sparse_super2", 512, 0, 0, 16},
    {"sparse_super2, one", 4096, ALL ",sparse_super2", 512, 4, "num_backup_sb=1", 16},
    {"all", 4096, ALL, 512, 4, 0, 16},
    {"all, resize_inode", 4096, ALL ",resize_inode", 512, 16, 0, 16},
    {"all 1K", 1024, ALL ",resize_inode", 1024, 4, 0, 12},
    {"all 2K", 2048, ALL, 1024, 8, 0, 12},
    {"bigalloc", 4096, PLAIN ",extent,bigalloc", 0, 0, 0, 64},
};
#define SHAPES ((int)(sizeof(shapes) / sizeof(shapes[0])))
#define MADE   (SHAPES - 1) /* those before "bigalloc", whose clusters dumpe2fs counts */

static const char *volume_path;

/** Run mke2fs for the shape `s` of `size` on `path`. */
static void shape_make(const struct shape *s, const char *path, const char *size)
{
    char bs[16], per[16], flex[16], features[320], out[2048];
    const char *argv[32];
    int n = 0;

    snprintf(bs, sizeof(bs), "%d", s->block);
    snprintf(per, sizeof(per), "%d", s->group);
    snprintf(flex, sizeof(flex), "%d", s->flex);
    snprintf(features, sizeof(features), "none,%s", s->features);
    argv[n++] = host_tool_path("mke2fs");
    argv[n++] = "-qF";
    argv[n++] = "-text4";
    argv[n++] = "-I256";
    argv[n++] = "-O";
    argv[n++] = features;
    argv[n++] = "-b";
    argv[n++] = bs;
    argv[n++] = "-d";
    argv[n++] = fix_path("tree");
    if (s->group) {
        argv[n++] = "-g";
        argv[n++] = per;
        argv[n++] = "-N512";
    }
    if (s->flex) {
        argv[n++] = "-G";
        argv[n++] = flex;
    }
    if (s->extended) {
        argv[n++] = "-E";
        argv[n++] = s->extended;
    }
    argv[n++] = path;
    argv[n++] = size;
    argv[n] = 0;
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext4_csum_hosttest: mke2fs failed for %s: %s\n", s->name, out);
        exit(1);
    }
}

/** A volume of the shape `s` in new memory, which becomes the size of the disk
 * and stays in `volume_path`. */
static uint8_t *volume_of(const struct shape *s)
{
    char size[16];
    uint8_t *v;

    snprintf(size, sizeof(size), "%dM", s->mib);
    remove(volume_path);
    shape_make(s, volume_path, size);
    v = file_read(volume_path, &disk_bytes);
    free(disk);
    disk = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    return v;
}

/** The shape called `name`. */
static const struct shape *shape_named(const char *name)
{
    int i;

    for (i = 0; i < SHAPES && strcmp(shapes[i].name, name) != 0; i++) {
    }
    if (i == SHAPES) {
        printf("ext4_csum_hosttest: no shape %s\n", name);
        exit(1);
    }
    return &shapes[i];
}

/** Mount what is on the disk as ext4 with `flags`: the driver's answer, with
 * `em` its record or NULL. */
static int disk_mount(uint32_t flags)
{
    int rc;

    records[0] = 0;
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_ext4_type;
    mnt.dev = &dev;
    mnt.flags = flags;
    rc = vfs_ext4_type.mount(&mnt, &dev, flags, "errors=continue");
    em = rc == 0 ? mnt.priv : 0;
    return rc;
}

/** End `disk_mount`. */
static void disk_unmount(void)
{
    if (em) {
        (void)OPS->prepare_unmount(&mnt);
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
        em = 0;
    }
}

/** The words of the tool `argv` about the volume, in memory of its own. */
static char *tool_says(const char *const argv[], unsigned long room)
{
    char *said = memory(room);

    if (host_command(argv, 0, fix_path("tool.err"), said, room) != 0) {
        printf("ext4_csum_hosttest: %s failed\n", argv[0]);
        exit(1);
    }
    return said;
}

/** debugfs's answer to `request` about the volume at `volume_path`. */
static char *debugfs_says(const char *request)
{
    const char *argv[] = {host_tool_path("debugfs"), "-R", request, volume_path, 0};

    return tool_says(argv, 1u << 20);
}

/* ---- the tree ---- */

#define FILES 6
static const uint32_t sizes[FILES] = {0, 1, 5000, 70000, 300000, 900000};

/** Byte `at` of file `f`. */
static uint8_t file_byte(int f, uint32_t at)
{
    return (uint8_t)(at * 7 + at / 251 + (uint32_t)f * 31);
}

/** Make the tree each volume holds: the files, a directory and two links. */
static void tree_make(void)
{
    static uint8_t bytes[900000];
    char path[256], target[200];
    uint32_t i;
    int f, rc;

    mkdir(fix_path("tree"), 0755);
    for (f = 0; f < FILES; f++) {
        void *to;

        for (i = 0; i < sizes[f]; i++) {
            bytes[i] = file_byte(f, i);
        }
        snprintf(path, sizeof(path), "%s/f%d", fix_path("tree"), f);
        to = fopen(path, "wb");
        if (!to || fwrite(bytes, 1, sizes[f], to) != sizes[f] || fclose(to) != 0) {
            printf("ext4_csum_hosttest: the tree was not made\n");
            exit(1);
        }
    }
    memset(target, 'x', sizeof(target));
    target[sizeof(target) - 1] = 0;
    snprintf(path, sizeof(path), "%s/slow", fix_path("tree"));
    rc = symlink(target, path);
    snprintf(path, sizeof(path), "%s/fast", fix_path("tree"));
    rc |= symlink("f1", path);
    snprintf(path, sizeof(path), "%s/dir", fix_path("tree"));
    if (rc != 0 || mkdir(path, 0755) != 0) {
        printf("ext4_csum_hosttest: the tree was not made\n");
        exit(1);
    }
}

/** The node of the name `name` in the root, held, or NULL with the error in
 * `*rc`. */
static struct ext2_node *file_hold(const char *name, int *rc)
{
    void *n = 0;

    *rc = OPS->lookup(&mnt, mnt.root, name, &n);
    return *rc == 0 ? n : 0;
}

/** Read file `f` whole by the driver: 0 with its bytes right, 1 for wrong ones,
 * or the driver's error. */
static int file_wrong(int f)
{
    static uint8_t got[1000000];
    char name[8];
    struct ext2_node *n;
    int32_t did;
    uint32_t i;
    int rc;

    snprintf(name, sizeof(name), "f%d", f);
    n = file_hold(name, &rc);
    if (!n) {
        return rc;
    }
    did = ext2_read(&mnt, n, got, sizeof(got), 0);
    OPS->put(&mnt, n);
    if (did < 0) {
        return did;
    }
    for (i = 0; i < sizes[f] && got[i] == file_byte(f, i); i++) {
    }
    return did != (int32_t)sizes[f] || i != sizes[f];
}

/* ---- the volume by its bytes ---- */

/** The seed of the volume `v`'s checksums. */
static uint32_t v_seed(const uint8_t *v)
{
    return rd32(v + SB + 96) & 0x2000 ? rd32(v + SB + 624) : slow_crc(~0u, v + SB + 104, 16);
}

/** The descriptor of group `g` of `v`, and its bytes. */
static uint8_t *v_desc(uint8_t *v, uint32_t g, uint32_t *bytes)
{
    *bytes = rd32(v + SB + 96) & 0x80 ? rd16(v + SB + 254) : 32;
    return v + (unsigned long)(rd32(v + SB + 20) + 1) * v_block(v) + g * *bytes;
}

/** The checksum of the descriptor of group `g`, as Linux's
 * `ext4_group_desc_csum` gives it with `metadata_csum` or `uninit_bg`. */
static uint32_t v_desc_sum(uint8_t *v, uint32_t g)
{
    static const uint8_t none[2];
    uint32_t bytes, crc;
    uint8_t number[4];
    const uint8_t *gd = v_desc(v, g, &bytes);

    if (!(rd32(v + SB + 100) & EXT2_RO_METADATA_CSUM)) {
        return slow_desc_crc16(v, g, gd, bytes);
    }
    wr32(number, g);
    crc = slow_crc(v_seed(v), number, 4);
    crc = slow_crc(crc, gd, 30);
    crc = slow_crc(crc, none, 2);
    return slow_crc(crc, gd + 32, bytes - 32) & 0xFFFF;
}

/** The place in `v` of the slot of inode `ino`, on a volume of any descriptors
 * below 2^32. */
static uint8_t *v_slot(uint8_t *v, uint32_t ino)
{
    uint32_t bytes, per = rd32(v + SB + 40);
    const uint8_t *gd = v_desc(v, (ino - 1) / per, &bytes);

    return v + (unsigned long)rd32(gd + 8) * v_block(v) + (ino - 1) % per * 256ul;
}

/** The checksum of inode `ino`, as Linux's `ext4_inode_csum` gives it for slots
 * of 256 bytes. */
static uint32_t v_inode_sum(uint8_t *v, uint32_t ino)
{
    uint8_t raw[256], number[4];
    uint32_t crc;

    memcpy(raw, v_slot(v, ino), sizeof(raw));
    raw[124] = raw[125] = raw[130] = raw[131] = 0;
    wr32(number, ino);
    crc = slow_crc(v_seed(v), number, 4);
    crc = slow_crc(crc, raw + 100, 4);
    return slow_crc(crc, raw, sizeof(raw));
}

/** Store the 16 bits `v` at `p`. */
static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Make the checksums of the superblock, of every descriptor and of inode
 * `ino`, if not 0, right in `v`. */
static void v_seal(uint8_t *v, uint32_t ino)
{
    uint32_t groups, per = rd32(v + SB + 32), ro = rd32(v + SB + 100), g, bytes;
    uint8_t *slot;

    if (!(ro & (EXT2_RO_METADATA_CSUM | EXT2_RO_UNINIT_BG))) {
        return;
    }
    if (ro & EXT2_RO_METADATA_CSUM) {
        wr32(v + SB + 1020, slow_crc(~0u, v + SB, 1020));
    }
    if (ino != 0 && (ro & EXT2_RO_METADATA_CSUM)) {
        uint32_t sum = v_inode_sum(v, ino);

        slot = v_slot(v, ino);
        wr16(slot + 124, sum);
        wr16(slot + 130, sum >> 16);
    }
    if (per == 0 || rd32(v + SB + 24) > 2) {
        return;
    }
    groups = (uint32_t)(disk_bytes / v_block(v) + per - 1) / per;
    for (g = 0; g < groups; g++) {
        uint8_t *gd = v_desc(v, g, &bytes);

        if (bytes < 32 || gd + bytes > v + disk_bytes) {
            return;
        }
        wr16(gd + 30, v_desc_sum(v, g));
    }
}

/* ---- made ---- */

/* What dumpe2fs says of a volume: whose each block is, 0 for nobody's or a
 * file's, 1 for a table's, and else the inode of the journal or the orphan
 * file. */
static uint8_t *owner;

/** Note the blocks `from` to `to` as `who`'s. */
static void own(uint64_t from, uint64_t to, int who)
{
    for (; from <= to && from < disk_bytes / 1024; from++) {
        owner[from] = (uint8_t)who;
    }
}

/** Note the blocks that debugfs says inode `ino` has, as `(0-11):13-24`, but
 * not those of its map, which stand as `(IND):25`. */
static void own_inode(int ino)
{
    char request[32], *said, *p;
    unsigned long a, b, from, to;
    int found = 0;

    snprintf(request, sizeof(request), "stat <%d>", ino);
    said = debugfs_says(request);
    p = strstr(said, "BLOCKS:");
    for (p = p ? p : strstr(said, "EXTENTS:"); p && (p = strchr(p, '(')) != 0; p++) {
        if (sscanf(p, "(%lu-%lu):%lu-%lu", &a, &b, &from, &to) == 4) {
            own(from, to, ino);
            found = 1;
        } else if (sscanf(p, "(%lu):%lu", &a, &from) == 2) {
            own(from, from, ino);
            found = 1;
        }
    }
    check(found, "debugfs names the blocks of inode %d: %s", ino, said);
    free(said);
}

/** The number behind the words `words` in `said`, or ~0. */
static unsigned long said_number(const char *said, const char *words)
{
    const char *at = strstr(said, words);
    unsigned long n = ~0ul;

    if (at) {
        (void)sscanf(at + strlen(words), " %lu", &n);
    }
    return n;
}

/** Hold the descriptor of group `g` against the lines of dumpe2fs about it. */
static void group_compare(const struct shape *s, uint32_t g, const char *lines)
{
    const uint8_t *gd = ext2_gd(em, g);
    const char *head = strstr(lines, "(Blocks "), *flags = strchr(lines, '\n');
    unsigned long from = ~0ul, to = 0, bb, ib, it;
    unsigned fb = 0, fi = 0, dirs = 0, unused = 0;
    const char *counts = strstr(lines, " free blocks,");
    uint32_t bit = 9, want = 0;
    char line[160];

    snprintf(line, sizeof(line), "%.*s", (int)(flags - lines), lines);
    (void)sscanf(head, "(Blocks %lu-%lu)", &from, &to);
    check(from == ext2_group_first(em, g) && to - from + 1 == ext2_group_blocks(em, g),
          "%s: group %u: its blocks", s->name, g);
    check(ext2_group_of(em, from, &bit) == g && bit == 0 && ext2_group_of(em, to, &bit) == g &&
              bit == to - from,
          "%s: group %u: the group of a block", s->name, g);
    bb = said_number(lines, "Block bitmap at");
    ib = said_number(lines, "Inode bitmap at");
    it = said_number(lines, "Inode table at");
    check(bb == ext2_gd_place(em, g, EXT2_BLOCK_BITMAP) &&
              ib == ext2_gd_place(em, g, EXT2_INODE_BITMAP) &&
              it == ext2_gd_place(em, g, EXT2_INODE_TABLE),
          "%s: group %u: tables at %lu, %lu and %lu", s->name, g, bb, ib, it);
    while (counts && counts[-1] != ' ') {
        counts--;
    }
    (void)sscanf(counts, " %u free blocks, %u free inodes, %u directories, %u unused", &fb, &fi,
                 &dirs, &unused);
    check(fb == ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS) &&
              fi == ext2_gd_count(gd, EXT2_GD_FREE_INODES) &&
              dirs == ext2_gd_count(gd, EXT2_GD_DIRS) &&
              unused == ext2_gd_count(gd, EXT2_GD_UNUSED),
          "%s: group %u: %u, %u, %u and %u", s->name, g, fb, fi, dirs, unused);
    want |= strstr(line, "INODE_UNINIT") ? EXT2_GD_INODE_UNINIT : 0;
    want |= strstr(line, "BLOCK_UNINIT") ? EXT2_GD_BLOCK_UNINIT : 0;
    want |= strstr(line, "ITABLE_ZEROED") ? EXT2_GD_INODE_ZEROED : 0;
    check(want == rd16(gd + EXT2_GD_FLAGS), "%s: group %u: flags %x: %s", s->name, g,
          rd16(gd + EXT2_GD_FLAGS), line);
}

/** Note the blocks that the lines of dumpe2fs about a group name as the
 * volume's own, and hold the group against them. */
static void group_take(const struct shape *s, uint32_t g, const char *lines)
{
    static const char *const words[] = {"superblock at",          "Group descriptors at",
                                        "Reserved GDT blocks at", "Block bitmap at",
                                        "Inode bitmap at",        "Inode table at"};
    unsigned long from, to;
    unsigned i;

    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        const char *at = strstr(lines, words[i]);

        if (!at) {
            continue;
        }
        to = 0;
        if (sscanf(at + strlen(words[i]), " %lu-%lu", &from, &to) < 2) {
            to = from;
        }
        own(from, to, 1);
    }
    group_compare(s, g, lines);
}

/** Whether every block of the run is nobody's or `ino`'s, by `owner`. */
static int run_free(uint64_t from, uint32_t count, int ino)
{
    uint64_t i;

    if (from < em->first_data || from == 0 || count == 0 || from + count > em->blocks) {
        return 0;
    }
    for (i = from; i < from + count; i++) {
        if (owner[i] != 0 && (ino == 0 || owner[i] != ino)) {
            return 0;
        }
    }
    return 1;
}

/** Hold the driver's map of the volume's own blocks against `owner`: each block
 * alone for a file, the journal and the orphan file, and runs of any length. */
static void map_compare(const struct shape *s)
{
    static const int inos[3] = {0, 8, 12};
    uint32_t dice = 1, count, step;
    uint64_t b;
    int i, wrong = 0;

    for (b = 0; b < em->blocks + 3; b++) {
        for (i = 0; i < 3; i++) {
            if (ext2_run_ok(em, (uint32_t)inos[i], b, 1) != run_free(b, 1, inos[i])) {
                check(wrong++ >= 3, "%s: block %lu for inode %d", s->name, (unsigned long)b,
                      inos[i]);
            }
        }
    }
    for (step = 0; step < 4000; step++) {
        dice = dice * 1103515245 + 12345;
        b = (dice >> 8) % (uint32_t)(em->blocks + 2);
        dice = dice * 1103515245 + 12345;
        count = (dice >> 8) % (step % 2 ? 9 : 700);
        i = (int)(step % 3);
        if (ext2_run_ok(em, (uint32_t)inos[i], b, count) != run_free(b, count, inos[i])) {
            check(wrong++ >= 3, "%s: %u blocks from %lu for inode %d", s->name, count,
                  (unsigned long)b, inos[i]);
        }
    }
    check(!ext2_run_ok(em, 0, ~(uint64_t)0, 1) && !ext2_run_ok(em, 0, ~(uint64_t)0 - 5, ~0u) &&
              !ext2_run_ok(em, 0, em->blocks - 1, ~0u),
          "%s: runs past 64 bits", s->name);
}

/** Mount the volume of the shape `s` and hold it against the tools' words. */
static void made_row(const struct shape *s)
{
    const char *argv[] = {host_tool_path("dumpe2fs"), volume_path, 0};
    uint8_t *v = volume_of(s);
    char *said = tool_says(argv, 1u << 20), *at, *next;
    struct vfs_statfs st;
    uint32_t g = 0, bytes;
    int rc, f;

    memcpy(disk, v, disk_bytes);
    rc = disk_mount(0);
    check(rc == 0, "%s: the mount: %d: %s", s->name, rc, records);
    if (rc != 0) {
        free(said);
        free(v);
        return;
    }
    owner = memory(disk_bytes / 1024);
    memset(owner, 0, disk_bytes / 1024);
    for (at = strstr(said, "\nGroup 0: "); at; at = next, g++) {
        next = strstr(at + 1, "\nGroup ");
        if (next) {
            *next = 0;
        }
        if (g < em->groups) {
            group_take(s, g, at + 1);
        }
        if (next) {
            *next = '\n';
        }
    }
    check(g == em->groups && g > 1, "%s: %u groups for %u", s->name, em->groups, g);
    own_inode(8);
    if (strstr(s->features, "orphan_file")) {
        own_inode((int)said_number(said, "Orphan file inode:"));
    }
    map_compare(s);
    (void)v_desc(v, 0, &bytes);
    check(em->desc_size == bytes, "%s: descriptors of %u bytes", s->name, em->desc_size);
    rc = OPS->statfs(&mnt, &st);
    check(rc == 0 && st.bfree == said_number(said, "\nFree blocks:") &&
              st.ffree == said_number(said, "\nFree inodes:") &&
              em->blocks == said_number(said, "\nBlock count:"),
          "%s: %lu blocks and %lu inodes free", s->name, (unsigned long)st.bfree,
          (unsigned long)st.ffree);
    check(em->blocks - st.blocks == said_number(said, "\nOverhead clusters:"),
          "%s: %lu blocks of %lu, %lu kept", s->name, (unsigned long)st.blocks,
          (unsigned long)em->blocks, said_number(said, "\nOverhead clusters:"));
    for (f = 0; f < FILES; f++) {
        rc = file_wrong(f);
        check(rc == 0, "%s: file %d: %d: %s", s->name, f, rc, records);
    }
    disk_unmount();
    check(memcmp(disk, v, disk_bytes) == 0 || strstr(records, "read-only") == 0,
          "%s: a volume only read is as it was", s->name);
    free(owner);
    free(said);
    free(v);
}

/** Each shape, whole. */
static void made_rows(void)
{
    int i;

    for (i = 0; i < MADE; i++) {
        made_row(&shapes[i]);
    }
}

/* ---- broken ---- */

/* Where a row changes the volume. */
enum { IN_SB, IN_DESC, IN_INODE };

/* What must come of it: the mount refused, a volume that is only read, or a
 * mount that serves the other files and refuses the file. */
enum { REFUSED, READ_ONLY, FILE_BAD, TAKEN };

/* One change: the volume, the place, `which` group or inode, the byte, the
 * `bytes` written there and their value, whether the checksums are made right
 * after, what comes of it, and the driver's words. */
static const struct broken {
    const char *name, *shape;
    int where;
    uint32_t which, at;
    int bytes;
    uint32_t value;
    int sums, comes;
    const char *words;
} breaks[] = {
    {"magic", "all", IN_SB, 0, 56, 2, 0xEF54, 1, REFUSED, "refused: magic"},
    {"revision", "all", IN_SB, 0, 76, 4, 2, 1, REFUSED, "refused: revision"},
    {"blocks of 8 KiB", "all", IN_SB, 0, 24, 4, 3, 1, REFUSED, "refused: block size"},
    {"a block size past 32 bits", "all", IN_SB, 0, 24, 4, ~0u, 1, REFUSED, "refused: block size"},
    {"the superblock's checksum", "all", IN_SB, 0, 1020, 1, 0x55, 0, REFUSED,
     "refused: the superblock's checksum"},
    {"another kind of checksum", "all", IN_SB, 0, 373, 1, 2, 1, REFUSED, "refused: "},
    {"inodes of 192 bytes", "all", IN_SB, 0, 88, 2, 192, 1, REFUSED, "refused: inode size"},
    {"descriptors of no bytes", "all", IN_SB, 0, 254, 2, 0, 1, REFUSED, "refused: descriptor size"},
    {"descriptors of 32 bytes", "all", IN_SB, 0, 254, 2, 32, 1, REFUSED,
     "refused: descriptor size"},
    {"descriptors of 48 bytes", "all", IN_SB, 0, 254, 2, 48, 1, REFUSED,
     "refused: descriptor size"},
    {"descriptors of 96 bytes", "all", IN_SB, 0, 254, 2, 96, 1, REFUSED,
     "refused: descriptor size"},
    {"descriptors of 2,048 bytes", "all", IN_SB, 0, 254, 2, 2048, 1, REFUSED,
     "refused: descriptor size"},
    {"2^32 blocks more", "all", IN_SB, 0, 336, 4, 1, 1, REFUSED,
     "refused: block count past the device"},
    {"2^64 blocks", "all", IN_SB, 0, 336, 4, ~0u, 1, REFUSED,
     "refused: block count past the device"},
    {"one block more", "all", IN_SB, 0, 4, 4, 4097, 1, REFUSED,
     "refused: block count past the device"},
    {"no blocks", "all", IN_SB, 0, 4, 4, 0, 1, REFUSED, "refused: counts"},
    {"2^64 reserved blocks", "all", IN_SB, 0, 340, 4, ~0u, 1, TAKEN, ""},
    {"no blocks in a group", "all", IN_SB, 0, 32, 4, 0, 1, REFUSED, "refused: counts"},
    {"32,769 blocks in a group", "all", IN_SB, 0, 32, 4, 32769, 1, REFUSED, "refused: counts"},
    {"no inodes in a group", "all", IN_SB, 0, 40, 4, 0, 1, REFUSED, "refused: counts"},
    {"32,769 inodes in a group", "all", IN_SB, 0, 40, 4, 32769, 1, REFUSED, "refused: counts"},
    {"no inodes", "all", IN_SB, 0, 0, 4, 0, 1, REFUSED, "refused: counts"},
    {"more inodes than the groups have", "all", IN_SB, 0, 0, 4, 513, 1, REFUSED,
     "refused: inodes other than the groups have"},
    {"fewer inodes than the groups have", "all", IN_SB, 0, 0, 4, 511, 1, REFUSED,
     "refused: inodes other than the groups have"},
    {"the first inode past the last", "all", IN_SB, 0, 84, 4, 600, 1, REFUSED, "refused: counts"},
    {"the first inode 1", "all", IN_SB, 0, 84, 4, 1, 1, REFUSED, "refused: counts"},
    {"another first block", "all", IN_SB, 0, 20, 4, 1, 1, REFUSED, "refused: first data block"},
    {"1,025 reserved descriptor blocks", "resize_inode", IN_SB, 0, 206, 2, 1025, 1, REFUSED,
     "refused: descriptor table past the volume"},
    {"more reserved descriptor blocks", "resize_inode", IN_SB, 0, 206, 2, 300, 1, REFUSED,
     "refused: "},
    /* The features, each with the rest of its word. */
    {"meta_bg", "extent", IN_SB, 0, 96, 4, 0x42 | 0x10, 1, REFUSED,
     "refused: features not supported: meta_bg"},
    {"mmp", "extent", IN_SB, 0, 96, 4, 0x42 | 0x100, 1, REFUSED,
     "refused: features not supported: mmp"},
    {"ea_inode", "extent", IN_SB, 0, 96, 4, 0x42 | 0x400, 1, REFUSED,
     "refused: features not supported: ea_inode"},
    {"inline_data", "extent", IN_SB, 0, 96, 4, 0x42 | 0x8000, 1, REFUSED,
     "refused: features not supported: inline_data"},
    {"encrypt", "extent", IN_SB, 0, 96, 4, 0x42 | 0x10000, 1, REFUSED,
     "refused: features not supported: encrypt"},
    {"casefold", "extent", IN_SB, 0, 96, 4, 0x42 | 0x20000, 1, REFUSED,
     "refused: features not supported: casefold"},
    {"large_dir", "extent", IN_SB, 0, 96, 4, 0x42 | 0x4000, 1, REFUSED,
     "refused: features not supported: large_dir"},
    {"a journal device", "extent", IN_SB, 0, 96, 4, 0x42 | 8, 1, REFUSED,
     "refused: features not supported: journal_dev"},
    {"compression", "extent", IN_SB, 0, 96, 4, 0x42 | 1, 1, REFUSED,
     "refused: features not supported: compression"},
    {"a feature nobody has", "extent", IN_SB, 0, 96, 4, 0x80000042u, 1, REFUSED,
     "refused: features not supported: "},
    {"quota", "extent", IN_SB, 0, 100, 4, 3 | 0x100, 1, READ_ONLY, "read and not written: quota"},
    {"project", "extent", IN_SB, 0, 100, 4, 3 | 0x2000, 1, READ_ONLY,
     "read and not written: project"},
    {"verity", "extent", IN_SB, 0, 100, 4, 3 | 0x8000, 1, READ_ONLY,
     "read and not written: verity"},
    {"read-only", "extent", IN_SB, 0, 100, 4, 3 | 0x1000, 1, READ_ONLY,
     "read and not written: read-only"},
    {"uninit_bg beside metadata_csum", "metadata_csum", IN_SB, 0, 100, 4, 3 | 0x410, 1, READ_ONLY,
     "read and not written: uninit_bg"},
    {"uninit_bg", "extent", IN_SB, 0, 100, 4, 3 | 0x10, 1, TAKEN, ""},
    {"uninit_bg without its sums", "extent", IN_SB, 0, 100, 4, 3 | 0x10, 0, READ_ONLY,
     "group 0: its descriptor has a bad checksum"},
    {"bigalloc", "bigalloc", IN_SB, 0, 52, 2, 7, 1, READ_ONLY, "read and not written: bigalloc"},
    {"a read-only feature nobody has", "extent", IN_SB, 0, 100, 4, 0x80000003u, 1, READ_ONLY,
     "read and not written: "},
    /* The descriptors. */
    {"a descriptor's checksum", "all", IN_DESC, 2, 30, 2, 0x1234, 0, READ_ONLY,
     "group 2: its descriptor has a bad checksum"},
    {"a descriptor's byte", "all", IN_DESC, 5, 16, 1, 9, 0, READ_ONLY,
     "group 5: its descriptor has a bad checksum"},
    {"an older checksum", "uninit_bg", IN_DESC, 2, 30, 2, 0x1234, 0, READ_ONLY,
     "group 2: its descriptor has a bad checksum"},
    {"a byte behind an older one", "uninit_bg 1K", IN_DESC, 5, 100, 1, 9, 0, READ_ONLY,
     "group 5: its descriptor has a bad checksum"},
    {"a byte with an older one", "uninit_bg 1K", IN_DESC, 5, 100, 1, 9, 1, TAKEN, ""},
    {"unused inodes, older checksums", "uninit_bg", IN_DESC, 2, 28, 2, 129, 1, REFUSED,
     "refused: group free count"},
    {"the first group unused, older checksums", "uninit_bg", IN_DESC, 0, 18, 2, 7, 1, READ_ONLY,
     "group 0: its bitmaps are marked as never written"},
    {"a block bitmap at block 0", "all", IN_DESC, 1, 0, 4, 0, 1, REFUSED, "refused: group 1: "},
    {"a block bitmap past the end", "all", IN_DESC, 1, 0, 4, 4096, 1, REFUSED,
     "refused: group 1: "},
    {"a block bitmap past 2^32", "all", IN_DESC, 1, 32, 4, 1, 1, REFUSED, "refused: group 1: "},
    {"an inode bitmap past the end", "all", IN_DESC, 3, 4, 4, ~0u, 1, REFUSED,
     "refused: group 3: "},
    {"an inode bitmap past 2^63", "all", IN_DESC, 3, 36, 4, ~0u, 1, REFUSED, "refused: group 3: "},
    {"an inode table over the end", "all", IN_DESC, 7, 8, 4, 4095, 1, REFUSED,
     "refused: group 7: "},
    {"an inode table past 2^32", "all", IN_DESC, 7, 40, 4, 1, 1, REFUSED, "refused: group 7: "},
    {"a bitmap on the descriptors", "all", IN_DESC, 4, 0, 4, 1, 1, REFUSED,
     "refused: two tables in one block"},
    {"a bitmap on a backup's superblock", "all", IN_DESC, 4, 4, 4, 512, 1, REFUSED,
     "refused: two tables in one block"},
    {"a bitmap in another group", "extent", IN_DESC, 2, 0, 4, 700, 1, REFUSED,
     "refused: group 2: "},
    {"a table that leaves its group", "extent", IN_DESC, 2, 8, 4, 1534, 1, REFUSED,
     "refused: group 2: "},
    {"more free blocks than a group has", "all", IN_DESC, 2, 12, 2, 513, 1, REFUSED,
     "refused: group free count"},
    {"65,536 free blocks more", "all", IN_DESC, 2, 44, 2, 1, 1, REFUSED,
     "refused: group free count"},
    {"more free inodes than a group has", "all", IN_DESC, 2, 14, 2, 65, 1, REFUSED,
     "refused: group free count"},
    {"more unused inodes than a group has", "all", IN_DESC, 2, 28, 2, 65, 1, REFUSED,
     "refused: group free count"},
    {"65,536 unused inodes more", "all", IN_DESC, 2, 50, 2, 1, 1, REFUSED,
     "refused: group free count"},
    {"the first group's blocks unused", "all", IN_DESC, 0, 18, 2, 6, 1, READ_ONLY,
     "group 0: its bitmaps are marked as never written"},
    {"the first group's inodes unused", "all", IN_DESC, 0, 18, 2, 5, 1, READ_ONLY,
     "group 0: its bitmaps are marked as never written"},
    /* The journal's inode and the orphan file's. */
    {"the journal in the inode table", "all", IN_INODE, 8, 60, 4, 0, 1, READ_ONLY,
     "the blocks of the journal cannot be found"},
    {"the journal past 2^32", "all", IN_INODE, 8, 58, 2, 1, 1, READ_ONLY,
     "the blocks of the journal cannot be found"},
    {"the journal's checksum", "all", IN_INODE, 8, 16, 4, 77, 0, READ_ONLY,
     "inode 8: its checksum is wrong"},
    {"the journal in the root's inode", "all", IN_SB, 0, 224, 4, 2, 1, READ_ONLY,
     "the blocks of the journal cannot be found"},
    {"the journal in no inode", "all", IN_SB, 0, 224, 4, 5000, 1, READ_ONLY,
     "the blocks of the journal cannot be found"},
    {"the orphan file in the journal", "all", IN_SB, 0, 640, 4, 8, 1, READ_ONLY,
     "the blocks of the orphan file cannot be found"},
    {"the orphan file past 2^32", "all", IN_INODE, 12, 58, 2, 1, 1, READ_ONLY,
     "the blocks of the orphan file cannot be found"},
    /* A file: `which` 0 is the inode of f4. */
    {"a file's checksum", "all", IN_INODE, 0, 16, 4, 77, 0, FILE_BAD, "its checksum is wrong"},
    {"a file's extra size", "all", IN_INODE, 0, 128, 2, 200, 1, FILE_BAD, "extra size 200"},
    {"a file in the superblock", "all", IN_INODE, 0, 60, 4, 0, 1, FILE_BAD,
     "has a block out of range"},
    {"a file in the descriptors", "all", IN_INODE, 0, 60, 4, 1, 1, FILE_BAD,
     "has a block out of range"},
    {"a file past 2^32", "all", IN_INODE, 0, 58, 2, 1, 1, FILE_BAD, "has a block out of range"},
    {"a file on a table", "plain", IN_INODE, 0, 40, 4, 3, 1, FILE_BAD, "block 3 is out of range"},
    {"attributes on a table", "plain", IN_INODE, 0, 104, 4, 3, 1, FILE_BAD, "attribute block 3 "},
    {"attributes past 2^32", "64bit", IN_INODE, 0, 118, 2, 1, 1, FILE_BAD,
     "attribute block 4294967296 "},
    {"a high half without 64bit", "plain", IN_INODE, 0, 118, 2, 1, 1, TAKEN, ""},
    {"2^32 blocks without huge_file", "plain", IN_INODE, 0, 116, 2, 1, 1, TAKEN, ""},
};

/** The number of the inode of file 4 of the mounted volume. */
static uint32_t file_ino(void)
{
    int rc;
    struct ext2_node *n = file_hold("f4", &rc);
    uint32_t ino = n ? n->ino : 0;

    if (n) {
        OPS->put(&mnt, n);
    }
    return ino;
}

/* The one reason for which a sound volume is only read here, since no journal
 * is linked and the cache has no room for one: a volume has a reason of its own
 * when the driver gives another. */
#define NO_ROOM "mounted read-only: the cache has no room for its journal"

/** The value that row `b` writes at `p`: its own, or its complement where a
 * checksum, which goes by the volume's random UUID, has that value already and
 * the row would break nothing. */
static uint32_t broken_value(const struct broken *b, const uint8_t *p)
{
    int i;

    for (i = 0; i < b->bytes; i++) {
        if (b->sums || p[i] != (uint8_t)(b->value >> 8 * i)) {
            return b->value;
        }
    }
    return ~b->value;
}

/** One row of `breaks` on the disk, which has the volume whole; `ino` is the
 * inode of file 4. */
static void broken_row(const struct broken *b, uint32_t ino)
{
    uint32_t which = b->where == IN_INODE && b->which == 0 ? ino : b->which, bytes;
    uint8_t *p = b->where == IN_SB     ? disk + SB
                 : b->where == IN_DESC ? v_desc(disk, which, &bytes)
                                       : v_slot(disk, which);
    uint32_t value = broken_value(b, p + b->at);
    int i, rc, file = 0, other = 0;

    for (i = 0; i < b->bytes; i++) {
        p[b->at + (uint32_t)i] = (uint8_t)(value >> 8 * i);
    }
    if (b->sums) {
        v_seal(disk, b->where == IN_INODE ? which : 0);
    }
    rc = disk_mount(0);
    if (rc == 0) {
        other = file_wrong(3);
        file = file_wrong(4);
    }
    check((rc != 0) == (b->comes == REFUSED) && (rc == 0 || rc == -EINVAL), "%s: the mount: %d: %s",
          b->name, rc, records);
    check(strstr(records, b->words) != 0, "%s: %s", b->name, records);
    check(b->comes == REFUSED || (other == 0 && file == (b->comes == FILE_BAD ? -EIO : 0)),
          "%s: files: %d and %d: %s", b->name, other, file, records);
    check(!em || (strstr(records, NO_ROOM) == 0) == (b->comes == READ_ONLY), "%s: only read: %s",
          b->name, records);
    check(!em || em->r_blocks <= em->blocks, "%s: %lu blocks reserved", b->name,
          em ? (unsigned long)em->r_blocks : 0);
    disk_unmount();
}

/** The rows of `breaks`, volume by volume, since one is made once for all of
 * its rows. */
static void broken_rows(void)
{
    const char *names[SHAPES];
    uint8_t *v;
    uint32_t ino;
    int i, k, count = 0;

    for (i = 0; i < (int)(sizeof(breaks) / sizeof(breaks[0])); i++) {
        for (k = 0; k < count && strcmp(names[k], breaks[i].shape) != 0; k++) {
        }
        if (k == count) {
            names[count++] = breaks[i].shape;
        }
    }
    for (k = 0; k < count; k++) {
        v = volume_of(shape_named(names[k]));
        memcpy(disk, v, disk_bytes);
        i = disk_mount(0);
        ino = i == 0 ? file_ino() : 0;
        check(ino != 0, "%s: %d: %s", names[k], i, records);
        disk_unmount();
        for (i = 0; ino != 0 && i < (int)(sizeof(breaks) / sizeof(breaks[0])); i++) {
            if (strcmp(names[k], breaks[i].shape) == 0) {
                memcpy(disk, v, disk_bytes);
                broken_row(&breaks[i], ino);
            }
        }
        free(v);
    }
}

/* ---- attributes ---- */

/* What debugfs gives f4: too long to go inside its inode. */
#define VALUE 300

/** Read the attribute of file 4 by the driver into `got`: its length or the
 * driver's error. */
static int value_read(uint8_t *got)
{
    struct vfs_xattr get = {VFS_XATTR_GET, "user.a", got, VALUE, 0};
    int rc;
    struct ext2_node *n = file_hold("f4", &rc);

    if (n) {
        rc = OPS->xattr(&mnt, n, &get);
        OPS->put(&mnt, n);
    }
    return rc;
}

/** The attribute of a volume of the shape `name`, whole and then with its first
 * byte changed, on a mount that only reads. */
static void attributes_row(const char *name)
{
    static uint8_t got[VALUE], value[VALUE + 1];
    char request[VALUE + 32], out[2048];
    const char *argv[] = {host_tool_path("debugfs"), "-w", "-R", request, volume_path, 0};
    uint8_t *v = volume_of(shape_named(name));
    uint64_t at;
    int rc;

    memset(value, 'v', VALUE);
    snprintf(request, sizeof(request), "ea_set f4 user.a %s", (const char *)value);
    rc = host_command(argv, 0, 0, out, sizeof(out));
    check(rc == 0, "%s: debugfs: %s", name, out);
    free(v);
    v = file_read(volume_path, &disk_bytes);
    memcpy(disk, v, disk_bytes);
    rc = disk_mount(0);
    check(rc == 0 && em->csum.on && !em->journal, "%s: the mount: %d: %s", name, rc, records);
    rc = value_read(got);
    check(rc == VALUE && memcmp(got, value, VALUE) == 0, "%s: a sound value: %d: %s", name, rc,
          records);
    at = (uint64_t)rd32(v_slot(disk, file_ino()) + 104) * v_block(v);
    disk_unmount();
    /* The one value of the block stands at its end. */
    check(at != 0 && disk[at + v_block(v) - VALUE] == 'v', "%s: the value is not in a block", name);
    disk[at + v_block(v) - VALUE] = 'w';
    rc = disk_mount(0);
    check(rc == 0, "%s: the second mount: %d: %s", name, rc, records);
    rc = value_read(got);
    check(rc == -EIO && strstr(records, "has a bad checksum") != 0 && (em->state & EXT2_ERROR_FS),
          "%s: a changed value: %d: %s", name, rc, records);
    check(file_wrong(4) == 0, "%s: the file's bytes: %s", name, records);
    disk_unmount();
    free(v);
}

/** The attributes of volumes of blocks as long as the cache's and shorter. */
static void attributes_rows(void)
{
    attributes_row("metadata_csum");
    attributes_row("csum 1K");
}

/* ---- large ---- */

/* The bytes of f3, moved by hand to where the number of a block has more than
 * 32 bits, or near the end of a smaller volume. */
#define MOVED 3

#define TIB ((uint64_t)1 << 28) /* in blocks of 4 KiB */

/** Move the blocks of file MOVED, one extent, to block `to`. */
static void file_move(uint32_t ino, uint64_t to)
{
    uint8_t *slot = v_slot(disk, ino);
    uint64_t from = rd32(slot + 60) | (uint64_t)rd16(slot + 58) << 32;
    uint32_t count = rd16(slot + 56);

    check(rd16(slot + 40) == 0xF30A && rd16(slot + 42) == 1, "f3 has one extent");
    memcpy(disk + to * 4096, disk + from * 4096, count * 4096ul);
    memset(disk + from * 4096, 0xEE, count * 4096ul);
    wr32(slot + 60, (uint32_t)to);
    wr16(slot + 58, (uint32_t)(to >> 32));
    v_seal(disk, ino);
}

/** Mount a sparse volume of `blocks` blocks with the features `features`. */
static void large_row(const char *name, uint64_t blocks, const char *features, const char *extended)
{
    struct shape s = {name, 4096, features, 0, 0, extended, 0};
    char path[128], size[32], *said;
    const char *argv[] = {host_tool_path("dumpe2fs"), "-h", path, 0};
    struct vfs_statfs st;
    struct ext2_node *n;
    uint8_t *map;
    uint32_t ino = 0, bit;
    int rc;

    free(disk);
    disk = 0;
    map = sparse_make(blocks * 4096, path, sizeof(path));
    if (!map) {
        printf("%s: this host has no such file: left out\n", name);
        return;
    }
    disk = map;
    disk_bytes = blocks * 4096;
    dev.sector_count = blocks * 8;
    snprintf(size, sizeof(size), "%luK", (unsigned long)(blocks * 4));
    shape_make(&s, path, size);
    said = tool_says(argv, 1u << 16);
    rc = disk_mount(0);
    check(rc == 0 && em->blocks == blocks, "%s: %d: %s", name, rc, records);
    n = rc == 0 ? file_hold("f3", &rc) : 0;
    if (n) {
        ino = n->ino;
        OPS->put(&mnt, n);
    }
    disk_unmount();
    if (ino != 0) {
        file_move(ino, blocks - 1000);
        rc = disk_mount(0);
        check(rc == 0 && file_wrong(MOVED) == 0 && file_wrong(4) == 0, "%s: files: %s", name,
              records);
        memset(&st, 0, sizeof(st));
        rc = rc == 0 ? OPS->statfs(&mnt, &st) : rc;
        check(rc == 0 && st.bfree == said_number(said, "\nFree blocks:") &&
                  blocks - st.blocks == said_number(said, "\nOverhead clusters:"),
              "%s: %lu of %lu blocks free", name, (unsigned long)st.bfree,
              (unsigned long)st.blocks);
        check(rc == 0 && ext2_group_of(em, blocks - 1, &bit) == em->groups - 1 &&
                  bit == (blocks - 1) % 32768 && ext2_run_ok(em, 0, blocks - 1, 1) &&
                  !ext2_run_ok(em, 0, blocks, 1) && !ext2_run_ok(em, 0, blocks - 1, 2),
              "%s: the last block", name);
        disk_unmount();
    }
    free(said);
    disk = 0;
    sparse_free(map, blocks * 4096);
}

/** The volumes with a last block below 2^32, at it and past it. */
static void large_rows(void)
{
    static const char few[] = "num_backup_sb=0,lazy_itable_init=1,lazy_journal_init=1";

    large_row("a block below 16 TiB", 16 * TIB - 1,
              "has_journal,filetype,extent,sparse_super2,flex_bg", few);
    large_row("16 TiB", 16 * TIB, ALL ",sparse_super2", few);
    large_row("17 TiB", 17 * TIB + 4321, ALL ",sparse_super2", few);
    large_row("17 TiB of ten sums", 17 * TIB, ALL, "lazy_itable_init=1,lazy_journal_init=1");
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"made", made_rows},
                  {"broken", broken_rows},
                  {"attributes", attributes_rows},
                  {"large", large_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    volume_path = fix_path("volume.img");
    tree_make();
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        snprintf(flag, sizeof(flag), "--%s-only", groups[i].name);
        if (argc < 2 || strcmp(argv[1], flag) == 0) {
            groups[i].rows();
        }
    }
    free(disk);
    if (fails) {
        printf("ext4_csum_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext4_csum_hosttest: pass\n");
    return 0;
}
