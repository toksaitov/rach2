/* The walk sequence of fs/walkseq.c for a single-threaded host test: the
 * same counts, with no lock, no waiters and no walk gate to arm, and a
 * switch that lets the test make changes as another thread. */
#include "fs/walkseq.h"

/* The sequence, which moves at each beginning and end of a change, and the
 * count of the changes under way; and of those, as fs/walkseq.c keeps them
 * for each thread, the changes under way the test's thread began and the
 * moves they made. `seq_other` set makes the changes that begin and end
 * another thread's (`walkseq_host_other`). */
static uint64_t seq_now;
static uint32_t seq_active;
static uint32_t own_tokens;
static uint64_t own_moves;
static int seq_other;

/* The changes of WALK_PLACES and of WALK_OTHERS, as fs/walkseq.c counts them
 * apart. */
static struct walk_count places;
static struct walk_count others;

/** Make the changes that begin and end from now another thread's when `on`
 * is set, and the test thread's own, as at the start, when it is clear. */
void walkseq_host_other(int on)
{
    seq_other = on;
}

/** Begin a change counted by `c`. */
void walk_count_begin(struct walk_count *c)
{
    c->active++;
    c->moves++;
}

/** End a change counted by `c`. */
void walk_count_end(struct walk_count *c)
{
    c->moves++;
    c->active--;
}

/** The count `c` into `*moves`: 1 when no change is under way. */
int walk_count_read(const struct walk_count *c, uint32_t *moves)
{
    *moves = c->moves;
    return c->active == 0;
}

/** Whether no change of `c` has begun since it read `moves`. */
int walk_count_still(const struct walk_count *c, uint32_t moves)
{
    return c->active == 0 && c->moves == moves;
}

/** Begin a change of `kind`: one more under way, and the sequence moves. */
void vfs_seq_begin_as(int kind)
{
    if (kind & WALK_PLACES) {
        walk_count_begin(&places);
    }
    if (kind & WALK_OTHERS) {
        walk_count_begin(&others);
    }
    seq_active++;
    seq_now++;
    if (!seq_other) {
        own_tokens++;
        own_moves++;
    }
}

/** Begin a change of what no count of its own tells of. */
void vfs_seq_begin(void)
{
    vfs_seq_begin_as(WALK_PLACES);
}

/** End a change of `kind`: one fewer under way, and the sequence moves. */
void vfs_seq_end_as(int kind)
{
    if (kind & WALK_PLACES) {
        walk_count_end(&places);
    }
    if (kind & WALK_OTHERS) {
        walk_count_end(&others);
    }
    if (!seq_other && own_tokens > 0) {
        own_tokens--;
        own_moves++;
    }
    seq_active--;
    seq_now++;
}

/** End a change `vfs_seq_begin` began. */
void vfs_seq_end(void)
{
    vfs_seq_end_as(WALK_PLACES);
}

/** The sequence into `*seq`, less the moves of the thread's own changes,
 * as fs/walkseq.c takes them out; 1 when no change is under way but the
 * thread's own. */
int vfs_seq_read(uint64_t *seq)
{
    *seq = seq_now - own_moves;
    return seq_active == own_tokens;
}

/** Whether no other thread's change is under way or has come since
 * `seq`. */
int vfs_seq_still(uint64_t seq)
{
    return seq_active == own_tokens && seq_now - own_moves == seq;
}

/** `vfs_seq_still` and `vfs_seq_begin_as` as one step. */
int vfs_seq_begin_if(uint64_t seq, int kind)
{
    if (!vfs_seq_still(seq)) {
        return 0;
    }
    vfs_seq_begin_as(kind);
    return 1;
}

/** The tables of /sys and /dev, which no host test changes. */
int vfs_tables_read(uint64_t *seq)
{
    *seq = 0;
    return 1;
}

/** Whether no table has changed since: always. */
int vfs_tables_still(uint64_t seq)
{
    return seq == 0;
}

/** Begin what a walk has read, as fs/walkseq.c does. */
int walk_seen_begin(struct walk_seen *s, const struct walk_count *own)
{
    uint32_t moves;
    int calm = walk_count_read(&places, &moves);

    s->places = moves;
    s->seq = s->renames = s->others = 0;
    s->ask = WALK_ASK_PATH;
    s->others_read = s->full = 0;
    s->n = 0;
    s->own = own;
    s->own_moves = 0;
    return calm && own_tokens == 0 && (!own || walk_count_read(own, &s->own_moves));
}

