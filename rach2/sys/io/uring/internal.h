/* Ring operations and resource lifetimes under the big kernel lock. */
#ifndef _URING_INTERNAL_H_
#define _URING_INTERNAL_H_

#include "../../lib/kint.h"
#include "abi.h"

struct eventfd;
struct uring;
struct uring_buffers;
struct uring_files;

struct uring_resources {
    struct uring_buffers *buffers;
    struct uring_files *files;
    struct eventfd *event;
    int registering;
};

/** Use or release pages from the machine's ring memory budget. */
int uring_charge(int pages);

/** Publish a completion and give back its reserved CQ slot. */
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

/** Register or release the ring's files, buffers or counter, or return a
 * probe. */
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
