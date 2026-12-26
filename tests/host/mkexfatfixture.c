/*
 * mkexfatfixture.c: a checker and reader of exFAT volumes, and a builder of
 * them, written from Microsoft's published specification apart from the
 * kernel's driver; the pair of mkfatfixture.c for FAT32.
 *
 *   mkexfatfixture --check IMAGE [OFFSET-SECTORS] [--list] [--dump]
 *   mkexfatfixture --check IMAGE [OFFSET-SECTORS] --read PATH [--out FILE]
 *
 * `--check` walks a volume: both boot regions and their checksums, the FAT,
 * the root's allocation bitmap and up-case table, every entry set the tree
 * reaches with its checksum and its name hash through the up-case table,
 * and every chain against the bitmap. A finding is one line, `check: WHAT:
 * detail`, and the last line is `check: OK: ...` or `check: FAIL: N
 * finding(s)`. `--list` prints every entry; `--dump` prints the fields of
 * the boot sector, the up-case and bitmap entries and the first file set as
 * hex beside the values the specification gives them, which is the record
 * `dev-log/38-exfat/notes.md` keeps of a volume another implementation
 * wrote. `--read PATH` writes a file's bytes to stdout, or to FILE with
 * `--out`, which is how the exfat cases read on the host what the kernel
 * wrote, since mtools does not read exFAT. The builder is the second half of
 * this file, with its usage.
 */

#include "../../tools/image/host_io.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#endif
#include "../../tools/etude/include/etude/args.h"

#define SECTOR 512u

struct vol {
    unsigned char *img;
    size_t bytes;
    unsigned bps_shift, spc_shift, nfats;
    uint64_t length;
    uint32_t fat_offset, fat_length, heap_offset, clusters, root, flags;
    uint32_t active_fat;
    unsigned char *bitmap; /* decoded: one byte per cluster, 0 free */
    uint32_t bitmap_first, upcase_first;
    uint64_t bitmap_length, upcase_length;
    uint16_t *upcase; /* 65536 mappings */
    /* The chain that owns each cluster, by its number in `chains`, 0 for
       none; `chains` counts the chains walked. */
    uint32_t *owner;
    uint32_t chains;
    int findings, files, dirs, list, dump, first_set_dumped;
    /* The root entries the bitmap and the up-case table were taken from. */
    unsigned bitmap_index, upcase_index;
};

/** The little-endian 16-bit field at `p`. */
static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/** The little-endian 32-bit field at `p`. */
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** The little-endian 64-bit field at `p`. */
static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/** Count a finding and print it as `check: TEXT`. */
static void finding(struct vol *v, const char *text)
{
    v->findings++;
    printf("check: %s\n", text);
}

/** The volume's bytes per sector. */
static unsigned bytes_per_sector(const struct vol *v)
{
    return 1u << v->bps_shift;
}

/** The volume's bytes per cluster. */
static unsigned cluster_bytes(const struct vol *v)
{
    return 1u << (v->bps_shift + v->spc_shift);
}

/** The first byte of sector `n` of the volume. */
static unsigned char *sector(const struct vol *v, uint64_t n)
{
    return v->img + n * bytes_per_sector(v);
}

/** The first byte of cluster `c` of the heap. */
static unsigned char *cluster(const struct vol *v, uint32_t c)
{
    return sector(v, v->heap_offset + ((uint64_t)(c - 2) << v->spc_shift));
}

/** Whether `c` is a cluster of the heap. */
static int in_heap(const struct vol *v, uint32_t c)
{
    return c >= 2 && c < v->clusters + 2;
}

/** The entry of cluster `c` in the active FAT. */
static uint32_t fat_entry(const struct vol *v, uint32_t c)
{
    return rd32(sector(v, v->fat_offset + (uint64_t)v->active_fat * v->fat_length) + (size_t)c * 4);
}

/** The boot checksum of the region at sector `first`, over the eleven
 *  sectors before the checksum sector, skipping VolumeFlags and
 *  PercentInUse, which a mount changes. */
static uint32_t boot_checksum(const struct vol *v, uint64_t first)
{
    uint32_t sum = 0;
    unsigned bps = bytes_per_sector(v);
    uint64_t i;

    for (i = 0; i < (uint64_t)bps * 11; i++) {
        if (i == 106 || i == 107 || i == 112)
            continue;
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + sector(v, first)[i];
    }
    return sum;
}

/** The checksum of a set of `count` entries, which skips its own field,
 *  bytes 2 and 3 of the first entry. */
static uint16_t set_checksum(const unsigned char *entries, unsigned count)
{
    uint16_t sum = 0;
    unsigned i;

    for (i = 0; i < count * 32; i++) {
        if (i == 2 || i == 3)
            continue;
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + entries[i]);
    }
    return sum;
}

/** The name hash of `n` units, each up-cased through the volume's table. */
static uint16_t name_hash(const struct vol *v, const uint16_t *units, unsigned n)
{
    uint16_t sum = 0;
    unsigned i;

    for (i = 0; i < n; i++) {
        uint16_t u = v->upcase[units[i]];

        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + (u & 0xFF));
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + (u >> 8));
    }
    return sum;
}

/** The checksum of an up-case table over its `n` stored bytes. */
static uint32_t table_checksum(const unsigned char *p, uint64_t n)
{
    uint32_t sum = 0;
    uint64_t i;

    for (i = 0; i < n; i++)
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + p[i];
    return sum;
}

/** Decompress an up-case table: a 0xFFFF followed by a count is that many
 *  identity mappings; anything else maps the next unit. Returns the number
 *  of mappings filled, 65536 for a whole table. */
static uint32_t decompress_upcase(const unsigned char *stored, uint64_t length, uint16_t *table)
{
    uint64_t at = 0;
    uint32_t u = 0;

    while (at + 1 < length && u < 65536) {
        uint16_t w = rd16(stored + at);

        at += 2;
        if (w == 0xFFFF && at + 1 < length) {
            uint16_t run = rd16(stored + at);

            at += 2;
            while (run-- > 0 && u < 65536) {
                table[u] = (uint16_t)u;
                u++;
            }
        } else {
            table[u++] = w;
        }
    }
    return u;
}

/** The stored bytes a table's first 65536 mappings take. */
static uint64_t upcase_consumed(const unsigned char *stored, uint64_t length)
{
    uint64_t at = 0;
    uint32_t u = 0;

    while (at + 1 < length && u < 65536) {
        uint16_t w = rd16(stored + at);

        at += 2;
        if (w == 0xFFFF && at + 1 < length) {
            u += rd16(stored + at);
            at += 2;
        } else {
            u++;
        }
    }
    return at;
}

/** `n` UTF-16 units as UTF-8 in `out` of `cap` bytes, NUL-terminated. A
 *  surrogate pair is one code point, and the text stops short where `cap`
 *  cannot hold the next. */
