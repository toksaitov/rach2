/*
 * ext2_dir_room_rows.h: where the driver puts a new entry of a directory,
 * against a search of the directory's bytes that keeps no summary.
 */

#ifndef EXT2_DIR_ROOM_ROWS_H_
#define EXT2_DIR_ROOM_ROWS_H_

#define ROOM_SLOTS 400
#define ROOM_STEPS 4000
#define ROOM_BYTES 65536
#define ROOM_NONE  0xffffffffu

/* A slot's file: none, one that unlink removes, or a directory. */
enum { ROOM_ABSENT, ROOM_FILE, ROOM_DIR };

/* The directory's bytes before a call, and after it. */
static unsigned char room_was[ROOM_BYTES], room_now[ROOM_BYTES];
static uint32_t room_seed;
/* The new entries that took an empty record whole, split one, came before the
 * block of the last entry, or made the directory grow; and the refused doubles
 * that lay behind an entry with room. */
static int room_whole, room_split, room_wrapped, room_grown, room_doubles;

/** The next number of a fixed sequence, below `below`. */
static uint32_t room_random(uint32_t below)
{
    room_seed = room_seed * 1103515245u + 12345u;
    return (room_seed >> 16) % below;
}

/** The name of slot `i`, of 4 to 243 bytes, in the caller's 256-byte buffer. */
static const char *room_name(char *name, int i)
{
    int len = 4 + i * 37 % 240, at;

    snprintf(name, 256, "%04d", i);
    for (at = 4; at < len; at++) {
        name[at] = 'x';
    }
    name[at] = '\0';
    return name;
}

/** Read the bytes of `d` into `raw`; its size, or 0 for a failure. */
static uint32_t room_read(const struct ext2_node *d, unsigned char *raw)
{
    uint32_t size = (uint32_t)d->size;
    int unread = 0;

    if (size > ROOM_BYTES || ext2_read_data(ext2_em_of(&mnt), d, 0, raw, size, &unread) < 0) {
        return 0;
    }
    return size;
}

/** The record's length and the bytes its own name needs, at `p`. */
static uint32_t room_length(const unsigned char *p, uint32_t *used)
{
    int empty = !(p[0] | p[1] | p[2] | p[3]);

    *used = empty ? 0 : (8u + p[6] + 3u) & ~3u;
    return p[4] | (uint32_t)p[5] << 8;
}

/** The byte where `name` stands in the `size` bytes at `raw`, or ROOM_NONE. */
static uint32_t room_of(const unsigned char *raw, uint32_t size, const char *name)
{
    uint32_t at = 0, used, len = (uint32_t)strlen(name);

    while (at < size) {
        uint32_t step = room_length(raw + at, &used);

        if (used && raw[at + 6] == len && memcmp(raw + at + 8, name, len) == 0) {
            return at;
        }
        if (!step) {
            break;
        }
        at += step;
    }
    return ROOM_NONE;
}

/** The byte where an entry of `len` name bytes has to go in the `size` bytes
 * at `room_was`: into the first record with room from the block at `from` on,
 * wrapping around to it, or at the end when none has. The kind goes to the
 * counter `*kind`, and the record's own byte to `*record`. */
static uint32_t room_expected(uint32_t size, uint32_t from, uint32_t len, int **kind,
                              uint32_t *record)
{
    uint32_t need = (8 + len + 3) & ~3u, at = from, limit = size, used, step;
    int pass;

    for (pass = 0; pass < 2; pass++) {
        for (; at < limit; at += step) {
            step = room_length(room_was + at, &used);
            if (!step) {
                return ROOM_NONE;
            }
            if (step - used >= need) {
                *kind = pass ? &room_wrapped : used ? &room_split : &room_whole;
                *record = at;
                return at + used;
            }
        }
        at = 0;
        limit = from;
    }
    *kind = &room_grown;
    *record = size;
    return size;
}

/** Make `name` in `d` by the call `how`, a link of `file` for one of them;
 * the call's result. */
static int room_make(void *d, const char *name, uint32_t how, void *file)
{
    void *n = 0;
    int rc;

    switch (how) {
    case 0:
        rc = OPS->create(&mnt, d, name, 0644, &n);
        if (rc == 0) {
            OPS->put(&mnt, n);
        }
        return rc;
    case 1:
        return OPS->mkdir(&mnt, d, name, 0755);
    case 2:
        return OPS->symlink(&mnt, d, name, "a/target");
    case 3:
        rc = OPS->mknod(&mnt, d, name, 0140644, 0, &n);
        if (rc == 0 && n) {
            OPS->put(&mnt, n);
        }
        return rc;
    default:
        return OPS->link(&mnt, d, name, file);
    }
}

