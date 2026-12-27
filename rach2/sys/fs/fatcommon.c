/*
 * fatcommon.c: what the FAT32 and exFAT drivers both need and neither owns,
 * as fatcommon.h says.
 */

#include "fatcommon.h"

#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../proc/wait_queue.h"
#include "../rtc.h"

/* Names. */

/** Whether a FAT name may not have the code point `cp`: a control
 * character or one of the nine that the long-name rules forbid. */
static int forbidden(uint32_t cp)
{
    static const char set[] = "\"*/:<>?\\|";
    int i;

    if (cp < 0x20) {
        return 1;
    }
    for (i = 0; set[i]; i++) {
        if (cp == (uint32_t)(unsigned char)set[i]) {
            return 1;
        }
    }
    return 0;
}

int fat_name_units(const char *name, uint16_t *units, uint32_t *count)
{
    uint32_t n = 0;
    uint32_t i = 0;
    uint32_t last = 0;

    if (name[0] == '\0' ||
        (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))) {
        return -EINVAL;
    }
    while (name[i]) {
        uint32_t c = (unsigned char)name[i];
        uint32_t cp, extra, k;

        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            return -EINVAL;
        }
        for (k = 0; k < extra; k++) {
            uint32_t cc = (unsigned char)name[i + 1 + k];

            if ((cc & 0xC0) != 0x80) {
                return -EINVAL;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        i += 1 + extra;
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) {
            return -EINVAL;
        }
        if (forbidden(cp)) {
            return -EINVAL;
        }
        if (cp >= 0x10000) {
            if (n + 2 > FAT_NAME_UNITS) {
                return -ENAMETOOLONG;
            }
            units[n++] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            units[n++] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
        } else {
            if (n + 1 > FAT_NAME_UNITS) {
                return -ENAMETOOLONG;
            }
            units[n++] = (uint16_t)cp;
        }
        last = cp;
    }
    if (i > 255) {
        return -ENAMETOOLONG;
    }
    if (last == '.' || last == ' ') {
        return -EINVAL;
    }
    *count = n;
    return 0;
}

/* Names as UTF-8. */

/** Write the code point `cp` as UTF-8 at `out`: the bytes written, or 0
 * when `cap` cannot take them. The caller joins a surrogate pair into one
 * code point first. */