static void utf8_of(const uint16_t *units, unsigned n, char *out, size_t cap)
{
    size_t o = 0;
    unsigned i;

    for (i = 0; i < n && o + 5 < cap; i++) {
        uint32_t cp = units[i];

        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n && units[i + 1] >= 0xDC00 &&
            units[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (units[i + 1] - 0xDC00);
            i++;
        }
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else if (cp < 0x800) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = 0;
}

/** A timestamp's fields as text: the 32-bit field, the 10 ms increment and
 *  the UTC offset byte, decoded as the specification lays them out. */
static void stamp_text(uint32_t ts, unsigned char inc, unsigned char off, char *out, size_t cap)
{
    unsigned year = 1980 + (ts >> 25), month = (ts >> 21) & 0xF, day = (ts >> 16) & 0x1F;
    unsigned hour = (ts >> 11) & 0x1F, minute = (ts >> 5) & 0x3F, second = (ts & 0x1F) * 2;
    int valid = (off & 0x80) != 0;
    int units = (int)(off & 0x7F);

    if (units >= 64)
        units -= 128; /* a signed 7-bit count of 15-minute steps */
    second += inc / 100;
    snprintf(out, cap, "%04u-%02u-%02u %02u:%02u:%02u.%02u %s%d", year, month, day, hour, minute,
             second, inc % 100, valid ? "utc" : "local", valid ? units * 15 : 0);
}

/* ---- the walk ---- */

static long walk_chain(struct vol *v, uint32_t first, uint64_t length, int nofat, const char *path);

static void check_dir(struct vol *v, uint32_t first, uint64_t length, int nofat, const char *path,
                      int depth);

/**
 * Own every cluster of a chain and count it; a chain is read from the FAT,
 * or, with NoFatChain, as `length` bytes of consecutive clusters. A length
 * of zero on a FAT chain is the root's, whose length no entry records.
 * Returns the count, or -1 after a finding named for `path`: a cluster out
 * of the heap, a loop, a cross-link with another chain, a cluster free in
 * the bitmap, a FAT chain that ends in a free or bad entry, or a chain
 * short of `length`. A FAT chain longer than `length` is a finding too, of
 * the surplus, and keeps its count.
 */
static long walk_chain(struct vol *v, uint32_t first, uint64_t length, int nofat, const char *path)
{
    char text[400];
    uint32_t id = ++v->chains;
    uint32_t c = first;
    long count = 0;
    uint64_t need = (length + cluster_bytes(v) - 1) / cluster_bytes(v);

    while (c != 0 && (!nofat || (uint64_t)count < need)) {
        uint32_t next;

        if (!in_heap(v, c)) {
            snprintf(text, sizeof(text), "out of range: %s", path);
            finding(v, text);
            return -1;
        }
        if (v->owner[c] == id) {
            snprintf(text, sizeof(text), "loop: %s", path);
            finding(v, text);
            return -1;
        }
        if (v->owner[c] != 0) {
            snprintf(text, sizeof(text), "cross-link: %s", path);
            finding(v, text);
            return -1;
        }
        if (!v->bitmap[c - 2]) {
            snprintf(text, sizeof(text), "cluster free in the bitmap: %s", path);
            finding(v, text);
            return -1;
        }
        v->owner[c] = id;
        count++;
        if (nofat) {
            c++;
            continue;
        }
        next = fat_entry(v, c);
        if (next == 0xFFFFFFFFu)
            break;
        if (next == 0xFFFFFFF7u || next < 2) {
            snprintf(text, sizeof(text), "chain ends in a %s entry: %s", next == 0 ? "free" : "bad",
                     path);
            finding(v, text);
            return -1;
        }
        c = next;
    }
    if ((uint64_t)count < need) {
        snprintf(text, sizeof(text), "short chain: %s", path);
        finding(v, text);
        return -1;
    }
    if (!nofat && length != 0 && (uint64_t)count > need) {
        snprintf(text, sizeof(text), "surplus: %s (%lu clusters)", path,
                 (unsigned long)((uint64_t)count - need));
        finding(v, text);
    }
    return count;
}

/** Entry `i` of a directory of the `ncl` clusters `cl`, or NULL past the
 *  last. */
static const unsigned char *dir_entry(const struct vol *v, const uint32_t *cl, unsigned ncl,
                                      unsigned i)
{
    unsigned per = cluster_bytes(v) / 32;

    if (i / per >= ncl)
        return 0;
    return cluster(v, cl[i / per]) + (i % per) * 32;
}

/** Print the `n` entries of a set at `e` as hex, for `--dump`. */
static void dump_set(const unsigned char *e, unsigned n)
{
    unsigned i, k;

    for (i = 0; i < n; i++) {
        printf("dump: set entry %u:", i);
        for (k = 0; k < 32; k++)
            printf("%s%02x", k % 8 == 0 ? "  " : " ", e[i * 32 + k]);
        printf("\n");
    }
}

/**
 * Walk the directory `path` at `first`, `length` bytes for a NoFatChain one
 * or else its FAT chain, and every set and subdirectory in it. Each set is
 * read entry by entry, since its clusters need not be adjacent, and checked
 * for its secondary count, its stream extension second and its name entries
 * after it, every secondary in use, the units past NameLength zero, its name
 * hash, its name unlike every other in the directory once up-cased, its
 * lengths, AllocationPossible, and its chain and any vendor allocation's.
 *
 * A set whose checksum alone fails is the state a stop between the two
 * writes of a change that straddles a sector leaves, which a repair fixes by
 * writing the checksum again; it is named `checksum-only`. In-use
 * secondaries outside a set are what a stop before a file entry's write
 * leaves; they are named `orphan secondaries`. A directory 32 levels down is
 * a finding, since the kernel's walk descends at most 32 levels.
 */
static void check_dir(struct vol *v, uint32_t first, uint64_t length, int nofat, const char *path,
                      int depth)
{
    char text[1400], child[1200], name[800];
    uint32_t *cl;
    unsigned ncl = 0, i, orphans = 0, nnames = 0;
    uint32_t c = first;
    long n;
    uint16_t (*upnames)[256] = malloc(sizeof(*upnames) * 4096);

    if (depth >= 32) {
        snprintf(text, sizeof(text), "depth: %s", path);
        finding(v, text);
        return;
    }
    n = walk_chain(v, first, length, nofat, path);
    if (n < 0)
        return;
    cl = malloc(sizeof(uint32_t) * (size_t)n);
    if (!cl || !upnames) {
        finding(v, "out of memory");
        free(cl);
        free(upnames);
        return;
    }
    while (ncl < (unsigned)n) {
        cl[ncl++] = c;
        c = nofat ? c + 1 : fat_entry(v, c);
    }
    v->dirs++;
    for (i = 0;; i++) {
        const unsigned char *e = dir_entry(v, cl, ncl, i);
        unsigned type, secondaries, k, nlen, got = 0;
        int checksum_bad = 0;
        uint16_t units[255];
        const unsigned char *stream = 0;
        uint16_t sum;

        if (!e || e[0] == 0x00)
            break;
        type = e[0];
        if (!(type & 0x80))
            continue; /* not in use */
        if (type == 0x81) {
            if (i > v->bitmap_index) {
                snprintf(text, sizeof(text), "a second bitmap entry in %s", path);
                finding(v, text);
            }
            continue;
        }
        if (type == 0x82) {
            if (i > v->upcase_index) {
                snprintf(text, sizeof(text), "a second up-case table entry in %s", path);
                finding(v, text);
            }
            continue;
        }
        if (type == 0xA0) {
            /* A GUID entry is a set of one, its checksum over itself. */
            if (e[1] != 0 || set_checksum(e, 1) != rd16(e + 2)) {
                snprintf(text, sizeof(text),
                         "GUID entry with a bad SecondaryCount or checksum in %s", path);
                finding(v, text);
            }
            continue;
        }
        if (type == 0x83 || type == 0xA1) {
            /* The label and TexFAT padding: primaries with no set. */
            continue;
        }
        if (type & 0x40) {
            /* An in-use secondary outside a set is an orphan. */
            orphans++;
            continue;
        }
        if (type != 0x85) {
            snprintf(text, sizeof(text), "unknown primary entry 0x%02x in %s", type, path);
            finding(v, text);
            continue;
        }
        secondaries = e[1];
        if (secondaries < 2) {
            snprintf(text, sizeof(text), "set with %u secondaries in %s", secondaries, path);
            finding(v, text);
            continue;
        }
        {
            const unsigned char *last = dir_entry(v, cl, ncl, i + secondaries);

            if (!last) {
                snprintf(text, sizeof(text), "set past the end of %s", path);
                finding(v, text);
                break;
            }
        }
        {
            static unsigned char set[256 * 32];

            for (k = 0; k <= secondaries; k++)
                memcpy(set + k * 32, dir_entry(v, cl, ncl, i + k), 32);
            sum = set_checksum(set, secondaries + 1);
            checksum_bad = sum != rd16(set + 2);
            if (set[32] != 0xC0) {
                snprintf(text, sizeof(text), "set without a stream extension second in %s", path);
                finding(v, text);
                i += secondaries;
                continue;
            }
            stream = set + 32;
            nlen = stream[3];
            /* Every entry after the primary is an in-use secondary. */
            for (k = 1; k <= secondaries; k++) {
                if ((set[k * 32] & 0xC0) != 0xC0) {
                    snprintf(text, sizeof(text),
                             "an entry of a set that is not an in-use secondary in %s", path);
                    finding(v, text);
                    break;
                }
            }
            /* ceil(NameLength / 15) name entries follow the stream. */
            for (k = 2; k <= secondaries && k < 2 + (nlen + 14) / 15; k++) {
                const unsigned char *ne = set + k * 32;
                unsigned m;

                if (ne[0] != 0xC1) {
                    snprintf(text, sizeof(text),
                             "name entries not consecutive after the stream in %s", path);
                    finding(v, text);
                    break;
                }
                for (m = 0; m < 15 && got < nlen && got < 255; m++)
                    units[got++] = rd16(ne + 2 + m * 2);
            }
            for (; k <= secondaries; k++) {
                if (set[k * 32] == 0xC1) {
                    snprintf(text, sizeof(text), "a name entry past the name in %s", path);
                    finding(v, text);
                    break;
                }
                if (!(set[k * 32] & 0x20)) {
                    snprintf(text, sizeof(text), "a critical secondary after the name in %s", path);
                    finding(v, text);
                    break;
                }
            }
            if (stream[1] & 0xFC) {
                snprintf(text, sizeof(text), "reserved GeneralSecondaryFlags bits set in %s", path);
                finding(v, text);
            }
            if (got != nlen || nlen == 0) {
                snprintf(text, sizeof(text), "name of %u units in entries for %u in %s", nlen, got,
                         path);
                finding(v, text);
                i += secondaries;
                continue;
            }
            /* The units past NameLength in the name entries are zero. */
            {
                unsigned seen = 0, bad = 0;

                for (k = 2; k <= secondaries && !bad; k++) {
                    const unsigned char *ne = set + k * 32;
                    unsigned m;

                    if (ne[0] != 0xC1)
                        continue;
                    for (m = 0; m < 15; m++, seen++)
                        if (seen >= nlen && rd16(ne + 2 + m * 2) != 0)
                            bad = 1;
                }
                if (bad) {
                    utf8_of(units, nlen, name, sizeof(name));
                    snprintf(text, sizeof(text),
                             "name entries with units past NameLength %u: %s/%s", nlen, path, name);
                    finding(v, text);
                }
            }
            if (name_hash(v, units, nlen) != rd16(stream + 4)) {
                utf8_of(units, nlen, name, sizeof(name));
                snprintf(text, sizeof(text), "name hash %04x, stored %04x: %s/%s",
                         name_hash(v, units, nlen), rd16(stream + 4), path, name);
                finding(v, text);
            }
            utf8_of(units, nlen, name, sizeof(name));
            snprintf(child, sizeof(child), "%s/%s", path, name);
            /* Two names that up-case alike in one directory are one name. */
            if (nnames == 4096) {
                snprintf(text, sizeof(text),
                         "a directory with more names than the check compares: %s", path);
                finding(v, text);
            }
            if (nnames < 4096) {
                unsigned m, q;

                for (q = 0; q < nlen; q++)
                    upnames[nnames][q] = v->upcase[units[q]];
                upnames[nnames][nlen] = 0;
                for (m = 0; m < nnames; m++) {
                    for (q = 0; q <= nlen; q++)
                        if (upnames[m][q] != upnames[nnames][q])
                            break;
                    if (q > nlen) {
                        snprintf(text, sizeof(text), "duplicate name: %s", child);
                        finding(v, text);
                        break;
                    }
                }
                nnames++;
            }
            if (checksum_bad) {
                snprintf(text, sizeof(text), "checksum-only: %s (stored %04x, computed %04x)",
                         child, rd16(set + 2), sum);
                finding(v, text);
            }
            if (v->dump && !v->first_set_dumped && !(rd16(set + 4) & 0x10)) {
                char ct[64], mt[64], at[64];

                v->first_set_dumped = 1;
                printf("dump: first file set: %s\n", child);
                dump_set(set, secondaries + 1);
                stamp_text(rd32(set + 8), set[20], set[22], ct, sizeof(ct));
                stamp_text(rd32(set + 12), set[21], set[23], mt, sizeof(mt));
                stamp_text(rd32(set + 16), 0, set[24], at, sizeof(at));
                printf("dump: created %s; modified %s; accessed %s\n", ct, mt, at);
                printf("dump: stream flags %02x, name length %u, hash %04x, valid length %llu, "
                       "first %u, length %llu\n",
                       stream[1], nlen, rd16(stream + 4), (unsigned long long)rd64(stream + 8),
                       rd32(stream + 20), (unsigned long long)rd64(stream + 24));
            }
            /* A vendor allocation's clusters are the set's too. */
            for (k = 2; k <= secondaries; k++) {
                const unsigned char *ve = set + k * 32;

                if (ve[0] == 0xE1 && (ve[1] & 0x01) && rd32(ve + 20) != 0) {
                    utf8_of(units, nlen, name, sizeof(name));
                    snprintf(child, sizeof(child), "%s/%s (vendor allocation)", path, name);
                    walk_chain(v, rd32(ve + 20), rd64(ve + 24), (ve[1] & 0x02) != 0, child);
                }
            }
            {
                int is_dir = (rd16(set + 4) & 0x10) != 0;
                int nofat_child = (stream[1] & 0x02) != 0;
                int possible = (stream[1] & 0x01) != 0;
                uint32_t fc = rd32(stream + 20);
                uint64_t dl = rd64(stream + 24), vdl = rd64(stream + 8);

                if (v->list)
                    printf("check: entry %s %s %u %llu%s\n", child, is_dir ? "dir" : "file", fc,
                           (unsigned long long)dl, nofat_child ? " nofat" : "");
                if (vdl > dl || (is_dir && vdl != dl)) {
                    snprintf(text, sizeof(text),
                             "valid length past the length, or a directory's short of it: %s",
                             child);
                    finding(v, text);
                }
                if (!possible) {
                    snprintf(text, sizeof(text), "stream without AllocationPossible: %s", child);
                    finding(v, text);
                }
                if (is_dir) {
                    if (fc == 0) {
                        snprintf(text, sizeof(text), "directory with no cluster: %s", child);
                        finding(v, text);
                    } else {
                        check_dir(v, fc, dl, nofat_child, child, depth + 1);
                    }
                } else {
                    v->files++;
                    if (fc == 0) {
                        if (dl != 0) {
                            snprintf(text, sizeof(text), "short chain: %s", child);
                            finding(v, text);
                        }
                    } else {
                        walk_chain(v, fc, dl, nofat_child, child);
                    }
                }
            }
            i += secondaries;
        }
    }
    if (orphans) {
        snprintf(text, sizeof(text), "orphan secondaries: %u in %s", orphans, path[0] ? path : "/");
        finding(v, text);
    }
    free(cl);
    free(upnames);
}

/* ---- the boot regions and the root's objects ---- */

/**
 * Check the boot regions and take the volume's geometry from the main boot
 * sector: the name, JumpBoot, the zeroed fields, the revision, the shifts
 * and the FAT count, the signatures, the FAT and heap inside the volume, the
 * root in the heap, and the active FAT present. Returns -1 after a finding
 * that leaves nothing to walk, and 0 otherwise. Media failure, checksum
 * sectors whose words differ, a checksum of either region, a backup that
 * differs from the main outside VolumeFlags and PercentInUse, and the FAT's
 * first two entries are findings that let the walk go on.
 */
static int check_boot(struct vol *v)
{
    const unsigned char *b = v->img;
    char text[200];
    uint64_t stored, computed;
    unsigned i;

    if (v->bytes < 24 * SECTOR) {
        finding(v, "boot: an image shorter than the two boot regions");
        return -1;
    }
    if (memcmp(b + 3, "EXFAT   ", 8) != 0) {
        finding(v, "boot: not an exFAT boot sector");
        return -1;
    }
    if (b[0] != 0xEB || b[1] != 0x76 || b[2] != 0x90) {
        finding(v, "boot: JumpBoot");
        return -1;
    }
    for (i = 113; i < 120; i++) {
        if (b[i] != 0) {
            finding(v, "boot: Reserved is not zero");
            return -1;
        }
    }
    if (rd16(b + 104) != 0x0100) {
        finding(v, "boot: FileSystemRevision is not 1.00");
        return -1;
    }
    for (i = 11; i < 64; i++) {
        if (b[i] != 0) {
            finding(v, "boot: MustBeZero is not zero");
            return -1;
        }
    }
    v->bps_shift = b[108];
    v->spc_shift = b[109];
    v->nfats = b[110];
    if (v->bps_shift < 9 || v->bps_shift > 12 || v->bps_shift + v->spc_shift > 25 ||
        (v->nfats != 1 && v->nfats != 2)) {
        finding(v, "boot: a shift or a FAT count out of range");
        return -1;
    }
    if (rd16(b + 510) != 0xAA55) {
        finding(v, "boot: signature");
        return -1;
    }
    v->length = rd64(b + 72);
    v->fat_offset = rd32(b + 80);
    v->fat_length = rd32(b + 84);
    v->heap_offset = rd32(b + 88);
    v->clusters = rd32(b + 92);
    v->root = rd32(b + 96);
    v->flags = rd16(b + 106);
    v->active_fat = v->flags & 1;
    if (v->length > v->bytes / bytes_per_sector(v) || v->length < 24) {
        finding(v, "boot: volume length past the image, or shorter than the boot regions");
        return -1;
    }
    for (i = 1; i <= 8; i++) {
        if (rd32(sector(v, i) + bytes_per_sector(v) - 4) != 0xAA550000u ||
            rd32(sector(v, 12 + i) + bytes_per_sector(v) - 4) != 0xAA550000u) {
            finding(v, "boot: an extended boot sector without its signature");
            return -1;
        }
    }
    if (v->fat_offset < 24 ||
        (uint64_t)v->fat_offset + (uint64_t)v->fat_length * v->nfats > v->heap_offset) {
        finding(v, "boot: the FAT region does not fit between the boot regions and the heap");
        return -1;
    }
    if ((uint64_t)v->fat_length * bytes_per_sector(v) < ((uint64_t)v->clusters + 2) * 4) {
        finding(v, "boot: a FAT shorter than the clusters");
        return -1;
    }
    if (v->heap_offset + ((uint64_t)v->clusters << v->spc_shift) > v->length) {
        finding(v, "boot: the heap past the volume");
        return -1;
    }
    if (!in_heap(v, v->root)) {
        finding(v, "boot: the root outside the heap");
        return -1;
    }
    if (v->active_fat >= v->nfats) {
        finding(v, "boot: the active FAT is not there");
        return -1;
    }
    if (v->flags & 4) {
        finding(v, "boot: media failure flagged");
    }
    for (i = 4; i < bytes_per_sector(v); i += 4) {
        if (rd32(sector(v, 11) + i) != rd32(sector(v, 11)) ||
            rd32(sector(v, 23) + i) != rd32(sector(v, 23))) {
            finding(v, "boot: a checksum sector whose words do not repeat");
            break;
        }
    }
    computed = boot_checksum(v, 0);
    stored = rd32(sector(v, 11));
    if (computed != stored) {
        snprintf(text, sizeof(text), "boot: main checksum %08llx, stored %08llx",
                 (unsigned long long)computed, (unsigned long long)stored);
        finding(v, text);
    }
    computed = boot_checksum(v, 12);
    stored = rd32(sector(v, 23));
    if (computed != stored) {
        snprintf(text, sizeof(text), "boot: backup checksum %08llx, stored %08llx",
                 (unsigned long long)computed, (unsigned long long)stored);
        finding(v, text);
    }
    for (i = 0; i < bytes_per_sector(v); i++) {
        if (i == 106 || i == 107 || i == 112)
            continue;
        if (b[i] != sector(v, 12)[i]) {
            finding(v, "boot: the backup boot sector differs from the main");
            break;
        }
    }
    if (fat_entry(v, 0) != 0xFFFFFFF8u || fat_entry(v, 1) != 0xFFFFFFFFu) {
        finding(v, "the FAT's first two entries");
    }
    if (v->dump) {
        printf(
            "dump: boot: FileSystemName %.8s; VolumeLength %llu; FatOffset %u; FatLength %u; "
            "ClusterHeapOffset %u; ClusterCount %u; FirstClusterOfRootDirectory %u; VolumeFlags "
            "%04x; "
            "BytesPerSectorShift %u; SectorsPerClusterShift %u; NumberOfFats %u; PercentInUse %u; "
            "main checksum %08llx; backup checksum %08llx\n",
            (const char *)b + 3, (unsigned long long)v->length, v->fat_offset, v->fat_length,
            v->heap_offset, v->clusters, v->root, v->flags, v->bps_shift, v->spc_shift, v->nfats,
            b[112], (unsigned long long)rd32(sector(v, 11)),
            (unsigned long long)rd32(sector(v, 23)));
        printf("dump: FAT[0] %08x FAT[1] %08x\n", fat_entry(v, 0), fat_entry(v, 1));
    }
    return 0;
}

/** The bytes of a system object, whose clusters the FAT chains: `length`
 *  bytes from `first` into `out`, bounded; the count copied, or -1 for a
 *  chain that ends, leaves the heap or loops. */
static long read_object(const struct vol *v, uint32_t first, uint64_t length, unsigned char *out)
{
    uint32_t c = first;
    uint64_t done = 0;
    unsigned long steps = 0;

    while (done < length) {
        uint64_t take = length - done < cluster_bytes(v) ? length - done : cluster_bytes(v);
        uint32_t next;

        if (!in_heap(v, c) || steps++ > v->clusters)
            return -1;
        memcpy(out + done, cluster(v, c), (size_t)take);
        done += take;
        if (done >= length)
            break;
        next = fat_entry(v, c);
        if (next == 0xFFFFFFFFu)
            return -1; /* the chain ends before the length */
        c = next;
    }
    return (long)done;
}

/** Load the bitmap and the up-case table, found in the root before
 *  anything is walked; the root's own clusters are read through the FAT.
 *  Returns 0, or -1 after a finding that leaves nothing to walk. */
static int load_objects(struct vol *v)
{
    char text[200];
    uint32_t c = v->root;
    unsigned steps = 0;
    uint64_t i, need;
    unsigned char *stored;

    v->bitmap = calloc(v->clusters, 1);
    v->upcase = malloc(65536 * sizeof(uint16_t));
    v->owner = calloc((size_t)v->clusters + 2, sizeof(uint32_t));
    if (!v->bitmap || !v->upcase || !v->owner) {
        finding(v, "out of memory");
        return -1;
    }
    while (in_heap(v, c) && steps++ < v->clusters) {
        unsigned k, per = cluster_bytes(v) / 32;
        const unsigned char *cl = cluster(v, c);
        uint32_t next;

        for (k = 0; k < per; k++) {
            const unsigned char *e = cl + k * 32;

            if (e[0] == 0x00)
                break;
            if (e[0] == 0x81 && !(e[1] & 1) && v->bitmap_first == 0) {
                v->bitmap_first = rd32(e + 20);
                v->bitmap_length = rd64(e + 24);
                v->bitmap_index = k;
                if (v->dump)
                    printf("dump: bitmap entry: type %02x flags %02x FirstCluster %u DataLength "
                           "%llu\n",
                           e[0], e[1], v->bitmap_first, (unsigned long long)v->bitmap_length);
            } else if (e[0] == 0x82 && v->upcase_first == 0) {
                v->upcase_first = rd32(e + 20);
                v->upcase_length = rd64(e + 24);
                v->upcase_index = k;
                if (v->dump)
                    printf("dump: up-case entry: type %02x TableChecksum %08x FirstCluster %u "
                           "DataLength %llu\n",
                           e[0], rd32(e + 4), v->upcase_first,
                           (unsigned long long)v->upcase_length);
                if (!in_heap(v, v->upcase_first) || v->upcase_length < 2 ||
                    v->upcase_length > 131072 || (v->upcase_length & 1)) {
                    finding(v, "up-case table outside the heap or of an impossible length");
                    return -1;
                }
                stored = malloc((size_t)v->upcase_length);
                if (!stored || read_object(v, v->upcase_first, v->upcase_length, stored) < 0) {
                    finding(v, "up-case table's chain does not cover its length");
                    free(stored);
                    return -1;
                }
                if (table_checksum(stored, v->upcase_length) != rd32(e + 4)) {
                    snprintf(text, sizeof(text), "up-case checksum %08x, stored %08x",
                             table_checksum(stored, v->upcase_length), rd32(e + 4));
                    finding(v, text);
                }
                {
                    uint32_t u = decompress_upcase(stored, v->upcase_length, v->upcase);
                    uint32_t m;

                    if (u != 65536) {
                        snprintf(text, sizeof(text), "up-case table expands to %u mappings", u);
                        finding(v, text);
                        while (u < 65536) {
                            v->upcase[u] = (uint16_t)u;
                            u++;
                        }
                    } else if (upcase_consumed(stored, v->upcase_length) != v->upcase_length) {
                        finding(v, "up-case table with bytes past its last mapping");
                    }
                    /* Code points below 128 map to themselves, a-z to A-Z. */
                    for (m = 0; m < 128; m++) {
                        uint16_t want = (uint16_t)(m >= 'a' && m <= 'z' ? m - 32 : m);

                        if (v->upcase[m] != want) {
                            finding(
                                v, "up-case table without the mandatory mappings of the first 128");
                            break;
                        }
                    }
                    if (v->dump)
                        printf("dump: up-case: %llu stored bytes, 'a' maps to %04x, U+00E9 to "
                               "%04x, U+00FF to %04x\n",
                               (unsigned long long)v->upcase_length, v->upcase['a'],
                               v->upcase[0xE9], v->upcase[0xFF]);
                }
                free(stored);
            }
        }
        next = fat_entry(v, c);
        if (next == 0xFFFFFFFFu)
            break;
        c = next;
    }
    if (v->bitmap_first == 0 || v->upcase_first == 0) {
        finding(v, "the root has no bitmap or no up-case table");
        return -1;
    }
    need = ((uint64_t)v->clusters + 7) / 8;
    if (!in_heap(v, v->bitmap_first) || v->bitmap_length < need) {
        finding(v, "bitmap entry outside the heap or too short");
        return -1;
    }
    stored = malloc((size_t)need);
    if (!stored || read_object(v, v->bitmap_first, need, stored) < 0) {
        finding(v, "bitmap's chain does not cover its length");
        free(stored);
        return -1;
    }
    for (i = 0; i < v->clusters; i++)
        v->bitmap[i] = (stored[i / 8] >> (i % 8)) & 1;
    free(stored);
    return 0;
}

/** Check a contiguous extent without rounding its length past UINT64_MAX. */
static int read_extent(const struct vol *v, uint32_t first, uint64_t length)
{
    uint64_t count = length / cluster_bytes(v) + (length % cluster_bytes(v) != 0);

    return count != 0 && in_heap(v, first) && count <= v->clusters - (first - 2);
}

/** Export DataLength bytes, replacing bytes past ValidDataLength with zeros. */
static int export_file(struct vol *v, uint32_t first, uint64_t length, uint64_t valid, int nofat)
{
    static const unsigned char zeros[4096];
    uint64_t done = 0;
    uint32_t c = first, steps = 0;

    if (valid > length || (length && nofat && !read_extent(v, first, length))) {
        fprintf(stderr, "mkexfatfixture: invalid file extent or valid length\n");
        return 1;
    }
    while (done < length) {
        size_t take, data;

        if (!in_heap(v, c) || steps++ >= v->clusters) {
            fprintf(stderr, "mkexfatfixture: file chain does not cover its length\n");
            return 1;
        }
        take = length - done < cluster_bytes(v) ? (size_t)(length - done) : cluster_bytes(v);
        data = done < valid ? (valid - done < take ? (size_t)(valid - done) : take) : 0;
        if (data && fwrite(cluster(v, c), 1, data, stdout) != data)
            break;
        done += data;
        take -= data;
        while (take) {
            size_t n = take < sizeof(zeros) ? take : sizeof(zeros);

            if (fwrite(zeros, 1, n, stdout) != n)
                break;
            done += n;
            take -= n;
        }
        if (take)
            break;
        c = nofat ? c + 1 : fat_entry(v, c);
    }
    if (done != length || fflush(stdout) != 0) {
        fprintf(stderr, "mkexfatfixture: cannot write file data\n");
        return 1;
    }
    return 0;
}

/**
 * Export the file at `path` through its FAT chain or contiguous extent.
 * Compare components in place so their lengths cannot overrun a copy.
 * Returns 0, or 1 when the path names no file or the export fails.
 */
static int read_path(struct vol *v, const char *path)
{
    uint32_t first = v->root;
    uint64_t length = 0, valid = 0;
    int nofat = 0, is_dir = 1;
    const char *p = path;

    while (*p) {
        const char *slash;
        size_t n;
        uint32_t *cl;
        unsigned ncl = 0, i, found = 0;
        uint32_t c = first;
        long nc;

        while (*p == '/')
            p++;
        if (!*p)
            break;
        slash = strchr(p, '/');
        n = slash ? (size_t)(slash - p) : strlen(p);
        if (!is_dir)
            return 1;
        if (nofat && !read_extent(v, first, length)) {
            fprintf(stderr, "mkexfatfixture: directory extent outside the heap\n");
            return 1;
        }
        nc = nofat ? (long)(length / cluster_bytes(v) + (length % cluster_bytes(v) != 0)) : 0;
        if (!nofat) {
            uint32_t x = first;
            unsigned long steps = 0;

            while (in_heap(v, x) && steps++ < v->clusters) {
                nc++;
                x = fat_entry(v, x);
                if (x == 0xFFFFFFFFu)
                    break;
            }
        }
        cl = malloc(sizeof(uint32_t) * (size_t)(nc > 0 ? nc : 1));
        if (!cl)
            return 1;
        while (ncl < (unsigned)nc) {
            cl[ncl++] = c;
            c = nofat ? c + 1 : fat_entry(v, c);
        }
        for (i = 0; !found; i++) {
            const unsigned char *e = dir_entry(v, cl, ncl, i);
            unsigned secondaries, k, nlen, got = 0;
            uint16_t units[255];
            char name[800];

            if (!e || e[0] == 0x00)
                break;
            if (e[0] != 0x85)
                continue;
            secondaries = e[1];
            if (secondaries < 2 || !dir_entry(v, cl, ncl, i + secondaries))
                continue;
            nlen = dir_entry(v, cl, ncl, i + 1)[3];
            for (k = 2; k <= secondaries; k++) {
                const unsigned char *ne = dir_entry(v, cl, ncl, i + k);
                unsigned m;

                if (ne[0] != 0xC1)
                    continue;
                for (m = 0; m < 15 && got < nlen; m++)
                    units[got++] = rd16(ne + 2 + m * 2);
            }
            utf8_of(units, got, name, sizeof(name));
            if (strlen(name) == n && memcmp(name, p, n) == 0) {
                const unsigned char *st = dir_entry(v, cl, ncl, i + 1);

                found = 1;
                is_dir = (rd16(e + 4) & 0x10) != 0;
                first = rd32(st + 20);
                length = rd64(st + 24);
                valid = rd64(st + 8);
                nofat = (st[1] & 0x02) != 0;
            }
            i += secondaries;
        }
        free(cl);
        if (!found) {
            fprintf(stderr, "mkexfatfixture: path not found\n");
            return 1;
        }
        p += n;
    }
    if (is_dir)
        return 1;
    return export_file(v, first, length, valid, nofat);
}

/* The arguments of the `--check` command. */
struct check_args {
    const char *image;     /* the image file */
    const char *read_what; /* the path `--read` exports, or 0 */
    const char *out;       /* the file `--out` names, or 0 for stdout */
    uint64_t offset;       /* the volume's first sector in the image */
};

/**
 * Read the `--check` command's arguments in `argv` into `a`, and `--list` and
 * `--dump` into `v`. Returns 0, or 2 after the usage for arguments that name
 * no image or give `--out` without `--read`.
 */
static int check_args(int argc, char **argv, struct vol *v, struct check_args *a)
{
    int i;

    memset(a, 0, sizeof(*a));
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0)
            continue;
        else if (strcmp(argv[i], "--read") == 0 && i + 1 < argc)
            a->read_what = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            a->out = argv[++i];
        else if (strcmp(argv[i], "--list") == 0)
            v->list = 1;
        else if (strcmp(argv[i], "--dump") == 0)
            v->dump = 1;
        else if (!a->image)
            a->image = argv[i];
        else if (host_image_number(argv[i], &a->offset) != 0) {
            fprintf(stderr, "mkexfatfixture: invalid sector offset: %s\n", argv[i]);
            return 2;
        }
    }
    if (!a->image || (a->out && !a->read_what)) {
        fprintf(stderr, "usage: mkexfatfixture --check IMAGE [OFFSET-SECTORS] [--list] [--dump]\n"
                        "       mkexfatfixture --check IMAGE [OFFSET-SECTORS] --read PATH "
                        "[--out FILE]\n");
        return 2;
    }
    return 0;
}

