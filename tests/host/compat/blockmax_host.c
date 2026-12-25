/*
 * The calls the buffer cache and the FAT drivers make into the block layer
 * on the host: the most a device takes in one request and its flags, read
 * from the record itself, since a host test's devices have no partition
 * views over them; the device's flush, which a fake device has nothing to do
 * for; the device that takes its requests, itself; a request with
 * flags, whose flags a test reads back; and several writes at once, when a test
 * asks for them, answered in the order it chooses.
 */

#include "block/block.h"
#include "block/writes.h"
#include "lib/kerrno.h"

extern void *malloc(size_t n);
extern void free(void *p);
extern char *getenv(const char *name);
extern int atoi(const char *s);

/** The device's own `max_sectors`, or BLOCK_REQ_SECTORS when it is 0. */
uint32_t block_max_sectors(block_device_t *device)
{
    return device->max_sectors ? device->max_sectors : BLOCK_REQ_SECTORS;
}

/* Several writes at once (block/writes.h). A test turns them on, for every
 * device, by `blockmax_answers`: which of the `n` writes that a set has out, by
 * their age from 0, the disk answers now, or -1 for none yet, which it does not
 * say when the caller waits (`wait`). A write reaches the device when it is
 * answered, by `block_request`, with the bytes that the request had when it was
 * sent. `blockmax_room` says whether the pool has room for one more of a set
 * with `n` out, always when NULL, and requests longer than `blockmax_longest`
 * sectors, when that is not 0, find no memory. `blockmax_several` turns them
 * on with answers in a random order from a seed, as SEVERAL=SEED in the
 * environment does for a test that calls neither. `blockmax_sending` is called
 * for each write as it is sent, and `blockmax_answering` is the number of the
 * write that is answered now, from 1 in the order they were sent, or 0. */
int (*blockmax_answers)(int n, int wait);
int (*blockmax_room)(int n);
uint32_t blockmax_longest;
void (*blockmax_sending)(uint64_t lba, uint32_t count);
int blockmax_answering;
int blockmax_sent;     /* the writes sent, of every set */
int blockmax_out;      /* those not ended */
int blockmax_out_most; /* the most there have been */

/* What a test reads back and sets: the flags of the last request made with
 * flags, the flushes asked for, and what each flush answers. */
uint32_t blockmax_last_flags;
int blockmax_flushes;
int blockmax_flush_rc;
int blockmax_flushes_early; /* those begun with a write of a set still out */
/* Run once inside the next flush, after the device's part and before the
 * flush returns, as another processor's write may come then; then cleared. */
void (*blockmax_flush_hook)(void);

/** The device's flush on the host: a fake device holds nothing back, and the
 * flush answers `blockmax_flush_rc`, which a test sets to make it fail. */
int block_flush(block_device_t *device)
{
    void (*hook)(void) = blockmax_flush_hook;

    (void)device;
    blockmax_flushes++;
    blockmax_flushes_early += blockmax_out != 0;
    if (hook) {
        blockmax_flush_hook = 0;
        hook();
    }
    return blockmax_flush_rc;
}

/** The device's flags: a host device has no partition view over it. */
uint32_t block_flags(block_device_t *device)
{
    return device->flags;
}

/** The device that takes the requests: a host device has no partition view
 * over it. */
block_device_t *block_submitter(block_device_t *dev)
{
    return dev;
}

/** A request with flags on the host: a fake device keeps no cache of its
 * own, so a write without the flush is the write. */
int block_request_flags(block_device_t *device, int write, uint64_t lba, uint32_t count,
                        void *buffer, uint32_t flags)
{
    blockmax_last_flags = flags;
    return block_request(device, write, lba, count, buffer);
}

static uint32_t answers_state;

/** The answers of `blockmax_several`. */
static int answers_random(int n, int wait)
{
    answers_state = answers_state * 1664525u + 1013904223u;
    return wait || (answers_state >> 28) == 0 ? (int)((answers_state >> 8) % (uint32_t)n) : -1;
}

/** Have several writes out from here on, which end in an order from `seed`. */
void blockmax_several(uint32_t seed)
{
    answers_state = seed;
    blockmax_answers = answers_random;
}

int block_writes_open(struct block_writes *set, block_device_t *device)
{
    if (!blockmax_answers && getenv("SEVERAL")) {
        blockmax_several((uint32_t)atoi(getenv("SEVERAL")));
    }
    __builtin_memset(set, 0, sizeof(*set));
    set->device = device;
    return blockmax_answers != 0;
}

int block_writes_begin(struct block_writes *set, uint64_t lba, uint32_t count, uint8_t **data)
{
    struct block_request *r;
    int place = 0;

    if (set->n == BLOCK_WRITES_MOST || (set->n && blockmax_room && !blockmax_room(set->n))) {
        return -EAGAIN;
    }
    if (blockmax_longest && count > blockmax_longest) {
        return set->n ? -EAGAIN : -ENOMEM;
    }
    while (set->out[place]) {
        place++;
    }
    r = malloc(sizeof(*r));
    __builtin_memset(r, 0, sizeof(*r));
    r->page = malloc(count * BLOCK_SECTOR_SIZE);
    r->lba = lba;
    r->count = count;
    set->out[place] = r;
    set->n++;
    *data = r->page;
    return place;
}

int block_writes_send(struct block_writes *set, int place, uint32_t flags)
{
    set->out[place]->flags = flags;
    set->out[place]->generation = (uint32_t)++blockmax_sent;
    blockmax_last_flags = flags;
    if (blockmax_sending) {
        blockmax_sending(set->out[place]->lba, set->out[place]->count);
    }
    blockmax_out++;
    blockmax_out_most = blockmax_out > blockmax_out_most ? blockmax_out : blockmax_out_most;
    return 0;
}

/** The place of the write of `set` that `age` others were sent before. */
static int writes_aged(const struct block_writes *set, int age)
{
    int i, k;

    for (i = 0; i < BLOCK_WRITES_MOST; i++) {
        int before = 0;

        for (k = 0; set->out[i] && k < BLOCK_WRITES_MOST; k++) {
            before += set->out[k] && set->out[k]->generation < set->out[i]->generation;
        }
        if (set->out[i] && before == age) {
            return i;
        }
    }
    return -1;
}

int block_writes_end(struct block_writes *set, int wait, int *status)
{
    int age = set->n ? blockmax_answers(set->n, wait) : -1, place;
    struct block_request *r;

    if (age < 0) {
        return -1;
    }
    place = writes_aged(set, age);
    r = set->out[place];
    blockmax_answering = (int)r->generation;
    *status = block_request(set->device, 1, r->lba, r->count, r->page);
    blockmax_answering = 0;
    set->out[place] = 0;
    set->n--;
    blockmax_out--;
    free(r->page);
    free(r);
    return place;
}
