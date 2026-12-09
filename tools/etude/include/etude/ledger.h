/*
 * ledger.h: the durable claims of one machine's resources, and the requests
 * that wait for them. A worker records a claim before it runs anything,
 * registers each process of the claim before the process runs its program,
 * and ends the claim when the cleanup is confirmed. A claim whose worker has
 * gone is released only when its processes are proved to have ended.
 * tools/etude/Readme.md describes it.
 */
#ifndef ETUDE_LEDGER_H
#define ETUDE_LEDGER_H

#include <stddef.h>
#include <stdint.h>

#include "etude/exec.h"

/* The ledger of one machine, open in one process. */
struct etude_ledger;

/* One resource of a claim, or one limit of the machine's. */
struct etude_ledger_res {
    const char *name; /* letters, digits, `.`, `_`, `:` and `-` */
    uint64_t amount;
};

/* What a claim is, as a reading of the ledger judges it. */
enum etude_claim_status {
    ETUDE_CLAIM_OWNED,    /* its worker runs and answers for it */
    ETUDE_CLAIM_LIVE,     /* its worker has gone and a process of it runs */
    ETUDE_CLAIM_UNCERTAIN /* nothing proves that its processes have ended */
};

/* A claim or a request, as etude_ledger_list gives it, for the visit. */
struct etude_ledger_claim {
    const char *id;
    const char *system; /* the operating system that recorded it */
    struct etude_pid owner;
    const char *account; /* "" for a claim that etude_ledger_reserve made */
    const char *state;   /* reserved, running or uncertain; a request's waiting or blocked */
    enum etude_claim_status status;
    const char *why; /* what keeps a claim that is not owned, or "" */
    const struct etude_ledger_res *res;
    size_t nres;
    size_t nproc; /* the processes registered */
    long running; /* of a live claim: a process of it that runs, or 0 */
    long group;   /* else its case's process group, which has a member, or 0 */
};

/**
 * Open the ledger in directory `dir`, made if it is missing.
 *
 * The handle is used from one thread. A process opens one handle on a
 * ledger, since on POSIX systems the lock of a second handle in the same
 * process does not exclude the first.
 *
 * @return the ledger, or NULL with errno set.
 */
struct etude_ledger *etude_ledger_open(const char *dir);

/** Close the ledger; its claims stay. */
void etude_ledger_close(struct etude_ledger *l);

/**
 * Record claim `id` of the resources `res`, owned by this process, before
 * anything of it runs.
 *
 * The ledger first releases the claims that recovery proves free. With
 * `cap`, it refuses a claim that would take any resource the limits name
 * past its limit, counting every claim it keeps, whatever its status, or
 * that would take what the protected request needs, or a host lock that a
 * waiting request asks for, as etude_ledger_admit says.
 *
 * @return 0 once the claim is durable; -1 with errno EEXIST for an identity
 *         the ledger has, EAGAIN for a claim past a limit, EINVAL for a bad
 *         identity or name, EBADMSG for a ledger that does not parse, or an
 *         error of the system.
 */
int etude_ledger_reserve(struct etude_ledger *l, const char *id, const struct etude_ledger_res *res,
                         size_t nres, const struct etude_ledger_res *cap, size_t ncap);

/**
 * Ask for claim `id` of the resources `res` for account `account`, within
 * the machine's limits `cap`, before anything of it runs.
 *
 * A request that is refused for now waits in the ledger when `wait` is set,
 * and the next call with the same identity asks again; without `wait` it
 * leaves nothing behind, and a request of that identity that waited is
 * withdrawn. One waiting request of the machine is protected: the claim is
 * admitted only when it fits beside every claim the ledger keeps and, of
 * each resource it takes, leaves free what the protected request needs, so
 * that the protected request is admitted once enough claims have ended, or
 * when it fits beside the protected request at that request's expected
 * start, as etude_ledger_admit_for says; the claim itself has no forecast. The
 * protected request is chosen when there is none, from the requests that
 * could ever fit: the one whose account holds the fewest claims, and of
 * those the one that has waited longest. It stays protected until it is
 * admitted or withdrawn, or until claims that only a person can release,
 * whose worker and processes have ended with the cleanup unconfirmed, leave
 * it no room. A host lock, a resource named `lock:NAME`, goes to the
 * requests that wait for it in the order of their arrival: a claim other
 * than the protected request's is refused while a request that arrived
 * before it waits for a lock it takes and the two would pass the lock's
 * limit together. The worker withdraws a request it no longer wants, with
 * etude_ledger_withdraw; a request whose owner has ended is removed.
 *
 * @return 0 once the claim is durable, as etude_ledger_reserve; -1 with
 *         errno EAGAIN while the request waits or was refused for now, ERANGE
 *         for a request that the limits cannot hold, ENOSPC for one that
 *         cannot fit beside the claims only a person can release, EEXIST for an
 *         identity of a claim, or of another owner's request, EINVAL for a
 *         bad identity, account or name, or one of etude_ledger_reserve's.
 */