/** Send exported file bytes unchanged to stdout or its named replacement. */
static int read_output(const char *path)
{
    if (path && !host_image_open(path, "wb", stdout)) {
        fprintf(stderr, "mkexfatfixture: cannot write %s\n", path);
        return 2;
    }
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) < 0) {
        fprintf(stderr, "mkexfatfixture: cannot set binary output\n");
        return 2;
    }
#endif
    return 0;
}

/**
 * The `--check` command over the image and the optional sector offset in
 * `argv`. After the boot regions and the root's objects, it walks the
 * bitmap's and the up-case table's chains first, so they own their
 * clusters, then the tree, and counts as lost the clusters the bitmap
 * allocates and nothing reached. With `--read` it exports a file instead of
 * walking. Returns 0 for a volume with no finding, 1 for one with findings
 * or an export that fails, and 2 for a usage error or an image it cannot
 * read.
 */
static int check_main(int argc, char **argv)
{
    struct vol v;
    struct check_args a;
    FILE *f;
    const char *image;
    uint64_t offset;
    int64_t length;
    long n;
    uint64_t c, allocated = 0, reached = 0;
    char text[200];

    memset(&v, 0, sizeof(v));
    if (check_args(argc, argv, &v, &a) != 0)
        return 2;
    image = a.image;
    offset = a.offset;
    f = host_image_open(image, "rb", NULL);
    if (!f) {
        fprintf(stderr, "mkexfatfixture: cannot open %s\n", image);
        return 2;
    }
    if (host_image_seek(f, 0, SEEK_END) != 0 || (length = host_image_tell(f)) < 0 ||
        offset > (uint64_t)length / SECTOR || (uint64_t)length - offset * SECTOR > SIZE_MAX) {
        fprintf(stderr, "mkexfatfixture: invalid image region: %s\n", image);
        fclose(f);
        return 2;
    }
    v.bytes = (size_t)((uint64_t)length - offset * SECTOR);
    v.img = malloc(v.bytes ? v.bytes : 1);
    if (!v.img || host_image_sector(f, offset) != 0 || fread(v.img, 1, v.bytes, f) != v.bytes) {
        fprintf(stderr, "mkexfatfixture: cannot read %s\n", image);
        fclose(f);
        free(v.img);
        return 2;
    }
    fclose(f);
    if (check_boot(&v) != 0 || load_objects(&v) != 0) {
        printf("check: FAIL: %d finding(s)\n", v.findings);
        return 1;
    }
    if (a.read_what) {
        if (read_output(a.out) != 0)
            return 2;
        return read_path(&v, a.read_what);
    }
    n = walk_chain(&v, v.bitmap_first, v.bitmap_length, 0, "(bitmap)");
    if (n >= 0)
        walk_chain(&v, v.upcase_first, v.upcase_length, 0, "(up-case table)");
    check_dir(&v, v.root, 0, 0, "", 0);
    for (c = 0; c < v.clusters; c++) {
        if (v.bitmap[c])
            allocated++;
        if (v.owner[c + 2])
            reached++;
    }
    if (allocated != reached) {
        snprintf(text, sizeof(text), "lost: %llu cluster(s) allocated and reached by nothing",
                 (unsigned long long)(allocated - reached));
        finding(&v, text);
    }
    if (v.dump)
        printf("dump: dirty %u, %llu of %u clusters allocated\n", (v.flags >> 1) & 1,
               (unsigned long long)allocated, v.clusters);
    if (v.findings) {
        printf("check: FAIL: %d finding(s)\n", v.findings);
        return 1;
    }
    printf("check: OK: %d file(s), %d director%s, %llu of %u clusters allocated%s\n", v.files,
           v.dirs, v.dirs == 1 ? "y" : "ies", (unsigned long long)allocated, v.clusters,
           (v.flags & 2) ? ", dirty" : "");
    return 0;
}