static int put_utf8(uint32_t cp, char *out, uint32_t cap)
{
    if (cp < 0x80) {
        if (cap < 1) {
            return 0;
        }
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (cap < 2) {
            return 0;
        }
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (cap < 3) {
            return 0;
        }
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cap < 4) {
        return 0;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

int fat_units_utf8(const uint16_t *units, uint32_t count, char *out, uint32_t cap)
{
    uint32_t i = 0;
    uint32_t n = 0;

    while (i < count && units[i] != 0) {
        uint32_t cp = units[i++];
        int w;

        if (cp >= 0xD800 && cp < 0xDC00) {
            if (i >= count || units[i] < 0xDC00 || units[i] >= 0xE000) {
                return -EINVAL;
            }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (units[i] - 0xDC00);
            i++;
        } else if (cp >= 0xDC00 && cp < 0xE000) {
            return -EINVAL;
        }
        w = put_utf8(cp, out + n, cap - 1 - n);
        if (w == 0) {
            return -ENAMETOOLONG;
        }
        n += (uint32_t)w;
    }
    for (i++; i < count; i++) {
        if (units[i] != 0xFFFF) {
            return -EINVAL;
        }
    }
    out[n] = '\0';
    return 0;
}

/* The mount options. */

/** Whether the text from `key` to `end` is exactly `word`. */
static int key_is(const char *key, const char *end, const char *word)
{
    while (key < end && *word && *key == *word) {
        key++;
        word++;
    }
    return key == end && *word == '\0';
}

/* One item of the option string: its name from `key` to before `keyend`, and
 * its value from `value`, or NULL with no `=`, to before `end`. */
struct fat_option {
    const char *key, *keyend, *value, *end;
};

/** Take the item at `p`, up to the next comma or the string's end, into `it`:
 * where the next one begins. */
static const char *option_next(const char *p, struct fat_option *it)
{
    it->key = p;
    it->keyend = NULL;
    it->value = NULL;
    for (; *p && *p != ','; p++) {
        if (*p == '=' && !it->value) {
            it->keyend = p;
            it->value = p + 1;
        }
    }
    it->end = p;
    if (!it->keyend) {
        it->keyend = p;
    }
    return *p == ',' ? p + 1 : p;
}

/** Read the number of `it` in `base` into `*value`: 0, or -EINVAL for one with
 * no digits, with anything else in it, or past 32 bits. */
static int option_number(const struct fat_option *it, uint32_t base, uint32_t *value)
{
    const char *p = it->value;
    uint32_t v = 0;

    if (!p || p == it->end) {
        return -EINVAL;
    }
    for (; p < it->end; p++) {
        uint32_t digit = (uint32_t)(*p - '0');

        if (*p < '0' || digit >= base || v > (0xFFFFFFFFu - digit) / base) {
            return -EINVAL;
        }
        v = v * base + digit;
    }
    *value = v;
    return 0;
}

/** Give the option `it` to the one of the three that it names: 0, or -EINVAL.
 * `umask=`, `uid=` and `gid=` are the options Linux's vfat takes and BusyBox
 * passes through; `ro` is the mount flag, accepted when it is given as data. */
static int option_take(const struct fat_option *it, uint32_t *uid, uint32_t *gid, uint32_t *umask)
{
    int rc;

    if (it->key == it->end || (key_is(it->key, it->keyend, "ro") && !it->value)) {
        return 0; /* nothing, as after a trailing comma, or the flag */
    }
    if (key_is(it->key, it->keyend, "uid")) {
        return option_number(it, 10, uid);
    }
    if (key_is(it->key, it->keyend, "gid")) {
        return option_number(it, 10, gid);
    }
    rc = key_is(it->key, it->keyend, "umask") ? option_number(it, 8, umask) : -EINVAL;
    *umask &= 0777u;
    return rc;
}

int fat_parse_options(const char *options, uint32_t *uid, uint32_t *gid, uint32_t *umask)
{
    const char *p = options ? options : "";
    int rc = 0;

    *umask = 022;
    *uid = 0;
    *gid = 0;
    while (rc == 0 && *p) {
        struct fat_option it;

        p = option_next(p, &it);
        rc = option_take(&it, uid, gid, umask);
    }
    return rc;
}

int fat_options_kept(const char *options, uint32_t uid, uint32_t gid, uint32_t umask)
{
    static const char mask[] = "umask";
    const char *p = options ? options : "";
    int rc = 0;

    while (rc == 0 && *p) {
        struct fat_option it;
        uint32_t u = uid, g = gid, m = umask;

        p = option_next(p, &it);
        if (it.value &&
            (key_is(it.key, it.keyend, "fmask") || key_is(it.key, it.keyend, "dmask"))) {
            it.key = mask;
            it.keyend = mask + sizeof(mask) - 1;
        }
        rc = option_take(&it, &u, &g, &m);
        if (rc == 0 && (u != uid || g != gid || m != umask)) {
            rc = -EINVAL;
        }
    }
    return rc;
}

/* The mode the mount gives every entry stands in for the bits FAT cannot
 * store, so a requested mode is cut by the umask before it is compared, as
 * fat_sanitize_mode_change in Linux's vfat does: chmod 0755 on a mount with
 * umask=077 asks for 0700, which is the mount's own. */
int fat_mode_change(uint32_t umask, uint32_t mode, int *read_only)
{
    uint32_t perm = mode & 0777u & ~umask;
    uint32_t writable = 0222u & ~umask;

    if (mode & 07000u) {
        return -EPERM;
    }
    if ((perm & 0555u) != (0555u & ~umask)) {
        return -EPERM;
    }
    if (writable == 0) {
        *read_only = -1;
        return 0;
    }
    if ((perm & 0222u) != 0 && (perm & 0222u) != writable) {
        return -EPERM;
    }
    *read_only = (perm & 0222u) == 0;
    return 0;
}

/* Timestamps. */

/* FAT keeps local time with no zone, and this driver reads it as UTC. The
 * days are counted in 32-bit arithmetic, since the kernel has no 64-bit
 * division. */
int64_t fat_epoch(uint16_t date, uint16_t time)
{
    uint32_t year = 1980 + (date >> 9);
    uint32_t month = (date >> 5) & 0xF;
    uint32_t day = date & 0x1F;
    uint32_t days = 0;
    uint32_t yr;
    static const uint32_t before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    static const uint32_t length[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap;

    if (month < 1 || month > 12 || day < 1) {
        return 315532800; /* 1980-01-01: an unset or broken stamp */
    }
    leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (day > length[month - 1] + (month == 2 && leap ? 1u : 0u) || (time >> 11) > 23 ||
        ((time >> 5) & 0x3F) > 59 || (time & 0x1F) > 29) {
        return 315532800;
    }
    for (yr = 1970; yr < year; yr++) {
        days += (yr % 4 == 0 && (yr % 100 != 0 || yr % 400 == 0)) ? 366 : 365;
    }
    days += before[month - 1] + day - 1;
    if (month > 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) {
        days++;
    }
    return (int64_t)days * 86400 + (int64_t)(time >> 11) * 3600 +
           (int64_t)((time >> 5) & 0x3F) * 60 + (int64_t)(time & 0x1F) * 2;
}

void fat_stamp(int64_t sec, uint16_t *date, uint16_t *time)
{
    uint32_t days, rem, year, month, day;
    static const uint32_t length[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

    if (sec < 315532800) {
        sec = 315532800;
    }
    if (sec > 4294967295LL) {
        sec = 4294967295LL;
    }
    days = (uint32_t)sec / 86400u;
    rem = (uint32_t)sec % 86400u;
    for (year = 1970;; year++) {
        uint32_t in_year = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 366 : 365;

        if (days < in_year) {
            break;
        }
        days -= in_year;
    }
    for (month = 1; month <= 12; month++) {
        uint32_t in_month = length[month - 1];

        if (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) {
            in_month = 29;
        }
        if (days < in_month) {
            break;
        }
        days -= in_month;
    }
    day = days + 1;
    if (year > 2107) {
        year = 2107;
    }
    *date = (uint16_t)(((year - 1980) << 9) | (month << 5) | day);
    *time = (uint16_t)(((rem / 3600) << 11) | (((rem / 60) % 60) << 5) | ((rem % 60) / 2));
}

/* The stamp is the UTC of `rtc_realtime`, converted as `fat_stamp` does. */
void fat_now(uint16_t *date, uint16_t *time, uint8_t *tenth)
{
    int64_t sec, nsec;
    uint32_t days, rem, year, month, day;
    static const uint32_t length[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

    rtc_realtime(&sec, &nsec);
    if (sec < 315532800) {
        sec = 315532800; /* before 1980: the stamp floors at the epoch FAT has */
    }
    if (sec > 4294967295LL) {
        sec = 4294967295LL; /* the 32-bit limit, in 2106, short of FAT's 2107 */
    }
    days = (uint32_t)sec / 86400u; /* 32-bit: the kernel has no 64-bit division */
    rem = (uint32_t)sec % 86400u;
    for (year = 1970;; year++) {
        uint32_t in_year = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 366 : 365;

        if (days < in_year) {
            break;
        }
        days -= in_year;
    }
    for (month = 1; month <= 12; month++) {
        uint32_t in_month = length[month - 1];

        if (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) {
            in_month = 29;
        }
        if (days < in_month) {
            break;
        }
        days -= in_month;
    }
    day = days + 1;
    if (year > 2107) {
        year = 2107;
    }
    *date = (uint16_t)(((year - 1980) << 9) | (month << 5) | day);
    *time = (uint16_t)(((rem / 3600) << 11) | (((rem / 60) % 60) << 5) | ((rem % 60) / 2));
    if (nsec < 0 || nsec >= 1000000000) {
        nsec = 0;
    }
    *tenth = (uint8_t)(((rem % 60) % 2) * 100 + (uint32_t)nsec / 10000000u);
}

/* Identities. */

uint64_t fat_inode(int is_dir, uint32_t first, uint32_t dir_cluster, uint32_t index)
{
    if (is_dir) {
        return first;
    }
    return ((uint64_t)(dir_cluster + 1) << 32) | (uint64_t)(index + 1);
}

/* The allocation hint. */

uint32_t fat_hint_start(uint32_t hint, uint32_t cluster_count)
{
    return hint >= 2 && hint < cluster_count + 2 ? hint : 2;
}

uint32_t fat_hint_next(uint32_t c, uint32_t cluster_count)
{
    return c + 1 < cluster_count + 2 ? c + 1 : 2;
}

/* The dirty-volume walk's bitmap, which one check of a volume has at a time,
 * whatever its type: the mounts of two volumes run side by side. `walk_busy` is
 * taken and given back by an atomic exchange, and who has it alone reads and
 * writes the other two. */

static uint8_t *walk_bits; /* held between acquire and release, else NULL */
static uint32_t walk_pages;
static volatile unsigned int walk_busy;
static wait_queue_t walk_wq;

/** The wait condition of `fat_walk_acquire`: no walk holds the bitmap. */
static int walk_idle(void *arg)
{
    (void)arg;
    return !walk_busy;
}

/** Let the next walk have the bitmap, which the caller has given back. */
static void walk_let_go(void)
{
    (void)arch_atomic_xchg(&walk_busy, 0);
    wq_wake_all(&walk_wq);
}

int fat_walk_test_set(uint32_t c)
{
    uint8_t m = (uint8_t)(1u << (c & 7));

    if (walk_bits[c >> 3] & m) {
        return 1;
    }
    walk_bits[c >> 3] |= m;
    return 0;
}

uint32_t fat_walk_bytes(uint32_t cluster_count)
{
    return cluster_count / 8u + ((cluster_count & 7u) + 2u + 7u) / 8u;
}

/* The bitmap is taken in whole pages after the free frames are counted
 * against them and the reserve, since a walk that took the last frames would
 * starve the cache and the processes the check runs beside; the caller then
 * mounts read-only and says so. The heap's own refusal is the same answer. */
int fat_walk_acquire(uint32_t cluster_count)
{
    uint32_t pages = (fat_walk_bytes(cluster_count) + PAGE_SIZE - 1) / PAGE_SIZE;

    while (arch_atomic_xchg(&walk_busy, 1)) {
        wq_wait_event_nointr(&walk_wq, walk_idle, 0);
    }
    if (frame_free_count() < pages + mem_reserve_frames()) {
        walk_bits = 0;
    } else {
        walk_bits = kalloc_pages(pages, 0);
    }
    if (!walk_bits) {
        walk_let_go();
        return -ENOMEM;
    }
    walk_pages = pages;
    k_memset(walk_bits, 0, (uint32_t)pages * PAGE_SIZE);
    return 0;
}

void fat_walk_release(void)
{
    kfree_pages(walk_bits, walk_pages);
    walk_bits = 0;
    walk_pages = 0;
    walk_let_go();
}

int fat_walk_marked(uint32_t c)
{
    return (walk_bits[c >> 3] & (1u << (c & 7))) != 0;
}
