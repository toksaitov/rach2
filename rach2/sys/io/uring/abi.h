/* The fixed-width Linux io_uring ABI shared by i386 and x86-64. */
#ifndef _URING_ABI_H_
#define _URING_ABI_H_

#define URING_OFF_SQ_RING 0ULL
#define URING_OFF_CQ_RING 0x8000000ULL
#define URING_OFF_SQES    0x10000000ULL

#define URING_SETUP_CQSIZE (1u << 3)
#define URING_SETUP_CLAMP  (1u << 4)

#define URING_FEAT_SINGLE_MMAP (1u << 0)
#define URING_FEAT_NODROP      (1u << 1)

#define URING_ENTER_GETEVENTS (1u << 0)

struct uring_offsets {
    uint32_t head;
    uint32_t tail;
    uint32_t mask;
    uint32_t entries;
    uint32_t stat;    /* SQ flags or CQ overflow */
    uint32_t payload; /* SQ dropped or CQE offset */
    uint32_t extra;   /* SQ array or CQ flags */
    uint32_t reserved;
    uint64_t user_addr;
};

struct uring_params {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t flags;
    uint32_t sq_thread_cpu;
    uint32_t sq_thread_idle;
    uint32_t features;
    uint32_t wq_fd;
    uint32_t reserved[3];
    struct uring_offsets sq;
    struct uring_offsets cq;
};

struct uring_sqe {
    uint8_t opcode;
    uint8_t flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t off;
    uint64_t addr;
    uint32_t len;
    uint32_t op_flags;
    uint64_t user_data;
    uint16_t buf_index;
    uint16_t personality;
    uint32_t extra;
    uint64_t addr3;
    uint64_t pad;
};

struct uring_cqe {
    uint64_t user_data;
    int32_t res;
    uint32_t flags;
};

#endif