/** Begin a walk that asks the one sequence, as fs/walkseq.c does. */
int walk_seen_begin_all(struct walk_seen *s)
{
    (void)walk_seen_begin(s, 0);
    s->ask = WALK_ASK_ALL;
    return vfs_seq_read(&s->seq);
}

/** Note a name of a type without counts, as fs/walkseq.c does. */
int walk_seen_others(struct walk_seen *s)
{
    uint32_t moves;

    if (s->ask == WALK_ASK_PATH && !s->others_read) {
        s->others_read = walk_count_read(&others, &moves);
        s->others = moves;
        return s->others_read;
    }
    return 1;
}

/** Whether no mount and neither directory of the walk's thread changed. */
int walk_seen_places_still(const struct walk_seen *s)
{
    if (s->ask != WALK_ASK_PATH) {
        return vfs_seq_still(s->seq);
    }
    return walk_count_still(&places, (uint32_t)s->places) &&
           (!s->own || walk_count_still(s->own, s->own_moves));
}

/** Whether a path made since `s` began still holds: these tests rename no
 * name beside a walk. */
int walk_seen_above_still(const struct walk_seen *s)
{
    return walk_seen_places_still(s);
}

/** Whether nothing the walk has read has changed: these tests' walks note
 * no name, which only the name cache could judge. */
int walk_seen_still(struct walk_seen *s)
{
    if (s->ask != WALK_ASK_PATH) {
        return walk_seen_places_still(s);
    }
    (void)vfs_seq_read(&s->seq);
    return walk_seen_places_still(s) &&
           (!s->others_read || walk_count_still(&others, (uint32_t)s->others));
}

/** The sequence into `*seq`, with no other thread's change to wait for. */
void vfs_seq_wait(uint64_t *seq)
{
    (void)vfs_seq_read(seq);
}

/** Whether the thread began a change it has not ended. */
int vfs_seq_mine(void)
{
    return own_tokens != 0;
}

/** Note that a walk has gone again: nothing here, with no clock to keep the
 * changes of another thread back by. */
void vfs_seq_lost(uint32_t times)
{
    (void)times;
}

/** Whether the changes of names take the big lock for a walk that lost: no. */
int vfs_seq_crowded(void)
{
    return 0;
}

/* The last walk's stamp, the single thread's. */
static struct vfs_stamp stamp_last;

/** Leave `seq` as the last walk's stamp, checked when `on`. */
void vfs_stamp_set(uint64_t seq, int on)
{
    stamp_last.seq = seq;
    stamp_last.on = on;
}

/** The last walk's stamp, into `*st`. */
void vfs_stamp_get(struct vfs_stamp *st)
{
    *st = stamp_last;
}

/** Whether nothing has changed what a path names since `st`. */
int vfs_stamp_still(const struct vfs_stamp *st)
{
    return !st->on || vfs_seq_still(st->seq);
}

/** Whether the stamp a call consumes still holds: always, with no other
 * thread. */
int vfs_consume_still(void)
{
    return 1;
}

/** Whether `st` still holds, for a look before the hand-off. */
int vfs_stamp_holds(const struct vfs_stamp *st)
{
    return vfs_stamp_still(st);
}

/** Make `st` the stamp of a walk at `seq`, checked when `on`. */
void vfs_stamp_init(struct vfs_stamp *st, uint64_t seq, int on)
{
    st->seq = seq;
    st->on = on;
    st->path = 0;
    st->also = 0;
}

/** `vfs_stamp_still` and the beginning of a change of `kind` as one step. */
int vfs_stamp_begin_as(const struct vfs_stamp *st, int kind)
{
    if (!vfs_stamp_still(st)) {
        return 0;
    }
    vfs_seq_begin_as(kind);
    return 1;
}

/** `vfs_stamp_begin_as` of a change no count of its own tells of. */
int vfs_stamp_begin(const struct vfs_stamp *st)
{
    return vfs_stamp_begin_as(st, WALK_PLACES);
}

/** Whether the last stamp asked of moved: never, with no other thread. */
int vfs_stamp_failed(void)
{
    return 0;
}

/** The walk gate, which no host test arms. */
void walk_gate(int event)
{
    (void)event;
}

/** The walk gate's fault, which no host test arms. */
int walk_gate_fault(void)
{
    return 0;
}