/* ---- the builder ----
 *
 *   mkexfatfixture IMAGE [OPTION]
 *
 * A 16 MiB volume with 4 KiB clusters, one FAT, both boot regions and their
 * checksums, the bitmap at cluster 2, the recommended up-case table
 * compressed at 3, the root at 5 chained through the FAT, a label, a GUID
 * entry, and a tree with every shape the reader must take: a contiguous
 * file with NoFatChain, a file chained through the FAT over clusters that
 * are not adjacent, a file whose ValidDataLength is short of its
 * DataLength with junk past it, an empty file with no clusters, a name of
 * four entries, a set with a vendor extension and a vendor allocation, a
 * set whose file and stream entries straddle a sector, a set that crosses a
 * cluster boundary, and a directory of two levels. An OPTION breaks one
 * rule, or changes the geometry, as `build` says.
 */

#include "exfat_upcase.inc"

#define B_BPS_SHIFT  9
#define B_SPC_SHIFT  3
#define B_SECTORS    32768u
#define B_FAT_OFFSET 24u
#define B_FIRST_FILE 6u

struct build {
    /* PartitionOffset, the volume's first sector on the medium it is placed
       on, given as `--offset=N`; zero for a volume image of its own. */
    uint64_t partition_offset;
    unsigned char *img;
    uint64_t sectors;
    unsigned bps_shift, spc_shift;
    uint32_t fat_offset, fat_length, heap_offset, clusters, root;
    uint32_t next; /* the bump allocator's next free cluster */
    uint16_t upcase[65536];
    const char *opt;
    /* Where the shapes went, for the variants that damage them. */
    uint32_t hello_set, chained_set, valid_set, chained_first;
    uint32_t bitmap_entry, upcase_entry, lost_first;
    unsigned percent; /* the heap's percent in use, rounded down */
    int dirty;        /* VolumeDirty set over the tree */
};

/** The checksum of a set of `count` entries: the builder's own sums,
 *  apart from the reader's, so that a fault in either is seen by the
 *  other. */
