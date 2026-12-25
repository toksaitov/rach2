/**
 * Check System V detach errors and metadata against a model unmapper, and the
 * adjustments that a call's operations with SEM_UNDO make together.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/commit_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/spin_none.c
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 *
 * Unused exports are declared private before including sysv.c, so the host
 * compiler discards them. The unmapper reports a missing attachment, an
 * allocation failure or success; the real detach search and reaper run.
 */
#include "lib/kint.h"
struct isr_params;
struct tgroup;
struct ipcns;
struct sysv_row;
static long sys_ipc(struct isr_params *params);
static long sys_semop(struct isr_params *params);
static long sys_semget(struct isr_params *params);
static long sys_semctl(struct isr_params *params);
static long sys_shmget(struct isr_params *params);
static long sys_shmctl(struct isr_params *params);
static long sys_shmat(struct isr_params *params);
static long sys_shmdt(struct isr_params *params);
static long sys_msgget(struct isr_params *params);
static long sys_msgsnd(struct isr_params *params);
static long sys_msgrcv(struct isr_params *params);
static long sys_msgctl(struct isr_params *params);
static long sys_semtimedop_time64(struct isr_params *params);
static int sysv_ipc_restartable(const struct isr_params *params);
static void sysv_exit(struct tgroup *tg);
static int sysv_row_at(int kind, int i, struct sysv_row *row);
static void ipc_ns_gone(struct ipcns *ns);
#include "ipc/sysv.c"
#include "mm/shmem.h"

extern int printf(const char *format, ...);
extern int dprintf(int fd, const char *format, ...);

static process_t caller;
struct percpu cpu_table[NR_CPUS] = {{.current = &caller}};
static struct shm_seg segments[3];
static struct open_file files[3];
static struct shmem memory[3];
static int replies[3], unmaps, releases, frees;
static int failures;

#define ATTACHMENT  0x4000000u
#define DETACH_TIME 123
#define LAST_PID    42

#define CHECK(condition, detail)                                      \
    do {                                                              \
        if (!(condition)) {                                           \
            dprintf(2, "sysv-detach-hosttest: failed: %s\n", detail); \
            failures++;                                               \
        }                                                             \
    } while (0)

/** The model file's node is its shared-memory record. */
struct shmem *tmpfs_shmem(void *node)
{
    return node;
}

/** Count the unmap attempt and return the chosen result for its segment,
 * whose one mapping goes with a success. */
int32_t munmap_shm(uintptr_t addr, const struct shmem *sh, size_t size)
{
    int i = (int)(sh - memory);

    CHECK(addr == ATTACHMENT && size == PAGE_SIZE, "unmap arguments");
    unmaps++;
    if (replies[i] == 0) {
        memory[i].maps = 0;
    }
    return replies[i];
}

/** A segment's charge, which the rows never refuse. */
int shmem_commit(struct shmem *sh, uint32_t pages)
{
    (void)sh;
    (void)pages;
    return 0;
}

/** The attachments of a segment, which are its mappings here. */
uint32_t shm_attaches(const struct shmem *sh)
{
    return sh->maps;
}

/** A fixed clock makes a successful detach's timestamp observable. */
void get_current_time(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = DETACH_TIME;
    *nanoseconds = 0;
}

/** Count the reaper's release of a segment's file. */
void fd_ofd_unref(struct open_file *ofd)
{
    CHECK(ofd == &files[1], "only the detached segment's file is released");
    releases++;
}

/** Count the reaper's release of the model segment, whose storage is static. */
void kfree(void *p)
{
    CHECK(p == &segments[1], "only the detached segment is freed");
    frees++;
}

