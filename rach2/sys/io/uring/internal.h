/* Ring operations and resource lifetimes, under the locks of each ring. */
#ifndef _URING_INTERNAL_H_
#define _URING_INTERNAL_H_

#include "../../lib/kint.h"
#include "../../lib/spinlock.h"
#include "../../proc/mutex.h"
#include "abi.h"

struct eventfd;
struct uring;
struct uring_buffers;
struct uring_files;

/* What is registered with a ring: the three pointers, each with a reference
 * on what it names, are changed under both locks, `registering` across the
 * whole of a registration, and read under either. */
struct uring_resources {
    struct mutex registering;
    struct spinlock lock;
    struct uring_buffers *buffers;
    struct uring_files *files;
    struct eventfd *event;
};

/** Use or release pages from the machine's ring memory budget. */
int uring_charge(int pages);

/** Take a reference to `ring`, whose caller has one, for a request that
 * outlives the call that made it. */
void uring_hold(struct uring *ring);

/** Drop a reference to `ring` and free it with the last. */
void uring_put(struct uring *ring);

/** Publish a completion and give back its reserved CQ slot. The caller has a
 * reference to the ring, and no lock that a wake may take. */
void uring_complete(struct uring *ring, uint64_t data, int32_t result);

/** Start the worker and its process hooks. Return 1 when available. */
int uring_async_start(void);

/** Wake the worker after a poll notification or a command pin revocation. */
void uring_async_kick(void);

/** Serve an asynchronous operation whose fields the submission has judged
 * (`sqe_check`). Set `*queued` when the worker owns its CQE. */
int32_t uring_async_submit(struct uring *ring, const struct uring_sqe *sqe, int *queued);

/** Remove the pending requests of a ring whose last file reference went. */
void uring_async_close(struct uring *ring);

/** Whether the opcode has an implementation to advertise in a probe. */
int uring_supported(uint8_t op);

/** Make `res`, zeroed, the resources of a new ring, with nothing
 * registered. */
void uring_resources_init(struct uring_resources *res);

/** Raise the registered eventfd, if there is one, for a completion. */
void uring_resources_signal(struct uring_resources *res);

/** Register or release the ring's files, buffers or counter, or return a
 * probe. One registration of a ring waits for another. */
int32_t uring_resources_ctl(struct uring_resources *res, uint32_t op, uintptr_t arg,
                            uint32_t count);

/** Release every object registered with the ring. May sleep. */
void uring_resources_close(struct uring_resources *res);

/** Serve a data request whose fields the submission has judged
 * (`sqe_check`) through the caller's or the ring's held file. */
int32_t uring_data(struct uring_resources *res, const struct uring_sqe *sqe);

/** Serve a device command through a held file. */
int32_t uring_device_cmd(struct uring *ring, struct uring_resources *res,
                         const struct uring_sqe *sqe, const void *command, int *queued);

#endif