static uint16_t b_set_checksum(const unsigned char *entries, unsigned count)
{
    uint16_t sum = 0;
    unsigned i;

    for (i = 0; i < count * 32; i++) {
        if (i == 2 || i == 3)
            continue;
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + entries[i]);
    }
    return sum;
}

/** The checksum of an up-case table over its `n` stored bytes, the
 *  builder's own. */
static uint32_t b_table_checksum(const unsigned char *p, uint64_t n)
{
    uint32_t sum = 0;
    uint64_t i;

    for (i = 0; i < n; i++)
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + p[i];
    return sum;
}

/** Store the low 16 bits of `v` at `p`, little-endian. */
static void wr16(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

/** Store `v` at `p`, little-endian. */
static void wr32(unsigned char *p, uint32_t v)
{
    wr16(p, v & 0xFFFF);
    wr16(p + 2, v >> 16);
}

/** Store the 64-bit `v` at `p`, little-endian. */
static void wr64(unsigned char *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

/** The volume's bytes per sector. */
static unsigned b_bps(const struct build *b)
{
    return 1u << b->bps_shift;
}

/** The volume's bytes per cluster. */
static unsigned b_cbytes(const struct build *b)
{
    return 1u << (b->bps_shift + b->spc_shift);
}

/** The first byte of sector `n` of the volume. */
static unsigned char *b_sector(const struct build *b, uint64_t n)
{
    return b->img + n * b_bps(b);
}

/** The first byte of cluster `c` of the heap. */
static unsigned char *b_cluster(const struct build *b, uint32_t c)
{
    return b_sector(b, b->heap_offset + ((uint64_t)(c - 2) << b->spc_shift));
}

/** Set the FAT entry of cluster `c` to `v`. */
static void b_fat(struct build *b, uint32_t c, uint32_t v)
{
    wr32(b_sector(b, b->fat_offset) + (size_t)c * 4, v);
}

/** Set or clear the bitmap's bit for cluster `c`; the bitmap is at
 *  cluster 2. */
static void b_bit(struct build *b, uint32_t c, int on)
{
    unsigned char *bm = b_cluster(b, 2);

    if (on)
        bm[(c - 2) / 8] |= (unsigned char)(1u << ((c - 2) % 8));
    else
        bm[(c - 2) / 8] &= (unsigned char)~(1u << ((c - 2) % 8));
}

/** Take `n` consecutive clusters, marked in the bitmap; chained through the
 *  FAT when `chain` is set (a NoFatChain stream leaves its entries alone).
 *  Returns the first. */
static uint32_t b_alloc(struct build *b, uint32_t n, int chain)
{
    uint32_t first = b->next, i;

    for (i = 0; i < n; i++) {
        b_bit(b, first + i, 1);
        if (chain)
            b_fat(b, first + i, i + 1 < n ? first + i + 1 : 0xFFFFFFFFu);
    }
    b->next += n;
    return first;
}

/** Whether the builder's option is `opt`. */
static int b_is(const struct build *b, const char *opt)
{
    return b->opt != 0 && strcmp(b->opt, opt) == 0;
}

/** `name` from UTF-8 to UTF-16 in `units`, for the builder's own names,
 *  which are well-formed. Returns the count of units. */
static unsigned b_units(const char *name, uint16_t *units)
{
    unsigned n = 0, i = 0;

    while (name[i]) {
        uint32_t c = (unsigned char)name[i], cp, extra, k;

        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else {
            cp = c & 0x07;
            extra = 3;
        }
        for (k = 0; k < extra; k++)
            cp = (cp << 6) | ((unsigned char)name[i + 1 + k] & 0x3F);
        i += 1 + extra;
        if (cp >= 0x10000) {
            units[n++] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            units[n++] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
        } else {
            units[n++] = (uint16_t)cp;
        }
    }
    return n;
}

/* A directory being written: its clusters, chained through the FAT unless
   `nofat`, and the next entry index. */
struct dw {
    struct build *b;
    uint32_t clusters[64];
    unsigned n, used;
    int nofat;
};

/** Start the directory `d` in the cluster `preallocated`, chained through
 *  the FAT unless `nofat`. */
static void dw_init(struct dw *d, struct build *b, int nofat, uint32_t preallocated)
{
    memset(d, 0, sizeof(*d));
    d->b = b;
    d->nofat = nofat;
    d->clusters[0] = preallocated;
    d->n = 1;
}

/** The slot of entry `index` of `d`, which grows a cluster at a time until
 *  it has the slot. */
static unsigned char *dw_slot(struct dw *d, unsigned index)
{
    unsigned per = b_cbytes(d->b) / 32;

    while (index / per >= d->n) {
        uint32_t c = b_alloc(d->b, 1, !d->nofat);

        b_fat(d->b, d->clusters[d->n - 1], d->nofat ? 0 : c);
        b_fat(d->b, c, 0xFFFFFFFFu);
        d->clusters[d->n++] = c;
    }
    return b_cluster(d->b, d->clusters[index / per]) + (index % per) * 32;
}

/** Write the 32 bytes of `entry` to the next slot of `d`. Returns its
 *  index. */
static unsigned dw_put(struct dw *d, const unsigned char *entry)
{
    unsigned at = d->used++;

    memcpy(dw_slot(d, at), entry, 32);
    return at;
}

/** The timestamp of every entry, 2026-09-01 12:00:00 in exFAT's layout. */
static uint32_t b_stamp(void)
{
    return ((2026u - 1980u) << 25) | (9u << 21) | (1u << 16) | (12u << 11);
}

/**
 * The set of the file or directory `name` in `set`: the file entry, the
 * stream extension of `first`, `length` and `valid`, NoFatChain when `nofat`
 * is set, the name entries, and when `vendor` is set a vendor extension and
 * a vendor allocation of the cluster `vendor_cluster` after them. Returns
 * its entry count, with the checksum written.
 */
static unsigned set_build(struct build *b, unsigned char *set, const char *name, int is_dir,
                          uint32_t first, uint64_t length, uint64_t valid, int nofat, int vendor,
                          uint32_t vendor_cluster)
{
    uint16_t units[255], upped[255];
    unsigned n = b_units(name, units), entries = 2 + (n + 14) / 15, k, i;
    unsigned char *e;
    uint16_t hash = 0;

    memset(set, 0, 19 * 32);
    for (k = 0; k < n; k++)
        upped[k] = b->upcase[units[k]];
    for (k = 0; k < n; k++) {
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (upped[k] & 0xFF));
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (upped[k] >> 8));
    }
    e = set;
    e[0] = 0x85;
    wr16(e + 4, is_dir ? 0x10 : 0x20);
    wr32(e + 8, b_stamp());
    wr32(e + 12, b_stamp());
    wr32(e + 16, b_stamp());
    /* --no-utc: a count, no valid bit; --zoned: +6 hours, valid, 0.34 s. */
    e[22] = e[23] = e[24] = (unsigned char)(b_is(b, "--no-utc")  ? 0x18
                                            : b_is(b, "--zoned") ? 0x98
                                                                 : 0x80);
    e[20] = e[21] = (unsigned char)(b_is(b, "--zoned") ? 34 : 0);
    e = set + 32;
    e[0] = 0xC0;
    /* AllocationPossible shall be 1. */
    e[1] = (unsigned char)(0x01 | (nofat ? 0x02 : 0x00));
    e[3] = (unsigned char)n;
    wr16(e + 4, hash);
    wr64(e + 8, valid);
    wr32(e + 20, first);
    wr64(e + 24, length);
    for (i = 0; i < (n + 14) / 15; i++) {
        e = set + (2 + i) * 32;
        e[0] = 0xC1;
        for (k = 0; k < 15 && i * 15 + k < n; k++)
            wr16(e + 2 + k * 2, units[i * 15 + k]);
    }
    if (vendor) {
        e = set + entries * 32;
        e[0] = 0xE0; /* a vendor extension: a GUID and 14 bytes of its own */
        for (k = 0; k < 16; k++)
            e[2 + k] = (unsigned char)(0xA0 + k);
        memcpy(e + 18, "vendor bytes  ", 14);
        entries++;
        e = set + entries * 32;
        e[0] = 0xE1; /* a vendor allocation: a GUID and one cluster */
        e[1] = 0x03;
        for (k = 0; k < 16; k++)
            e[2 + k] = (unsigned char)(0xB0 + k);
        wr32(e + 20, vendor_cluster);
        wr64(e + 24, b_cbytes(b));
        entries++;
    }
    set[1] = (unsigned char)(entries - 1);
    wr16(set + 2, b_set_checksum(set, entries));
    return entries;
}

/** Write the `entries` entries of `set` to `d`. Returns the index of the
 *  first. */
static unsigned dw_put_set(struct dw *d, const unsigned char *set, unsigned entries)
{
    unsigned first = d->used, i;

    for (i = 0; i < entries; i++)
        dw_put(d, set + i * 32);
    return first;
}

/** Fill `bytes` bytes from cluster `first` on with the bytes `seed`,
 *  `seed` + 1, and so on. */
static void fill(struct build *b, uint32_t first, uint64_t bytes, unsigned char seed)
{
    unsigned char *p = b_cluster(b, first);
    uint64_t i;

    for (i = 0; i < bytes; i++)
        p[i] = (unsigned char)(seed + i);
}

/**
 * The stored up-case table for the volume in `out` of `cap` bytes: the
 * recommended one compressed, or for `--big-upcase` and
 * `--uncompressed-upcase` its first 12288 or all 65536 mappings written out
 * one by one, and past those, identity runs compressed and the rest written
 * out. Returns its length.
 */
static uint64_t upcase_bytes(struct build *b, unsigned char *out, uint64_t cap)
{
    if (b_is(b, "--big-upcase") || b_is(b, "--uncompressed-upcase")) {
        uint32_t explicit = b_is(b, "--big-upcase") ? 12288u : 65536u, u = 0;
        uint64_t at = 0;

        for (u = 0; u < explicit; u++) {
            wr16(out + at, b->upcase[u]);
            at += 2;
        }
        while (u < 65536) {
            uint32_t run = 0;

            while (u + run < 65536 && b->upcase[u + run] == u + run)
                run++;
            if (run >= 2) {
                while (run > 0) {
                    uint32_t take = run > 65535 ? 65535 : run;

                    wr16(out + at, 0xFFFF);
                    wr16(out + at + 2, take);
                    at += 4;
                    u += take;
                    run -= take;
                }
            } else {
                wr16(out + at, b->upcase[u]);
                at += 2;
                u++;
            }
            if (at + 8 > cap)
                break;
        }
        return at;
    }
    memcpy(out, upcase_stored, sizeof(upcase_stored));
    return sizeof(upcase_stored);
}

/** Write the boot region at sector `first`, 0 for the main and 12 for the
 *  backup: the boot sector, the signatures of the extended boot sectors and
 *  the checksum sector, with the faults the options put in each. */