/** Populate three nonadjacent slots; the middle segment is marked removed. */
static void reset(void)
{
    int i;

    k_memset(tables, 0, sizeof(tables));
    k_memset(segments, 0, sizeof(segments));
    k_memset(files, 0, sizeof(files));
    unmaps = releases = frees = 0;
    shm_doomed = 1;
    caller.tgid = LAST_PID;
    for (i = 0; i < 3; i++) {
        int place = 1 + i * 6;

        segments[i].perm.place = place;
        segments[i].perm.refs = 1;
        memory[i].maps = 1;
        segments[i].size = PAGE_SIZE;
        segments[i].ofd = &files[i];
        segments[i].dtime = 17;
        segments[i].lpid = 19;
        files[i].vnode = &memory[i];
        tables[SYSV_SHM][place] = &segments[i].perm;
        replies[i] = -EINVAL;
    }
    segments[1].perm.mode = SHM_DEST;
}

/** An error changes neither detach metadata nor the removed segment's life. */
static void check_unchanged(void)
{
    CHECK(segments[1].dtime == 17 && segments[1].lpid == 19,
          "failed detach preserves time and last operator");
    CHECK(tables[SYSV_SHM][7] == &segments[1].perm && !segments[1].perm.removed &&
              segments[1].perm.refs == 1 && releases == 0 && frees == 0,
          "failed detach neither reaps nor releases a segment");
}

/**
 * Two operations of one call on one semaphore, each with SEM_UNDO, are judged
 * by the sum of their adjustments: past the bound they give ERANGE and change
 * nothing, and within it both count. A call that must wait takes back the
 * adjustment of the operation before the one that waits.
 */
static void check_adjustments(void)
{
    struct sem sem = {0, 0, 0, 0};
    struct sem_set set;
    struct sem_undo undo;
    int16_t adj = -30000;
    struct sembuf past[2] = {{0, 2000, SEM_UNDO}, {0, 2000, SEM_UNDO}};
    struct sembuf within[2] = {{0, 1000, SEM_UNDO}, {0, 1000, SEM_UNDO}};
    struct sembuf waits[2] = {{0, 100, SEM_UNDO}, {0, -5000, 0}};
    uint32_t blocked = 0;

    k_memset(&set, 0, sizeof(set));
    k_memset(&undo, 0, sizeof(undo));
    set.nsems = 1;
    set.sems = &sem;
    undo.set = &set;
    undo.adj = &adj;
    CHECK(sem_try(&set, past, 2, &undo, &blocked) == -ERANGE && sem.val == 0 && adj == -30000,
          "adjustments past the bound together give ERANGE and change nothing");
    CHECK(sem_try(&set, within, 2, &undo, &blocked) == 0 && sem.val == 2000 && adj == -32000,
          "adjustments within the bound are both counted");
    CHECK(sem_try(&set, waits, 2, &undo, &blocked) == 1 && blocked == 1 && sem.val == 2000 &&
              adj == -32000,
          "a call that must wait takes its adjustment back");
}

/** Run the search, error, successful-detach and adjustment cases; 0 if all
 * pass. */
int main(void)
{
    reset();
    CHECK(shm_dt(ATTACHMENT + 1) == -EINVAL && unmaps == 0,
          "unaligned address fails before the search");
    check_unchanged();

    reset();
    CHECK(shm_dt(ATTACHMENT) == -EINVAL && unmaps == 3,
          "missing attachment searches every occupied slot");
    check_unchanged();

    reset();
    replies[1] = -ENOMEM;
    replies[2] = 0;
    CHECK(shm_dt(ATTACHMENT) == -ENOMEM && unmaps == 2,
          "unmap ENOMEM is returned without searching later slots");
    check_unchanged();

    reset();
    replies[1] = 0;
    CHECK(shm_dt(ATTACHMENT) == 0 && unmaps == 2,
          "successful detach skips the preceding nonattachment");
    CHECK(segments[1].dtime == DETACH_TIME && segments[1].lpid == LAST_PID,
          "successful detach records time and last operator");
    CHECK(tables[SYSV_SHM][7] == NULL && segments[1].perm.removed && shm_doomed == 0 &&
              releases == 1 && frees == 1,
          "successful detach reaps the removed segment once");
    check_adjustments();
    if (failures) {
        return 1;
    }
    printf(
        "sysv-detach-hosttest: result: pass: detach errors and metadata, semaphore adjustments\n");
    return 0;
}
