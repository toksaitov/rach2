/**
 * Fuzz harness for the FAT driver (sys/fs/fat32.c): the input is the boot
 * sector, the start of the first table and the start of the data region,
 * scattered into the fixture maker's 4 MiB volume, built in memory once by
 * the maker's own code; the rest of the volume is the seed's.
 *
 * fuzz-deps: rach2/sys/fs/fat32.c rach2/sys/fs/bcache.c rach2/sys/block/chain.c
 * fuzz-deps: rach2/sys/fs/fat32name.c rach2/sys/fs/fatcommon.c
 * fuzz-deps: rach2/sys/fs/fatchange.c rach2/sys/fs/refused.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * fuzz-deps: tests/host/compat/kheap_host.c tests/host/compat/blockmax_host.c
 * fuzz-deps: tests/host/compat/pressure_host.c tests/host/mkfatfixture.c
 * fuzz-deps: tests/host/compat/spinlock_host.c
 * fuzz-deps: tests/host/compat/kirq_none.c
 * fuzz-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * fuzz-deps: tests/host/compat/psi_none.c tests/host/compat/atomic_host.c
 * fuzz-deps: tests/host/compat/sleeplock_none.c tests/host/compat/rcu_none.c
 */
#include "../../rach2/sys/fs/fat32.h"
#include "fs_common.h"
#include "fuzz.h"

/* The input is what the driver parses, scattered into the seed volume:
   the boot sector, the first 4 KiB of the first table and the first 16 KiB
   of the data region, where the root directory and the first files are.
   The two offsets are read from the seed's own boot sector. */
#define IN_BOOT   512u
#define IN_FAT    4096u
#define IN_DATA   16384u
#define INPUT_MAX (IN_BOOT + IN_FAT + IN_DATA)

/* The maker's builder, in its own translation unit (FIXTURE_NO_MAIN). */
extern unsigned char *mkfatfixture_build(const char *option, unsigned long *bytes);

static const unsigned char *seed;
static unsigned long seed_bytes;
static unsigned long fat_at, data_at;

/** The little-endian 16-bit value at `p`. */
static uint32_t le16_at(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** The little-endian 32-bit value at `p`. */
static uint32_t le32_at(const unsigned char *p)
{
    return le16_at(p) | (le16_at(p + 2) << 16);
}

/**
 * The region at `at` takes the input's bytes from `from`, and zeros where the
 * input ends early.
 *
 * A short input then loses the regions after its end instead of keeping the
 * seed's, so libFuzzer cannot shorten an input to its first bytes and call
 * the coverage the same. Nothing is read from `data` when the input ends
 * before `from`, since `data + from` would be past the allocation.
 */
static void scatter(const unsigned char *data, unsigned long size, unsigned long at,
                    unsigned long from, unsigned long len)
{
    unsigned long have = size > from ? size - from : 0;

    if (have > len) {
        have = len;
    }
    if (have > 0) {
        __builtin_memcpy(fs_image + at, data + from, have);
    }
    __builtin_memset(fs_image + at + have, 0, len - have);
}

/** No walk runs beside the driver, so none is told of a moved directory. */
void vfs_seq_dir_moved(void)
{}

/** One thread here, with no lock to pass and nothing to switch to. */
void sched_service_point(void)
{}

/**
 * Build the seed volume on the first call, scatter the input into a copy of
 * it and exercise the driver over the result.
 */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    if (seed == 0) {
        seed = mkfatfixture_build(0, &seed_bytes);
        if (seed == 0 || seed_bytes > FS_IMAGE_MAX) {
            return 0;
        }
        fat_at = le16_at(seed + 14) * 512ul;
        data_at = fat_at + (unsigned long)seed[16] * le32_at(seed + 36) * 512ul;
    }
    if (size > INPUT_MAX) {
        size = INPUT_MAX;
    }
    __builtin_memcpy(fs_image, seed, seed_bytes);
    scatter(data, size, 0, 0, IN_BOOT);
    scatter(data, size, fat_at, IN_BOOT, IN_FAT);
    scatter(data, size, data_at, IN_BOOT + IN_FAT, IN_DATA);
    fs_image_bytes = seed_bytes;
    fs_exercise(&vfs_vfat_type);
    return 0;
}

/** The service point, as the kernel's with interrupts on: the code under
 * test runs with them on here. */
void sched_give_way(void)
{
    sched_service_point();
}
