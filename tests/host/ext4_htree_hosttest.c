/*
 * ext4_htree_hosttest.c: the indexed directories of rach2/sys/fs/ext4_htree.c
 * and the hashes of names of ext4_hash.c, held against debugfs.
 *
 * host-tools: debugfs
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext4_hash.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 *
 * The groups run alone with --NAME-only: hash. The test includes no hosted
 * header, as ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "command_host.h"
#include "fixdir_host.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
extern int sscanf(const char *s, const char *fmt, ...);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern int fprintf(void *f, const char *fmt, ...);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);

/** The 32 bits at `p`, as ext2.c reads them. */
uint32_t ext2_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int fails;
static const char *row = "";

/** Count and print a failed check of the row. */
static void check(int ok, const char *fmt, ...)
{
    __builtin_va_list ap;
    char text[512];

    if (ok) {
        return;
    }
    __builtin_va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    __builtin_va_end(ap);
    if (++fails <= 30) {
        printf("FAIL: %s: %s\n", row, text);
    }
}

static uint32_t dice = 1;

/** The next number below `n` of a fixed series. */
static uint32_t roll(uint32_t n)
{
    dice = dice * 1103515245u + 12345u;
    return (dice >> 16) % n;
}

/* ---- the hashes ---- */

#define HASHED 300

/** A name of `len` bytes that a line of debugfs's commands can have, with bytes
 * from 128 on in every other one. */
static void name_any(char *name, uint32_t len)
{
    static const char plain[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+";
    int high = (int)roll(2);
    uint32_t i;

    for (i = 0; i < len; i++) {
        name[i] = (char)(high && roll(3) == 0 ? 128 + roll(128) : (uint32_t)plain[roll(65)]);
    }
    name[len] = 0;
}

/** Each hash of names of every length, with the default seed and with another,
 * is debugfs's, which counts the three with unsigned bytes from 3 on and takes
 * a hash it does not know for 0. */
static void hash_rows(void)
{
    static const char *const uuid[2] = {"00000000-0000-0000-0000-000000000000",
                                        "01234567-89ab-cdef-fedc-ba9876543210"};
    static const uint8_t raw[16] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
                                    0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10};
    static char names[HASHED][EXT2_NAME_MAX + 1], said[HASHED * 1024];
    static uint8_t super[1024];
    const char *path = fix_path("hashes"), *at;
    const char *argv[] = {host_tool_path("debugfs"), "-f", path, 0};
    struct ext4_hash_seed seed;
    struct ext4_name_hash hash;
    unsigned major, minor;
    uint32_t i, k, s;

    row = "hash";
    for (i = 0; i < HASHED; i++) {
        name_any(names[i], i < 255 ? i + 1 : 1 + roll(40));
    }
    for (s = 0; s < 2; s++) {
        for (i = 0; i < 16; i++) {
            super[236 + i] = s ? raw[i] : 0;
        }
        for (k = 0; k < 6; k++) {
            void *f = fopen(path, "wb");

            for (i = 0; f && i < HASHED; i++) {
                fprintf(f, "dx_hash -h %u -s %s %s\n", k, uuid[s], names[i]);
            }
            if (!f || fclose(f) != 0 || host_command(argv, 0, "/dev/null", said, sizeof(said))) {
                printf("ext4_htree_hosttest: debugfs did not run\n");
                exit(1);
            }
            super[252] = (uint8_t)(k % 3);
            super[352] = k < 3 ? 1 : 2;
            ext4_hash_seed_read(&seed, super);
            for (i = 0, at = said; i < HASHED; i++) {
                at = strstr(at, "\nHash of ");
                at = at ? strstr(at, " is 0x") : 0;
                if (!at || sscanf(at, " is 0x%x (minor 0x%x)", &major, &minor) != 2) {
                    check(0, "debugfs printed %u of %u hashes", i, HASHED);
                    break;
                }
                check(ext4_name_hash(&seed, seed.version, names[i], (uint32_t)strlen(names[i]),
                                     &hash) == 0 &&
                          hash.major == major && hash.minor == minor,
                      "hash %u of %u bytes, seed %u: %x and %x, debugfs has %x and %x", k,
                      (unsigned)strlen(names[i]), s, hash.major, hash.minor, major, minor);
            }
        }
    }
    check(ext4_name_hash(&seed, 3, "a", 1, &hash) == -EINVAL, "a hash there is none of");
}

/** Run the groups, or with --NAME-only the one of that name. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } groups[] = {{"--hash-only", hash_rows}};
    unsigned i, ran = 0;

    host_command_server();
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (argc < 2 || strcmp(argv[1], groups[i].name) == 0) {
            groups[i].run();
            ran++;
        }
    }
    if (ran == 0) {
        printf("ext4_htree_hosttest: usage: ext4_htree_hosttest [--NAME-only]\n");
        return 2;
    }
    printf("ext4_htree_hosttest: %s\n", fails ? "FAIL" : "pass");
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}