/** Ask for the name of slot `i`, which `d` has, by each call: every one must
 * refuse it and leave the directory's bytes as they were. */
static int room_double(struct ext2_node *d, int i, void *file)
{
    char name[256];
    uint32_t size = room_read(d, room_was), from, at, record = 0, how;
    int *kind = 0;

    from = d->add_from < size ? d->add_from : 0;
    room_name(name, i);
    at = room_of(room_was, size, name);
    if (!size || at == ROOM_NONE) {
        return 0;
    }
    (void)room_expected(size, from, (uint32_t)strlen(name), &kind, &record);
    if (kind != &room_grown && (record + size - from) % size < (at + size - from) % size) {
        room_doubles++;
    }
    for (how = 0; how < 5; how++) {
        if (room_make(d, name, how, file) != -EEXIST) {
            return 0;
        }
    }
    return room_read(d, room_now) == size && memcmp(room_was, room_now, size) == 0;
}

/** Give slot `i` a name in `d`, by a random call or by a rename of slot
 * `other` when that has a name, and see that the entry stands where the search
 * of the bytes before the call puts it. */
static int room_add(struct ext2_node *d, char *slots, int i, int other, void *file)
{
    char name[256], old[256];
    uint32_t size = room_read(d, room_was), want, record, how = room_random(6);
    int *kind = 0;
    int rc;

    room_name(name, i);
    want = room_expected(size, d->add_from < size ? d->add_from : 0, (uint32_t)strlen(name), &kind,
                         &record);
    if (!size || want == ROOM_NONE) {
        return 0;
    }
    if (how == 5 && slots[other] != ROOM_ABSENT) {
        rc = OPS->rename(&mnt, d, room_name(old, other), d, name);
        slots[i] = slots[other];
        slots[other] = ROOM_ABSENT;
    } else {
        rc = room_make(d, name, how, file);
        slots[i] = how == 1 ? ROOM_DIR : ROOM_FILE;
    }
    (*kind)++;
    size = room_read(d, room_now);
    return rc == 0 && size && room_of(room_now, size, name) == want;
}

/** Names of many lengths made, asked for twice, renamed and removed at random
 * in a directory of some ten blocks, with a new mount half way: each new entry
 * stands in the first record with room from the block of the last one on. */
static void dir_room_rows(void)
{
    static char slots[ROOM_SLOTS];
    uint64_t bytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    char name[256];
    void *d = 0, *file = 0;
    int step, ok = 1;

    use_image(wimg, bytes);
    memset(slots, 0, sizeof(slots));
    room_seed = 1;
    room_whole = room_split = room_wrapped = room_grown = room_doubles = 0;
    if (mount_flags(0) != 0 || OPS->mkdir(&mnt, mnt.root, "room", 0755) != 0 ||
        OPS->symlink(&mnt, mnt.root, "shared", "target") != 0) {
        check(0, "the directory for the places of new entries is made");
        return;
    }
    for (step = 0; ok && step < ROOM_STEPS; step++) {
        int i = step < ROOM_SLOTS ? step : (int)room_random(ROOM_SLOTS);

        if (step == ROOM_STEPS / 2 && d) {
            OPS->put(&mnt, file);
            OPS->put(&mnt, d);
            d = 0;
            ok = unmount_rw() == 0 && mount_flags(0) == 0;
        }
        if (ok && !d) {
            d = names_find(mnt.root, "room");
            file = names_find(mnt.root, "shared");
            ok = d && file;
        }
        if (!ok) {
            break;
        }
        if (slots[i] == ROOM_ABSENT) {
            ok = room_add(d, slots, i, (int)room_random(ROOM_SLOTS), file);
        } else if (room_random(3) == 0) {
            ok = room_double(d, i, file);
        } else {
            room_name(name, i);
            ok = (slots[i] == ROOM_DIR ? OPS->rmdir(&mnt, d, name) : OPS->unlink(&mnt, d, name)) ==
                 0;
            slots[i] = ROOM_ABSENT;
        }
    }
    printf("ext2_hosttest: %d steps: new entries: %d in an empty record, %d behind a name, "
           "%d after the wrap, %d in a new block; %d doubles behind room\n",
           step, room_whole, room_split, room_wrapped, room_grown, room_doubles);
    check(ok, "each new entry stands in the first record with room from the last one's block on, "
              "and a name that is there is refused by each call with no byte changed");
    check(room_whole && room_split && room_wrapped && room_grown && room_doubles,
          "the steps met each kind of place, and a double behind room");
    if (file) {
        OPS->put(&mnt, file);
    }
    names_end_volume(d, 0, "the volume of the places of new entries is clean");
}

#endif
