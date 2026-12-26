/*
 * refuse_write.h: a disk that refuses some writes for good, for a host test
 * that has its own device: each write with a marked sector in it, whatever its
 * place, or one of a range of sectors. The test includes this file once.
 */
#ifndef REFUSE_WRITE_H_
#define REFUSE_WRITE_H_

/* The first bytes of a marked sector, and whether such are refused. */
static const unsigned char refuse_mark[16] = "refuse this one";
static int refuse_marked;
/* The sectors refused whatever they have, none when the two are equal. */
static uint64_t refuse_from, refuse_to;
/* The writes refused. */
static int refused_writes_made;

/* The sectors of a write that failed (`fail_write`), none when 0. */
static uint64_t failed_lba;
static uint32_t failed_count;

/** The write of `count` sectors at `lba` fails, and so does what the cache
 * sends of it again (`fails_again`). */
static void fail_write(uint64_t lba, uint32_t count)
{
    failed_lba = lba;
    failed_count = count;
}

/** Whether the write of `count` sectors at `lba` is a part of the one that
 * failed just before it: the cache sends a buffer with files' data again in
 * parts, whose success would make the fault none. Any other write ends the
 * fault. */
static int fails_again(uint64_t lba, uint32_t count)
{
    if (count < failed_count && lba >= failed_lba && lba + count <= failed_lba + failed_count) {
        return 1;
    }
    failed_count = 0;
    return 0;
}

/** Whether the disk refuses the write of `count` sectors `buf` at `lba`, which
 * it then counts. */
static int refuse_write(uint64_t lba, uint32_t count, const unsigned char *buf)
{
    int hit = lba < refuse_to && lba + count > refuse_from;
    uint32_t i;

    for (i = 0; !hit && refuse_marked && i < count; i++) {
        hit = __builtin_memcmp(buf + i * 512u, refuse_mark, sizeof(refuse_mark)) == 0;
    }
    refused_writes_made += hit;
    return hit;
}

#endif /* REFUSE_WRITE_H_ */