static void boot_write(struct build *b, uint64_t first)
{
    unsigned char *s0 = b_sector(b, first);
    unsigned i;
    uint32_t sum;

    memset(s0, 0, b_bps(b) * 12);
    s0[0] = 0xEB;
    s0[1] = 0x76;
    s0[2] = 0x90;
    memcpy(s0 + 3, "EXFAT   ", 8);
    wr64(s0 + 64, b->partition_offset);
    wr64(s0 + 72, b->sectors);
    wr32(s0 + 80, b_is(b, "--fat-in-boot") ? 12u : b->fat_offset);
    wr32(s0 + 84, b_is(b, "--short-fat") ? b->fat_length - 1 : b->fat_length);
    wr32(s0 + 88, b->heap_offset);
    wr32(s0 + 92, b->clusters - (first != 0 && b_is(b, "--regions-disagree") ? 1u : 0u));
    wr32(s0 + 96, first == 0 && b_is(b, "--main-bad-root") ? b->root + 1 : b->root);
    wr32(s0 + 100, 0x12345678u);
    wr16(s0 + 104, 0x0100);
    wr16(s0 + 106, (b->dirty ? 2u : 0u) | (b_is(b, "--media-failure") ? 4u : 0u));
    s0[108] = (unsigned char)b->bps_shift;
    s0[109] = (unsigned char)b->spc_shift;
    s0[110] = 1;
    s0[111] = 0x80;
    s0[112] = (unsigned char)b->percent;
    wr16(s0 + 510, 0xAA55);
    for (i = 1; i <= 8; i++)
        wr32(b_sector(b, first + i) + b_bps(b) - 4, 0xAA550000u);
    sum = 0;
    for (i = 0; i < b_bps(b) * 11; i++) {
        if (i == 106 || i == 107 || i == 112)
            continue;
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + s0[i];
    }
    if ((first == 0 && (b_is(b, "--bad-main-checksum") || b_is(b, "--main-bad-root"))) ||
        (first != 0 && b_is(b, "--bad-backup-checksum")))
        sum++;
    for (i = 0; i < b_bps(b); i += 4)
        wr32(b_sector(b, first + 11) + i, sum);
}

/** Open one NAME=PATH input and obtain its wide byte length. */
static FILE *volume_input(const char *add, char *name, size_t capacity, uint64_t *bytes)
{
    const char *eq = strchr(add, '=');
    size_t ni;
    FILE *in;
    int64_t length;

    if (!eq || (size_t)(eq - add) >= capacity) {
        fprintf(stderr, "mkexfatfixture: --add takes NAME=PATH\n");
        return NULL;
    }
    memcpy(name, add, (size_t)(eq - add));
    name[eq - add] = '\0';
    for (ni = 0; name[ni] != '\0'; ni++) {
        if ((unsigned char)name[ni] < 0x20 || (unsigned char)name[ni] > 0x7E) {
            fprintf(stderr, "mkexfatfixture: %s: a name here is printable ASCII\n", name);
            return NULL;
        }
    }
    if (ni > 200) {
        fprintf(stderr, "mkexfatfixture: %s: a name here is at most 200 characters\n", name);
        return NULL;
    }
    in = host_image_open(eq + 1, "rb", NULL);
    if (!in) {
        fprintf(stderr, "mkexfatfixture: cannot open %s\n", eq + 1);
        return NULL;
    }
    if (host_image_seek(in, 0, SEEK_END) != 0 || (length = host_image_tell(in)) < 0 ||
        host_image_seek(in, 0, SEEK_SET) != 0) {
        fprintf(stderr, "mkexfatfixture: cannot size %s\n", eq + 1);
        fclose(in);
        return NULL;
    }
    *bytes = (uint64_t)length;
    return in;
}

/**
 * Build a volume of `sectors` at `offset` with the files `adds` name, each
 * NAME=PATH, into `bp->img`, which the caller writes out and frees. Returns
 * 0, or 2 for a name or file it cannot take, or no memory. This is
 * `mkexfatfixture --make OUT --sectors N [--offset S] [--add NAME=PATH]...`.
 *
 * A volume with files in it, rather than the tree of shapes the fixture is.
 * The fixture is sixteen megabytes of every shape an entry set can take,
 * written for the reader's tests. A stick carries something else: a volume of
 * whatever size the medium has with a few large files in its root, which is
 * what this writes. Every file is contiguous with NoFatChain, since nothing
 * here fragments; the volume is otherwise the same, with both boot regions,
 * the bitmap at cluster 2, the recommended up-case table, a label and a root,
 * so `--check` walks it as it walks the fixture.
 *
 * The heap begins on a cluster boundary after a FAT long enough for the
 * clusters the heap then holds; each pass of the loop shortens the heap and
 * so the FAT, and it settles in two. A name is printable ASCII, since
 * `b_units` reads a byte's continuation bytes without checking that they
 * are there, and at most 200 characters. A file needs its clusters and one
 * more for the root's own entries, since a name of 200 characters is
 * fifteen entries and the root grows through the same allocator. An empty
 * file has no cluster and no NoFatChain, as the specification gives an
 * empty stream; the kernel's driver judges a set with NoFatChain and no
 * length damaged.
 *
 * The whole volume is held in memory while it is built, so what it can write
 * is bounded by the host's memory.
 */
static int build_volume_image(struct build *bp, uint64_t sectors, uint64_t offset, char **adds,
                              int nadds)
{
    struct build b;
    struct dw root;
    unsigned char set[19 * 32], entry[32], *table;
    uint64_t table_len, bitmap_len, heap;
    uint32_t c, used;
    unsigned n, i;
    int k;

    if (sectors < 2048 || sectors > SIZE_MAX / (1u << B_BPS_SHIFT) ||
        sectors > (uint64_t)(UINT32_MAX - 2) << B_SPC_SHIFT) {
        fprintf(stderr, "mkexfatfixture: volume size is out of range\n");
        return 2;
    }
    memset(&b, 0, sizeof(b));
    b.partition_offset = offset;
    b.bps_shift = B_BPS_SHIFT;
    b.spc_shift = B_SPC_SHIFT;
    b.sectors = sectors;
    b.fat_offset = 24; /* after both boot regions */
    heap = 1u << b.spc_shift;
    for (i = 0; i < 8; i++) {
        uint64_t need;

        b.clusters = (uint32_t)((b.sectors - heap) >> b.spc_shift);
        b.fat_length = (uint32_t)(((uint64_t)(b.clusters + 2) * 4 + b_bps(&b) - 1) / b_bps(&b));
        need = b.fat_offset + b.fat_length;
        need = ((need + (1u << b.spc_shift) - 1) >> b.spc_shift) << b.spc_shift;
        if (need <= heap) {
            break;
        }
        heap = need;
    }
    b.heap_offset = (uint32_t)heap;
    b.clusters = (uint32_t)((b.sectors - heap) >> b.spc_shift);
    b.img = calloc((size_t)b.sectors, b_bps(&b));
    if (!b.img) {
        fprintf(stderr, "mkexfatfixture: no memory for %llu sectors\n",
                (unsigned long long)sectors);
        return 2;
    }
    decompress_upcase(upcase_stored, sizeof(upcase_stored), b.upcase);
    b_fat(&b, 0, 0xFFFFFFF8u);
    b_fat(&b, 1, 0xFFFFFFFFu);
    b.next = 2;
    bitmap_len = ((uint64_t)b.clusters + 7) / 8;
    b_alloc(&b, (uint32_t)((bitmap_len + b_cbytes(&b) - 1) / b_cbytes(&b)), 1);
    table = malloc(140000);
    if (!table) {
        return 2;
    }
    table_len = upcase_bytes(&b, table, 140000);
    c = b_alloc(&b, (uint32_t)((table_len + b_cbytes(&b) - 1) / b_cbytes(&b)), 1);
    memcpy(b_cluster(&b, c), table, (size_t)table_len);
    b.root = b_alloc(&b, 1, 1);
    dw_init(&root, &b, 0, b.root);
    memset(entry, 0, 32);
    entry[0] = 0x83;
    entry[1] = 5;
    for (i = 0; i < 5; i++) {
        wr16(entry + 2 + i * 2, (uint32_t)"RACH2"[i]);
    }
    dw_put(&root, entry);
    memset(entry, 0, 32);
    entry[0] = 0x81;
    wr32(entry + 20, 2);
    wr64(entry + 24, bitmap_len);
    dw_put(&root, entry);
    memset(entry, 0, 32);
    entry[0] = 0x82;
    wr32(entry + 4, b_table_checksum(table, table_len));
    wr32(entry + 20, c);
    wr64(entry + 24, table_len);
    dw_put(&root, entry);
    free(table);

    for (k = 0; k < nadds; k++) {
        char name[256];
        const char *eq = strchr(adds[k], '=');
        uint64_t bytes, want;
        FILE *in;

        in = volume_input(adds[k], name, sizeof(name), &bytes);
        if (!in)
            return 2;
        want = (bytes + b_cbytes(&b) - 1) / b_cbytes(&b);
        if (b.next + want + 1 > b.clusters + 2) {
            fprintf(stderr, "mkexfatfixture: %s does not fit the volume\n", name);
            return 2;
        }
        c = bytes ? b_alloc(&b, (uint32_t)want, 0) : 0;
        if (bytes && fread(b_cluster(&b, c), 1, (size_t)bytes, in) != (size_t)bytes) {
            fprintf(stderr, "mkexfatfixture: cannot read %s\n", eq + 1);
            return 2;
        }
        fclose(in);
        n = set_build(&b, set, name, 0, c, bytes, bytes, bytes ? 1 : 0, 0, 0);
        dw_put_set(&root, set, n);
    }

    used = 0;
    for (c = 2; c < b.clusters + 2; c++) {
        if (b_cluster(&b, 2)[(c - 2) / 8] & (1u << ((c - 2) % 8))) {
            used++;
        }
    }
    b.percent = (unsigned)((uint64_t)used * 100 / b.clusters);
    boot_write(&b, 0);
    boot_write(&b, 12);
    *bp = b;
    return 0;
}

/** A volume of `sectors` for a harness that holds it in memory, without
 *  files: the image, which the caller frees, or NULL; its length in
 *  `bytes`. */
unsigned char *mkexfatfixture_build(unsigned long sectors, unsigned long *bytes)
{
    struct build b;

    if (build_volume_image(&b, sectors, 0, NULL, 0) != 0) {
        return NULL;
    }
    *bytes = (unsigned long)b.sectors * b_bps(&b);
    return b.img;
}

/** The `--make` command: build the volume of `build_volume_image` and
 *  write it to `out`. Returns 0, or 2 when the build or the write fails. */
static int build_volume(const char *out, uint64_t sectors, uint64_t offset, char **adds, int nadds)
{
    struct build b;
    FILE *f;
    int rc = build_volume_image(&b, sectors, offset, adds, nadds);

    if (rc != 0) {
        return rc;
    }
    f = host_image_open(out, "wb", NULL);
    if (!f || fwrite(b.img, 1, (size_t)b.sectors * b_bps(&b), f) != (size_t)b.sectors * b_bps(&b)) {
        fprintf(stderr, "mkexfatfixture: cannot write %s\n", out);
        return 2;
    }
    fclose(f);
    free(b.img);
    return 0;
}

/** With `--full-set`, add full to `root`: a contiguous directory of three
 *  clusters whose first set, f.txt, has the format's most entries, 256: one
 *  name entry and 253 vendor extensions after it. */
static void b_full_set(struct build *b, struct dw *root)
{
    uint32_t c;
    struct dw full;
    unsigned char set[19 * 32], entry[32], *first;
    unsigned n, i;

    if (!b_is(b, "--full-set"))
        return;
    c = b_alloc(b, 3, 0);
    dw_init(&full, b, 1, c);
    full.clusters[1] = c + 1;
    full.clusters[2] = c + 2;
    full.n = 3;
    n = set_build(b, set, "f.txt", 0, 0, 0, 0, 0, 0, 0);
    dw_put_set(&full, set, n);
    memset(entry, 0, 32);
    entry[0] = 0xE0; /* a vendor extension, benign */
    for (i = 0; i < 16; i++)
        entry[2 + i] = (unsigned char)(0xC0 + i);
    while (full.used < 256)
        dw_put(&full, entry);
    first = dw_slot(&full, 0);
    first[1] = 255;
    wr16(first + 2, b_set_checksum(first, 256));
    n = set_build(b, set, "full", 1, c, (uint64_t)b_cbytes(b) * 3, (uint64_t)b_cbytes(b) * 3, 1, 0,
                  0);
    dw_put_set(root, set, n);
}