int etude_ledger_admit(struct etude_ledger *l, const char *id, const char *account,
                       const struct etude_ledger_res *res, size_t nres,
                       const struct etude_ledger_res *cap, size_t ncap, int wait);

/**
 * Ask for claim `id` as etude_ledger_admit does, with `forecast_us`, the
 * claim's expected elapsed time in microseconds, or 0 when it is unknown.
 *
 * An admitted claim keeps its forecast and the time of day of its admission,
 * from which the ledger judges when it is expected to end: its admission
 * plus its forecast, or, once that has passed, the present plus its forecast
 * again. A claim that takes what the protected request needs is still
 * admitted when the protected request has an expected start, the earliest
 * time by which the claims expected to end leave it room, and the claim is
 * expected to end by then, or fits beside the protected request and the
 * claims expected to run past then. A claim with no forecast is taken never
 * to end, so the protected request has no expected start while it waits for
 * one, and nothing is admitted beside it on a forecast.
 *
 * @return as etude_ledger_admit.
 */
int etude_ledger_admit_for(struct etude_ledger *l, const char *id, const char *account,
                           const struct etude_ledger_res *res, size_t nres,
                           const struct etude_ledger_res *cap, size_t ncap, int wait,
                           uint64_t forecast_us);

/**
 * Have ledger `l` read the time of day, in microseconds since the epoch,
 * from `now` called with `ctx` in place of the system's clock, as a replay of
 * a run's schedule does; a NULL `now` restores the system's clock.
 */
void etude_ledger_clock(struct etude_ledger *l, uint64_t (*now)(void *ctx), void *ctx);

/**
 * Withdraw request `id` of this process, which waits for admission.
 *
 * @return 0; or -1 with errno ENOENT for no such request, EPERM for one of
 *         another owner, EINVAL for a claim already admitted, or one of
 *         etude_ledger_reserve's.
 */
int etude_ledger_withdraw(struct etude_ledger *l, const char *id);

/**
 * Register the keeper and the process of attempt `attempt_id`, whose claim
 * has the attempt's identity, before the process runs its program.
 *
 * Its type is etude_register_fn, with the ledger as `ctx`, so that the
 * executor calls it between making the process and releasing it. Only the
 * claim's owner registers.
 *
 * @return 0 once the processes are durable in the claim, or an error number:
 *         ENOENT for no such claim, EPERM for a claim of another owner, or
 *         one of etude_ledger_reserve's.
 */
int etude_ledger_register(void *ledger, const char *attempt_id, const struct etude_pid *keeper,
                          const struct etude_pid *process);

/**
 * Register a descendant that attempt `attempt_id` reported, which may outlive
 * the attempt's process.
 *
 * Its type is etude_child_fn, with the ledger as `ctx`.
 *
 * @return 0, or an error number as etude_ledger_register gives.
 */
int etude_ledger_child(void *ledger, const char *attempt_id, const struct etude_pid *child);

/**
 * Write into `buf` the path of the file where the keeper of claim `id`
 * records its cleanup, the `verdict` of the attempt's etude_exec_spec.
 *
 * @return 0, or -1 with errno ERANGE when `size` is too small, or ENOMEM.
 */
int etude_ledger_verdict_path(const struct etude_ledger *l, const char *id, char *buf, size_t size);

/**
 * End claim `id` of this process: release it when `cleanup` is confirmed,
 * and keep it as uncertain when it is not.
 *
 * @return 0; or -1 with errno ENOENT for no such claim, EPERM for a claim of
 *         another owner, EINVAL for a cleanup still pending or a request, or
 *         one of etude_ledger_reserve's.
 */
int etude_ledger_finish(struct etude_ledger *l, const char *id, enum etude_cleanup cleanup);

/**
 * Release every claim that recovery proves free, and give their count in
 * `*freed` when it is not NULL.
 *
 * A claim is free when it was recorded in an earlier boot of the machine,
 * or when its owner has ended and either it registered no process, or each
 * of its processes has ended, its process group has no member, and its
 * keeper confirmed the cleanup. A claim of another operating system, and
 * one that anything leaves in doubt, is kept.
 *
 * @return 0, or -1 with errno set as etude_ledger_reserve gives.
 */
int etude_ledger_recover(struct etude_ledger *l, size_t *freed);

/**
 * Recover, then give each claim and request kept to `visit`, which returns
 * nonzero to stop.
 *
 * A live claim names what runs: `running`, a process of it that runs, or
 * when none does, `group`, the process group of its case, which still has
 * a member.
 *
 * @return 0, the nonzero value `visit` returned, or -1 with errno set.
 */
int etude_ledger_list(struct etude_ledger *l,
                      int (*visit)(const struct etude_ledger_claim *c, void *ctx), void *ctx);

/**
 * Release claim `id`, which is not owned, once a person has established
 * that nothing of it runs.
 *
 * @return 0; or -1 with errno ENOENT for no such claim, EBUSY for a claim
 *         whose owner runs, or one of etude_ledger_reserve's.
 */
int etude_ledger_drop(struct etude_ledger *l, const char *id);

#endif