/** Normalize fixture options before allocating the volume. */
static int build_option(struct build *b, const char *opt)
{
    b->opt = opt;
    if (opt && strncmp(opt, "--offset=", 9) == 0) {
        if (host_image_number(opt + 9, &b->partition_offset) != 0)
            return 2;
        b->opt = 0;
    }
    if (opt && strncmp(opt, "--dirty-", 8) == 0 && strcmp(opt, "--dirty-orphan") != 0 &&
        strcmp(opt, "--dirty-surplus") != 0 && strcmp(opt, "--dirty-lost") != 0 &&
        strcmp(opt, "--dirty-dup") != 0 && strcmp(opt, "--dirty-critical") != 0 &&
        strcmp(opt, "--dirty-all") != 0 && strcmp(opt, "--dirty-nofat-orphan") != 0 &&
        strcmp(opt, "--dirty-dup-checksum") != 0 && strcmp(opt, "--dirty-label-below") != 0) {
        static char plain[64];

        snprintf(plain, sizeof(plain), "--%s", opt + 8);
        b->opt = plain;
        b->dirty = 1;
    }
    if (opt && strncmp(opt, "--dirty", 7) == 0)
        b->dirty = 1;
    return 0;
}

/**
 * Build the fixture volume, changed by the option `opt` or NULL, and write
 * it to `out`. Returns 0, or 2 when memory or the write fails.
 *
 * The volume is 16 MiB of 4 KiB clusters, of 512-byte sectors or with
 * `--sector-4k` of 4 KiB ones. The root holds the label, the bitmap and
 * up-case table entries and a GUID entry, then the files:
 *
 * - hello.txt, twelve bytes, contiguous with NoFatChain;
 * - chained.bin, three clusters chained through the FAT with a free
 *   cluster between each two;
 * - valid.bin, two clusters with 5000 bytes valid and 0xEE past them;
 * - a name of four name entries, which crosses the end of the root's first
 *   sector;
 * - a name with U+00E9, which the up-case table alone folds;
 * - a name with U+1E01, the first case-mapped unit past the stored table's
 *   first run, so its mapping is not at its own index in the compressed
 *   form;
 * - vendor.txt, with a vendor extension and a vendor allocation;
 * - empty, with no cluster;
 * - empty files padNN.txt until a set's file entry is a sector's last slot,
 *   then straddle.txt, whose stream extension is the next sector's first;
 * - dir, contiguous with NoFatChain, its subdirectory sub chained through
 *   the FAT, and dir/sub/leaf.txt;
 * - more padding, then crossing.txt, whose set crosses the root's first
 *   cluster boundary.
 *
 * `--sector-4k` makes the sectors 4 KiB; `--big-upcase` and
 * `--uncompressed-upcase` write the up-case table out as `upcase_bytes` says;
 * `--no-utc` gives the timestamps no valid UTC offset, and `--zoned` an offset
 * of six hours and 34 hundredths of a second. `--empty` writes the system
 * objects alone, a volume for a suite to write; `--demo` writes hello.txt with
 * "hello, world" and no more, for the demonstration volume a person mounts;
 * `--junk1k` is `--empty` with clusters of 1 KiB, four in a block of the
 * kernel's cache, and junk as `--junk` has it; `--offset=N` sets
 * PartitionOffset and takes no other option. Each of the rest breaks one rule,
 * and exfatcheck_hosttest.c names each by the finding it must give. A set an
 * option damages has its checksum written again unless the checksum is the
 * rule broken; `--hash-and-checksum` leaves both wrong. `--dirty-X` makes X's
 * damage under the dirty bit, the state a crash of another writer leaves. The
 * states that exist only under the dirty bit are:
 *
 * - `--dirty-orphan`: two in-use name entries with no primary before them
 *   at the root's end, what a stop before a file entry's write leaves;
 * - `--dirty-surplus`: chained.bin's FAT chain one cluster past its length;
 * - `--dirty-lost`: a chain of two clusters, allocated and chained, that no
 *   set names, whose bytes are the only copy and which the check leaves;
 * - `--dirty-all`: the three repairable states at once, a set whose
 *   checksum alone fails, orphan secondaries and a surplus chain, so that
 *   their order matters;
 * - `--dirty-nofat-orphan`: a contiguous directory of two clusters with
 *   orphan secondaries in its second, so the repair must follow the run and
 *   not the FAT;
 * - `--dirty-dup`: a second set whose name up-cases like hello.txt's, and
 *   `--dirty-dup-checksum` the same with hello.txt's checksum wrong, so the
 *   duplicate must be found before the checksum is written again;
 * - `--dirty-label-below`: a volume label, which belongs to the root,
 *   inside dir;
 * - `--dirty-critical`: a critical primary entry the driver does not know,
 *   in dir.
 *
 * `--full-set` adds full, a contiguous directory of three clusters whose
 * first set, f.txt, has the format's most entries, 256: one name entry and
 * 253 vendor extensions after it.
 *
 * `--swallow` enlarges hello.txt's set over the next file's entries, with
 * its checksum written again, so that a reader that counts entries without
 * checking each would take them for benign secondaries. With `--junk`, and
 * on every dirty volume, each free cluster holds 0xEE, so that a size
 * published before its data shows in the check.
 */
static int build(const char *out, const char *opt)
{
    struct build b;
    struct dw root, dir, sub;
    unsigned char set[19 * 32], entry[32], *table;
    uint64_t table_len, bitmap_len;
    uint32_t c, vendor_cluster, big_first;
    unsigned n, i;
    FILE *f;

    memset(&b, 0, sizeof(b));
    if (build_option(&b, opt) != 0)
        return 2;
    b.bps_shift = b_is(&b, "--sector-4k") ? 12 : B_BPS_SHIFT;
    b.spc_shift = b_is(&b, "--sector-4k") ? 0 : b_is(&b, "--junk1k") ? 1 : B_SPC_SHIFT;
    b.sectors = B_SECTORS >> (b.bps_shift - B_BPS_SHIFT);
    b.fat_offset = B_FAT_OFFSET;
    b.img = calloc((size_t)b.sectors, b_bps(&b));
    if (!b.img)
        return 2;
    /* The heap starts on a cluster boundary after a FAT long enough for it. */
    b.heap_offset = 256u >> (b.bps_shift - B_BPS_SHIFT);
    b.clusters = (uint32_t)((b.sectors - b.heap_offset) >> b.spc_shift);
    b.fat_length = (uint32_t)(((uint64_t)(b.clusters + 2) * 4 + b_bps(&b) - 1) / b_bps(&b));
    decompress_upcase(upcase_stored, sizeof(upcase_stored), b.upcase);
    b_fat(&b, 0, 0xFFFFFFF8u);
    b_fat(&b, 1, 0xFFFFFFFFu);
    b.next = 2;
    /* Cluster 2: the bitmap; 3 and on: the up-case table; then the root. */
    bitmap_len = ((uint64_t)b.clusters + 7) / 8;
    c = b_alloc(&b, (uint32_t)((bitmap_len + b_cbytes(&b) - 1) / b_cbytes(&b)), 1);
    table = malloc(140000);
    table_len = upcase_bytes(&b, table, 140000);
    if (b_is(&b, "--truncated-upcase-run")) {
        /* The table ends after a run's 0xFFFF marker, without its count. */
        uint64_t at = 0, last_marker = 0;

        while (at + 3 < table_len) {
            if (rd16(table + at) == 0xFFFF) {
                last_marker = at;
                at += 4;
            } else {
                at += 2;
            }
        }
        table_len = last_marker + 2;
    }
    c = b_alloc(&b, (uint32_t)((table_len + b_cbytes(&b) - 1) / b_cbytes(&b)), 1);
    memcpy(b_cluster(&b, c), table, (size_t)table_len);
    b.root = b_alloc(&b, 1, 1);
    dw_init(&root, &b, 0, b.root);
    memset(entry, 0, 32);
    entry[0] = 0x83;
    entry[1] = 7;
    for (i = 0; i < 7; i++)
        wr16(entry + 2 + i * 2, (uint32_t)"FIXTURE"[i]);
    dw_put(&root, entry);
    memset(entry, 0, 32);
    entry[0] = 0x81;
    wr32(entry + 20, 2);
    wr64(entry + 24, b_is(&b, "--short-bitmap") ? bitmap_len - 1 : bitmap_len);
    b.bitmap_entry = dw_put(&root, entry);
    memset(entry, 0, 32);
    entry[0] = 0x82;
    wr32(entry + 4,
         b_table_checksum(table, table_len) + (b_is(&b, "--bad-upcase-checksum") ? 1u : 0u));
    wr32(entry + 20, c);
    wr64(entry + 24, table_len);
    b.upcase_entry = dw_put(&root, entry);
    if (b_is(&b, "--second-bitmap")) {
        memset(entry, 0, 32);
        entry[0] = 0x81;
        entry[1] = 1;
        wr32(entry + 20, 2);
        wr64(entry + 24, bitmap_len);
        dw_put(&root, entry);
    }
    if (b_is(&b, "--unknown-critical")) {
        memset(entry, 0, 32);
        entry[0] = 0x86;
        dw_put(&root, entry);
    }
    memset(entry, 0, 32);
    entry[0] = 0xA0;
    for (i = 0; i < 16; i++)
        entry[6 + i] = (unsigned char)(0x10 + i);
    wr16(entry + 2, b_set_checksum(entry, 1)); /* a set of one entry */
    dw_put(&root, entry);
    free(table);
    if (b_is(&b, "--empty") || b_is(&b, "--junk1k")) {
        goto finish;
    }

    c = b_alloc(&b, 1, 0);
    if (b_is(&b, "--demo")) {
        memcpy(b_cluster(&b, c), "hello, world\n", 13);
        n = set_build(&b, set, "hello.txt", 0, c, 13, 13, 1, 0, 0);
        b.hello_set = dw_put_set(&root, set, n);
        goto finish;
    }
    memcpy(b_cluster(&b, c), "hello exfat\n", 12);
    n = set_build(&b, set, "hello.txt", 0, c, 12, 12, 1, 0, 0);
    b.hello_set = dw_put_set(&root, set, n);
    b.chained_first = b_alloc(&b, 1, 1);
    b.next++;
    c = b_alloc(&b, 1, 1);
    b_fat(&b, b.chained_first, c);
    b.next++;
    n = b_alloc(&b, 1, 1);
    b_fat(&b, c, n);
    fill(&b, b.chained_first, b_cbytes(&b), 0x10);
    fill(&b, c, b_cbytes(&b), 0x20);
    fill(&b, n, b_cbytes(&b), 0x30);
    n = set_build(&b, set, "chained.bin", 0, b.chained_first, (uint64_t)b_cbytes(&b) * 3,
                  (uint64_t)b_cbytes(&b) * 3, 0, 0, 0);
    b.chained_set = dw_put_set(&root, set, n);
    c = b_alloc(&b, 2, 0);
    fill(&b, c, (uint64_t)b_cbytes(&b) * 2, 0x40);
    memset(b_cluster(&b, c) + 5000, 0xEE, (size_t)b_cbytes(&b) * 2 - 5000);
    n = set_build(&b, set, "valid.bin", 0, c, (uint64_t)b_cbytes(&b) * 2, 5000, 1, 0, 0);
    b.valid_set = dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "x", 1);
    n = set_build(&b, set, "A long name of some fifty characters for four entries.txt", 0, c, 1, 1,
                  1, 0, 0);
    dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "cafe\n", 5);
    n = set_build(&b, set, "caf\xc3\xa9.txt", 0, c, 5, 5, 1, 0, 0);
    dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "ring\n", 5);
    n = set_build(&b, set, "\xe1\xb8\x81.txt", 0, c, 5, 5, 1, 0, 0);
    dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "vendor\n", 7);
    vendor_cluster = b_alloc(&b, 1, 0);
    n = set_build(&b, set, "vendor.txt", 0, c, 7, 7, 1, 1, vendor_cluster);
    dw_put_set(&root, set, n);
    n = set_build(&b, set, "empty", 0, 0, 0, 0, 0, 0, 0);
    dw_put_set(&root, set, n);
    for (i = 0; root.used % 16 != 15; i++) {
        char name[16];

        snprintf(name, sizeof(name), "pad%02u.txt", i);
        n = set_build(&b, set, name, 0, 0, 0, 0, 0, 0, 0);
        dw_put_set(&root, set, n);
    }
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "straddle\n", 9);
    n = set_build(&b, set, "straddle.txt", 0, c, 9, 9, 1, 0, 0);
    dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 0);
    dw_init(&dir, &b, 1, c);
    n = set_build(&b, set, "dir", 1, c, b_cbytes(&b), b_cbytes(&b), 1, 0, 0);
    dw_put_set(&root, set, n);
    c = b_alloc(&b, 1, 1);
    dw_init(&sub, &b, 0, c);
    n = set_build(&b, set, "sub", 1, c, b_cbytes(&b), b_cbytes(&b), 0, 0, 0);
    dw_put_set(&dir, set, n);
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "leaf\n", 5);
    n = set_build(&b, set, "leaf.txt", 0, c, 5, 5, 1, 0, 0);
    dw_put_set(&sub, set, n);
    for (i = 100; root.used % (b_cbytes(&b) / 32) != b_cbytes(&b) / 32 - 2; i++) {
        char name[16];

        snprintf(name, sizeof(name), "pad%02u.txt", i);
        n = set_build(&b, set, name, 0, 0, 0, 0, 0, 0, 0);
        dw_put_set(&root, set, n);
    }
    c = b_alloc(&b, 1, 0);
    memcpy(b_cluster(&b, c), "crossing\n", 9);
    n = set_build(&b, set, "crossing.txt", 0, c, 9, 9, 1, 0, 0);
    dw_put_set(&root, set, n);
    big_first = c;
    b_full_set(&b, &root);

    {
        unsigned char *hello = dw_slot(&root, b.hello_set);
        unsigned char *chained = dw_slot(&root, b.chained_set);
        unsigned char *valid = dw_slot(&root, b.valid_set);
        int resum_hello = 0, resum_chained = 0, resum_valid = 0;

        (void)big_first;
        if (b_is(&b, "--bad-set-checksum"))
            wr16(hello + 2, rd16(hello + 2) + 1);
        if (b_is(&b, "--wrong-secondary-count")) {
            hello[1] = 1;
            resum_hello = 1;
        }
        if (b_is(&b, "--wrong-name-length")) {
            hello[32 + 3] = 8;
            resum_hello = 1;
        }
        if (b_is(&b, "--false-hash")) {
            wr16(hello + 32 + 4, rd16(hello + 32 + 4) + 1);
            resum_hello = 1;
        }
        if (b_is(&b, "--hash-and-checksum")) {
            wr16(hello + 32 + 4, rd16(hello + 32 + 4) + 1);
        }
        if (b_is(&b, "--vdl-past-dl")) {
            wr64(valid + 32 + 8, rd64(valid + 32 + 24) + 1);
            resum_valid = 1;
        }
        if (b_is(&b, "--alloc-impossible")) {
            hello[32 + 1] &= (unsigned char)~0x01;
            resum_hello = 1;
        }
        if (b_is(&b, "--chain-out"))
            b_fat(&b, b.chained_first, b.clusters + 5);
        if (b_is(&b, "--loop"))
            b_fat(&b, b.chained_first + 4, b.chained_first);
        if (b_is(&b, "--short-stream")) {
            wr64(chained + 32 + 24, (uint64_t)b_cbytes(&b) * 4);
            wr64(chained + 32 + 8, (uint64_t)b_cbytes(&b) * 4);
            resum_chained = 1;
        }
        if (b_is(&b, "--reached-free"))
            b_bit(&b, rd32(hello + 32 + 20), 0);
        if (b_is(&b, "--lost-bit"))
            b_bit(&b, b.next + 3, 1);
        if (b_is(&b, "--surplus")) {
            wr64(chained + 32 + 24, b_cbytes(&b));
            wr64(chained + 32 + 8, b_cbytes(&b));
            resum_chained = 1;
        }
        if (b_is(&b, "--overlap")) {
            wr32(hello + 32 + 20, 2); /* the bitmap's cluster */
            resum_hello = 1;
        }
        if (resum_hello)
            wr16(hello + 2, b_set_checksum(hello, hello[1] + 1));
        if (resum_chained)
            wr16(chained + 2, b_set_checksum(chained, chained[1] + 1));
        if (resum_valid)
            wr16(valid + 2, b_set_checksum(valid, valid[1] + 1));
    }
    {
        uint32_t used = 0;

        for (c = 2; c < b.clusters + 2; c++)
            if (b_cluster(&b, 2)[(c - 2) / 8] & (1u << ((c - 2) % 8)))
                used++;
        b.percent = (unsigned)((uint64_t)used * 100 / b.clusters);
    }
    if (b_is(&b, "--dirty-orphan")) {
        unsigned char e[32];

        memset(e, 0, 32);
        e[0] = 0xC1;
        memcpy(e + 2, "o\0r\0p\0h\0", 8);
        dw_put(&root, e);
        dw_put(&root, e);
    }
    if (b_is(&b, "--dirty-surplus")) {
        uint32_t extra = b_alloc(&b, 1, 1);

        b_fat(&b, b.chained_first + 4, extra);
    }
    if (b_is(&b, "--dirty-lost")) {
        uint32_t lost = b_alloc(&b, 2, 1);

        fill(&b, lost, (uint64_t)b_cbytes(&b) * 2, 0x99);
        b.lost_first = lost;
    }
    if (b_is(&b, "--dirty-all")) {
        unsigned char e[32];
        unsigned char *hset = dw_slot(&root, b.hello_set);
        uint32_t extra = b_alloc(&b, 1, 1);

        wr16(hset + 2, rd16(hset + 2) + 1);
        memset(e, 0, 32);
        e[0] = 0xC1;
        memcpy(e + 2, "o\0r\0p\0h\0", 8);
        dw_put(&root, e);
        dw_put(&root, e);
        b_fat(&b, b.chained_first + 4, extra);
    }
    if (b_is(&b, "--swallow")) {
        unsigned char *hset = dw_slot(&root, b.hello_set);
        unsigned n0 = hset[1] + 1;

        hset[1] = (unsigned char)(n0 + 3 - 1);
        wr16(hset + 2, b_set_checksum(hset, n0 + 3));
    }
    if (b_is(&b, "--dirty-nofat-orphan")) {
        uint32_t d2 = b_alloc(&b, 2, 0);
        struct dw wide;
        unsigned char e[32];
        unsigned i2;

        dw_init(&wide, &b, 1, d2);
        wide.clusters[1] = d2 + 1;
        wide.n = 2;
        for (i2 = 0; i2 < 60;
             i2++) { /* three entries each: past the first cluster, inside the two */
            char name[24];

            snprintf(name, sizeof(name), "wide%03u.txt", i2);
            n = set_build(&b, set, name, 0, 0, 0, 0, 0, 0, 0);
            dw_put_set(&wide, set, n);
        }
        memset(e, 0, 32);
        e[0] = 0xC1;
        memcpy(e + 2, "o\0r\0p\0h\0", 8);
        dw_put(&wide, e);
        dw_put(&wide, e);
        n = set_build(&b, set, "Wide Dir", 1, d2, (uint64_t)b_cbytes(&b) * 2,
                      (uint64_t)b_cbytes(&b) * 2, 1, 0, 0);
        dw_put_set(&root, set, n);
    }
    if (b_is(&b, "--dirty-dup-checksum")) {
        unsigned char *hset = dw_slot(&root, b.hello_set);

        wr16(hset + 2, rd16(hset + 2) + 1);
        c = b_alloc(&b, 1, 0);
        memcpy(b_cluster(&b, c), "twin\n", 5);
        n = set_build(&b, set, "HELLO.txt", 0, c, 5, 5, 1, 0, 0);
        dw_put_set(&root, set, n);
    }
    if (b_is(&b, "--dirty-dup")) {
        c = b_alloc(&b, 1, 0);
        memcpy(b_cluster(&b, c), "twin\n", 5);
        n = set_build(&b, set, "HELLO.txt", 0, c, 5, 5, 1, 0, 0);
        dw_put_set(&root, set, n);
    }
    if (b_is(&b, "--dirty-label-below")) {
        unsigned char e[32];
        unsigned k2;

        memset(e, 0, 32);
        e[0] = 0x83;
        e[1] = 5;
        for (k2 = 0; k2 < 5; k2++)
            wr16(e + 2 + k2 * 2, (uint32_t)"BELOW"[k2]);
        dw_put(&dir, e);
    }
    if (b_is(&b, "--dirty-critical")) {
        unsigned char e[32];

        memset(e, 0, 32);
        e[0] = 0x86;
        dw_put(&dir, e);
    }
finish:
    if (b_is(&b, "--junk") || b_is(&b, "--junk1k") || b.dirty) {
        for (c = 2; c < b.clusters + 2; c++)
            if (!(b_cluster(&b, 2)[(c - 2) / 8] & (1u << ((c - 2) % 8))))
                memset(b_cluster(&b, c), 0xEE, b_cbytes(&b));
    }
    boot_write(&b, 0);
    boot_write(&b, 12);
    f = host_image_open(out, "wb", NULL);
    if (!f || fwrite(b.img, 1, (size_t)b.sectors * b_bps(&b), f) != (size_t)b.sectors * b_bps(&b)) {
        fprintf(stderr, "mkexfatfixture: cannot write %s\n", out);
        return 2;
    }
    fclose(f);
    free(b.img);
    return 0;
}

#ifndef FIXTURE_NO_MAIN
/**
 * `--check` runs the checker, `--make` builds a volume with files, and
 * otherwise IMAGE [OPTION] builds the fixture. Returns 0; 1 for a volume
 * with findings; 2 for a usage error or an image that cannot be read,
 * built or written.
 */
int main(int argc, char **argv)
{
    int i;

    etude_utf8_args(argc, argv, "mkexfatfixture");
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0)
            return check_main(argc, argv);
    }
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--make") == 0) {
            const char *out = 0;
            uint64_t sectors = 0, offset = 0;
            char *adds[8];
            int nadds = 0, k;

            for (k = 1; k < argc; k++) {
                if (strcmp(argv[k], "--make") == 0 && k + 1 < argc)
                    out = argv[++k];
                else if (strcmp(argv[k], "--sectors") == 0 && k + 1 < argc) {
                    if (host_image_number(argv[++k], &sectors) != 0)
                        return 2;
                } else if (strcmp(argv[k], "--offset") == 0 && k + 1 < argc) {
                    if (host_image_number(argv[++k], &offset) != 0)
                        return 2;
                } else if (strcmp(argv[k], "--add") == 0 && k + 1 < argc &&
                           nadds < (int)(sizeof(adds) / sizeof(adds[0])))
                    adds[nadds++] = argv[++k];
                else {
                    fprintf(stderr, "mkexfatfixture: %s: not an option of --make\n", argv[k]);
                    return 2;
                }
            }
            if (!out || sectors < 2048) {
                fprintf(stderr, "usage: mkexfatfixture --make OUT --sectors N [--offset S] "
                                "[--add NAME=PATH]...\n");
                return 2;
            }
            return build_volume(out, sectors, offset, adds, nadds);
        }
    }
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: mkexfatfixture IMAGE [OPTION | --offset=SECTORS] | --check IMAGE "
                        "[OFFSET-SECTORS] [--list] [--dump] | --make OUT --sectors N "
                        "[--offset S] [--add NAME=PATH]...\n");
        return 2;
    }
    return build(argv[1], argc == 3 ? argv[2] : 0);
}
#endif
