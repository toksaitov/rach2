/*
 * virtio_gpu.h: the virtio GPU as the driver sees it: the device's commands
 * and configuration (virtio 1.2, 5.7), the driver's own ioctls as Linux
 * 6.12's virtgpu_drm.h gives them, and the driver's records.
 */
#ifndef _VIRTIO_GPU_H_
#define _VIRTIO_GPU_H_

#include "drm.h"
#include "../virtio/virtio.h"

/* ------------------------------------------------------------------------
 * The device (virtio 1.2, 5.7; Linux's include/uapi/linux/virtio_gpu.h).
 * Every field is little-endian, as the processors Rach2 runs on are.
 */

/* Feature bits. */
#define VIRTIO_GPU_F_VIRGL         0
#define VIRTIO_GPU_F_EDID          1
#define VIRTIO_GPU_F_RESOURCE_UUID 2
#define VIRTIO_GPU_F_RESOURCE_BLOB 3
#define VIRTIO_GPU_F_CONTEXT_INIT  4

/* The two queues. */
#define VIRTIO_GPU_QUEUE_CONTROL 0
#define VIRTIO_GPU_QUEUE_CURSOR  1

/* Commands and responses: the `type` of a header. */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO         0x0100u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D       0x0101u
#define VIRTIO_GPU_CMD_RESOURCE_UNREF           0x0102u
#define VIRTIO_GPU_CMD_SET_SCANOUT              0x0103u
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH           0x0104u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D      0x0105u
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING  0x0106u
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING  0x0107u
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO          0x0108u
#define VIRTIO_GPU_CMD_GET_CAPSET               0x0109u
#define VIRTIO_GPU_CMD_GET_EDID                 0x010Au
#define VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID     0x010Bu
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB     0x010Cu
#define VIRTIO_GPU_CMD_SET_SCANOUT_BLOB         0x010Du
#define VIRTIO_GPU_CMD_CTX_CREATE               0x0200u
#define VIRTIO_GPU_CMD_CTX_DESTROY              0x0201u
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE      0x0202u
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE      0x0203u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D       0x0204u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D      0x0205u
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D    0x0206u
#define VIRTIO_GPU_CMD_SUBMIT_3D                0x0207u
#define VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB        0x0208u
#define VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB      0x0209u
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO          0x1102u
#define VIRTIO_GPU_RESP_OK_CAPSET               0x1103u
#define VIRTIO_GPU_CMD_UPDATE_CURSOR            0x0300u
#define VIRTIO_GPU_CMD_MOVE_CURSOR              0x0301u
#define VIRTIO_GPU_RESP_OK_NODATA               0x1100u
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO         0x1101u
#define VIRTIO_GPU_RESP_OK_EDID                 0x1104u
#define VIRTIO_GPU_RESP_OK_RESOURCE_UUID        0x1105u
#define VIRTIO_GPU_RESP_OK_MAP_INFO             0x1106u
#define VIRTIO_GPU_RESP_ERR_UNSPEC              0x1200u
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY       0x1201u
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID  0x1202u
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203u
#define VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID  0x1204u
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER   0x1205u

/* A header's `flags`: the device answers once the command's work is done,
 * and copies `fence_id` into its answer. */
#define VIRTIO_GPU_FLAG_FENCE         1u
/* With FENCE: the fence is on ring `ring_idx` of the command's context,
 * which retires it in that ring's order alone. */
#define VIRTIO_GPU_FLAG_INFO_RING_IDX 2u

/* Where a blob's memory is, and what it may be used for. */
#define VIRTIO_GPU_BLOB_MEM_GUEST             1u
#define VIRTIO_GPU_BLOB_MEM_HOST3D            2u
#define VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST      3u
#define VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE     1u
#define VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE    2u
#define VIRTIO_GPU_BLOB_FLAG_USE_CROSS_DEVICE 4u

/* The cache type a MAP_BLOB answer gives the mapping, in its low bits. */
#define VIRTIO_GPU_MAP_CACHE_MASK     0x0Fu
#define VIRTIO_GPU_MAP_CACHE_NONE     0u
#define VIRTIO_GPU_MAP_CACHE_CACHED   1u
#define VIRTIO_GPU_MAP_CACHE_UNCACHED 2u
#define VIRTIO_GPU_MAP_CACHE_WC       3u

/* CTX_CREATE's `context_init`: the context's capability set in its low
 * byte, 0 for the device's default. */
#define VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK 0xFFu

/* Capability set ids. */
#define VIRTIO_GPU_CAPSET_VIRGL            1u
#define VIRTIO_GPU_CAPSET_VIRGL2           2u
#define VIRTIO_GPU_CAPSET_GFXSTREAM_VULKAN 3u
#define VIRTIO_GPU_CAPSET_VENUS            4u
#define VIRTIO_GPU_CAPSET_CROSS_DOMAIN     5u
#define VIRTIO_GPU_CAPSET_DRM              6u

/* The shared memory region of host-visible memory, which MAP_BLOB places
 * blobs in (virtio 1.2, 5.7.5). */
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE 1u

/* The resource formats of 2D resources. */
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1u
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2u
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3u
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM 4u

/* `events_read` of the configuration: the displays changed. */
#define VIRTIO_GPU_EVENT_DISPLAY 1u

#define VIRTIO_GPU_MAX_SCANOUTS 16

struct virtio_gpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
    uint8_t padding[3];
};

struct virtio_gpu_rect {
    uint32_t x, y, width, height;
};

struct virtio_gpu_display_one {
    struct virtio_gpu_rect r;
    uint32_t enabled;
    uint32_t flags;
};

struct virtio_gpu_resp_display_info {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_display_one pmodes[VIRTIO_GPU_MAX_SCANOUTS];
};

struct virtio_gpu_cmd_get_edid {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t scanout;
    uint32_t padding;
};

struct virtio_gpu_resp_edid {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t size;
    uint32_t padding;
    uint8_t edid[1024];
};

struct virtio_gpu_resource_create_2d {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width, height;
};

struct virtio_gpu_resource_unref {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_set_scanout {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint32_t scanout_id;
    uint32_t resource_id;
};

/* SET_SCANOUT_BLOB: the scanout shows rectangle `r` of a blob read as a
 * framebuffer of `width` by `height` pixels of `format`, its planes at
 * `offsets` with their `strides`. */
struct virtio_gpu_set_scanout_blob {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint32_t scanout_id;
    uint32_t resource_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t padding;
    uint32_t strides[4];
    uint32_t offsets[4];
};

struct virtio_gpu_resource_flush {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_transfer_to_host_2d {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint64_t offset; /* bytes into the backing of the rectangle's first pixel */
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

/* Followed by `nr_entries` struct virtio_gpu_mem_entry. */
struct virtio_gpu_resource_attach_backing {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
};

struct virtio_gpu_get_capset_info {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t index, padding;
};

struct virtio_gpu_capset_info {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t id, version, size, padding;
};

struct virtio_gpu_get_capset {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t id, version;
};

struct virtio_gpu_ctx_create {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t nlen, context_init;
    char debug_name[64];
};

struct virtio_gpu_resource_create_3d {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id, target, format, bind;
    uint32_t width, height, depth, array_size;
    uint32_t last_level, nr_samples, flags, padding;
};

struct virtio_gpu_transfer_3d {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t x, y, z, w, h, d;
    uint64_t offset;
    uint32_t resource_id, level, stride, layer_stride;
};

struct virtio_gpu_submit_3d {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t size, padding;
};

/* Followed by `nr_entries` struct virtio_gpu_mem_entry for a blob with
 * guest memory. */
struct virtio_gpu_resource_create_blob {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t nr_entries;
    uint64_t blob_id;
    uint64_t size;
};

struct virtio_gpu_resource_map_blob {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
    uint64_t offset; /* bytes into the host-visible region */
};

struct virtio_gpu_resp_map_info {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t map_info; /* VIRTIO_GPU_MAP_CACHE_* */
    uint32_t padding;
};

/* UNMAP_BLOB and ASSIGN_UUID have RESOURCE_UNREF's layout. */
struct virtio_gpu_resp_resource_uuid {
    struct virtio_gpu_ctrl_hdr hdr;
    uint8_t uuid[16];
};

struct virtio_gpu_cursor_pos {
    uint32_t scanout_id;
    uint32_t x, y;
    uint32_t padding;
};

/* UPDATE_CURSOR and MOVE_CURSOR, on the cursor queue; MOVE reads `pos`
 * alone. */
struct virtio_gpu_update_cursor {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_cursor_pos pos;
    uint32_t resource_id;
    uint32_t hot_x, hot_y;
    uint32_t padding;
};

/* The device-specific configuration. */
#define VIRTIO_GPU_CONFIG_EVENTS_READ  0
#define VIRTIO_GPU_CONFIG_EVENTS_CLEAR 4
#define VIRTIO_GPU_CONFIG_NUM_SCANOUTS 8
#define VIRTIO_GPU_CONFIG_NUM_CAPSETS  12

/* ------------------------------------------------------------------------
 * The driver's ioctls, Linux 6.12's include/uapi/drm/virtgpu_drm.h. Each
 * structure has one layout on both ABIs.
 */

#define DRM_VIRTGPU_MAP                  0x01
#define DRM_VIRTGPU_EXECBUFFER           0x02
#define DRM_VIRTGPU_GETPARAM             0x03
#define DRM_VIRTGPU_RESOURCE_CREATE      0x04
#define DRM_VIRTGPU_RESOURCE_INFO        0x05
#define DRM_VIRTGPU_TRANSFER_FROM_HOST   0x06
#define DRM_VIRTGPU_TRANSFER_TO_HOST     0x07
#define DRM_VIRTGPU_WAIT                 0x08
#define DRM_VIRTGPU_GET_CAPS             0x09
#define DRM_VIRTGPU_RESOURCE_CREATE_BLOB 0x0a
#define DRM_VIRTGPU_CONTEXT_INIT         0x0b
#define DRM_VIRTIO_NUM_IOCTLS            11

struct drm_virtgpu_map {
    uint64_t offset; /* for mmap */
    uint32_t handle;
    uint32_t pad;
};

#define VIRTGPU_EXECBUF_FENCE_FD_IN   1u
#define VIRTGPU_EXECBUF_FENCE_FD_OUT  2u
#define VIRTGPU_EXECBUF_RING_IDX      4u
#define VIRTGPU_EXECBUF_SYNCOBJ_RESET 1u

struct drm_virtgpu_execbuffer_syncobj {
    uint32_t handle, flags;
    uint64_t point;
};

struct drm_virtgpu_execbuffer {
    uint32_t flags;
    uint32_t size;
    uint64_t command;
    uint64_t bo_handles;
    uint32_t num_bo_handles;
    int32_t fence_fd;
    uint32_t ring_idx;
    uint32_t syncobj_stride;
    uint32_t num_in_syncobjs;
    uint32_t num_out_syncobjs;
    uint64_t in_syncobjs;
    uint64_t out_syncobjs;
};

#define VIRTGPU_PARAM_3D_FEATURES          1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX     2
#define VIRTGPU_PARAM_RESOURCE_BLOB        3
#define VIRTGPU_PARAM_HOST_VISIBLE         4
#define VIRTGPU_PARAM_CROSS_DEVICE         5
#define VIRTGPU_PARAM_CONTEXT_INIT         6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME  8

struct drm_virtgpu_getparam {
    uint64_t param;
    uint64_t value; /* a user pointer to an int the answer goes in */
};

struct drm_virtgpu_resource_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t stride;
};

struct drm_virtgpu_resource_info {
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t blob_mem;
};

struct drm_virtgpu_3d_box {
    uint32_t x, y, z;
    uint32_t w, h, d;
};

/* TRANSFER_TO_HOST and TRANSFER_FROM_HOST. */
struct drm_virtgpu_3d_transfer {
    uint32_t bo_handle;
    struct drm_virtgpu_3d_box box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

#define VIRTGPU_WAIT_NOWAIT 1

struct drm_virtgpu_3d_wait {
    uint32_t handle;
    uint32_t flags;
};

struct drm_virtgpu_get_caps {
    uint32_t cap_set_id;
    uint32_t cap_set_ver;
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
};

#define VIRTGPU_EXECBUF_FLAGS \
    (VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT | VIRTGPU_EXECBUF_RING_IDX)

#define VIRTGPU_BLOB_MEM_GUEST             0x0001u
#define VIRTGPU_BLOB_MEM_HOST3D            0x0002u
#define VIRTGPU_BLOB_MEM_HOST3D_GUEST      0x0003u
#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE     0x0001u
#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE    0x0002u
#define VIRTGPU_BLOB_FLAG_USE_CROSS_DEVICE 0x0004u
#define VIRTGPU_BLOB_FLAG_USE_MASK         0x0007u

struct drm_virtgpu_resource_create_blob {
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint64_t size;
    uint32_t pad;
    uint32_t cmd_size;
    uint64_t cmd;
    uint64_t blob_id;
};

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID       0x0001
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS       0x0002
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 0x0003
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME      0x0004

struct drm_virtgpu_context_set_param {
    uint64_t param;
    uint64_t value;
};

/* The type of the bare event, a struct drm_event alone, that a file reads
 * when a fence of a ring in its poll mask signals. */
#define VIRTGPU_EVENT_FENCE_SIGNALED 0x90000000u

struct drm_virtgpu_context_init {
    uint32_t num_params;
    uint32_t pad;
    uint64_t ctx_set_params;
};

#define DRM_IOCTL_VIRTGPU_MAP DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_MAP, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_EXECBUFFER, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GETPARAM, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE, struct drm_virtgpu_resource_create)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_INFO, struct drm_virtgpu_resource_info)
#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_FROM_HOST, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_TO_HOST, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_WAIT \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_WAIT, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GET_CAPS, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB                    \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE_BLOB, \
             struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_CONTEXT_INIT, struct drm_virtgpu_context_init)

/* ------------------------------------------------------------------------
 * The driver's records
 */

/*
 * A command and its answer, in one page the device reads and writes: the
 * request from offset 0, with the memory entries of ATTACH_BACKING after it
 * up to VIRTIO_GPU_RESP_OFF and on in `extra` pages, and the answer at
 * VIRTIO_GPU_RESP_OFF. A command on the control queue carries a fence,
 * which the device's answer signals, with -EIO when it answered an error,
 * but those that Linux sends unfenced and nobody waits for: SET_SCANOUT,
 * SET_SCANOUT_BLOB, RESOURCE_FLUSH and RESOURCE_UNMAP_BLOB.
 *
 * A command is the waiter's while `waited` is set: the waiter reads the
 * answer and frees it. Otherwise the answer puts it on the device's done
 * list, and the reaper (`virtio_gpu_reap`, process context) runs its
 * `complete` and frees it. `next` links it on the pending list, while the
 * queue has no room for it, and then on the done list; `live_next` and
 * `live_prev` on the list of every command not yet freed, which an unplug
 * walks; `fence_next` and `fence_prev`, from its start until its answer, on
 * the list of fences the device has yet to signal, which each answer walks,
 * as Linux's virtio_gpu_fence_event_process walks its `fences`
 * (virtgpu_fence.c:134-174 in 6.12.115). Every list is the device's, under
 * its lock.
 */
#define VIRTIO_GPU_RESP_OFF  2048u
#define VIRTIO_GPU_CMD_EXTRA 64 /* entry pages beyond the command's own */
#define VIRTIO_GPU_CMD_SGS   (VIRTIO_GPU_CMD_EXTRA + 2)
#define VIRTIO_GPU_PAGE_ENTS (PAGE_SIZE / sizeof(struct virtio_gpu_mem_entry))
/* The memory entries that fit in the command's page after a request of
 * `req` bytes, before the answer. */
#define VIRTIO_GPU_INLINE_ENTS(req) \
    ((VIRTIO_GPU_RESP_OFF - (uint32_t)(req)) / (uint32_t)sizeof(struct virtio_gpu_mem_entry))

struct virtio_gpu_device;

#ifdef RACH2_VGPU_PROFILE
/* Command counters under the device lock. Times are monotonic nanoseconds. */
#define VGPU_PROFILE_ROWS 28
struct vgpu_profile_row {
    uint64_t sent, answered, fenced, request, response, transfer;
    uint64_t payload, copy_ns, answer_ns, waits, wait_ns;
};

/* The events `virtio_gpu_events` lists in order of their start, the newest
 * VGPU_EVENTS to end kept: each SET_SCANOUT sent, which marks a displayed
 * frame, each synchronous command wait, each take of a deferred backing,
 * waited or not, and each VIRTGPU_WAIT that slept. VGPU_EVENTS is a power
 * of two, so that a 64-bit count indexes the ring without a division. */
#define VGPU_EVENTS     8192
#define VGPU_EVENT_WAIT 0x10000u /* `type` of a VIRTGPU_WAIT ioctl */
struct vgpu_event {
    int64_t ns;      /* monotonic, at the event's start */
    uint32_t dur_us; /* microseconds it took, 0 for a command sent */
    uint32_t type;   /* the command's type, VGPU_EVENT_WAIT or _SETTLE */
    uint32_t tid;    /* the thread that waited or sent the command */
    uint32_t kib;    /* a backing's size in KiB, else 0 */
};

/* The parts of a VIRTGPU_EXECBUFFER that succeeded, timed in order from
 * its start: the reap, `vgpu_room`, the file's context, the command's
 * allocation, the copy of the commands, the buffers' lookups and
 * submit_copied, the dependencies (the in-fence, the syncobjs and the
 * buffers' fences and backings), the out-fences (reservations, sync file
 * and syncobjs) and the send. */
#define VGPU_EXEC_PARTS 9

/** Add the times between the VGPU_EXEC_PARTS + 1 monotonic `marks` of one
 * VIRTGPU_EXECBUFFER to the device's. Takes vg->lock. */
void vgpu_profile_exec(struct virtio_gpu_device *vg, const int64_t *marks);

/** Record an event of `type` that began at monotonic `start` and ended now,
 * on the current thread, with `kib`; for a command sent, `start` is now.
 * Takes vg->lock; does not sleep. */
void vgpu_profile_event(struct virtio_gpu_device *vg, uint32_t type, int64_t start, uint32_t kib);
#endif

/* A page of a command's payload, one of a run of pages that follow each
 * other in the device's addresses, given back whole: of the DMA pool
 * (`virtio_dma_alloc`), or frames of any memory (`virtio_dma_frames`),
 * which the kernel reaches through `kmap_cpu` at `addr`. */
struct vgpu_dma_page {
    void *page;     /* its kernel address; NULL for frames */
    uint64_t addr;  /* the device's address, a frame's physical address */
    uint32_t pages; /* the run's pages at its first page, given back there; 0 after it */
};

struct virtio_gpu_cmd {
    struct virtio_gpu_cmd *next;
    struct virtio_gpu_cmd *live_next, *live_prev;
    struct virtio_gpu_cmd *fence_next, *fence_prev;
    struct virtio_gpu_device *vg;
    struct virtqueue *vq;
    uint8_t *page; /* the request at 0, the answer at VIRTIO_GPU_RESP_OFF */
    uint64_t addr; /* the page's address as the device reads it */
    void *extra[VIRTIO_GPU_CMD_EXTRA];
    uint64_t extra_addr[VIRTIO_GPU_CMD_EXTRA];
    uint32_t nextra;
    struct virtio_sg sg[VIRTIO_GPU_CMD_SGS];
    struct virtio_sg *segments; /* sg unless a payload needs more slots */
    struct vgpu_dma_page *payload;
    uint32_t npayload;
    uint32_t response_size; /* 0 uses the inline response */
    uint32_t response_len;  /* bytes the device returned */
    uint32_t nin;
    uint32_t nout;           /* segments the device reads, then one it writes */
    struct dma_fence *fence; /* held; NULL on the cursor queue and unfenced */
    uint64_t fence_ctx;      /* the fence's context, 0 for the device's */
    uint32_t ring_idx;       /* with `ring`, the context's ring it goes on */
    int ring;                /* the fence is on a ring of a context */
    uint32_t resp_type;      /* the answer's type, once `done` */
    uint64_t copied;         /* bytes its transfers have the device copy,
                                counted when it is freed answered OK */
#ifdef RACH2_VGPU_PROFILE
    int64_t published_ns;   /* the command went on the virtqueue */
    uint64_t copy_ns;       /* copying the user payload, including faults */
    uint32_t payload_bytes; /* bytes copied from the user's command stream */
    uint32_t event;         /* the events' type of its waits, 0 for its own */
    uint32_t tid;           /* the thread that made it, its sender */
#endif
    int prepared;     /* the fence has its number and one reference */
    int queued;       /* started: its fence is live */
    uint32_t held;    /* DMA pages it counts in the device's `held`,
                         from its start to its free */
    int fence_listed; /* on the device's list of unsignalled fences */
    int done;
    int waited;
    int quiet;             /* published with no notify; a later command's carries it */
    int joined;            /* its stream went ahead in parts (VGS_TF_PARTS): it holds
                              the device's `join_lock` until it is started or freed */
    int emitting;          /* its fence has its number: it holds the device's
                              `emit_lock` until it is started or freed */
    uint64_t stream_user;  /* with `stream_bytes`, the caller's stream that
                              goes in parts at `vgpu_cmd_parts` */
    uint32_t stream_bytes; /* that stream's bytes, 0 for a payload of pages */
    void (*complete)(struct virtio_gpu_cmd *cmd);
    void *arg; /* for `complete` */
    /* A deferred backing ask's object, whose `back_ask` it is, until the
     * object takes it or lets it go; under the device's lock. An answer
     * other than the page list puts the object on the device's `refused`
     * list (`vgpu_backing_refused_run`). */
    struct virtio_gpu_object *back_bo;
};

/*
 * One scanout: its CRTC with a primary and a cursor plane, its encoder and
 * its virtual connector, and the device's last word on it (`info` from
 * GET_DISPLAY_INFO, `edid` from GET_EDID), under the device's
 * `display_lock`. CRTC, connector and output share an index.
 */
struct virtio_gpu_output {
    struct virtio_gpu_device *vg;
    uint32_t index;
    struct drm_plane primary, cursor;
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
    struct virtio_gpu_display_one info;
    uint8_t edid[1024];
    uint32_t edid_len; /* bytes of `edid`, 0 for none */
};

/* Resource ids are the lowest free from 1, as Linux's ida gives them, up to
 * this many. */
#define VIRTIO_GPU_MAX_RESOURCES 65536

/* A capability set the device offers. */
struct vgpu_capset {
    uint32_t id, version, size;
};

/* A capability set as the host gave it for one version, `size` bytes at
 * `data`, which GET_CAPS answers from for the device's life, as Linux's
 * cap_cache does, so that every process sees the set the first one did. */
struct vgpu_caps_cache {
    struct vgpu_caps_cache *next;
    uint32_t id, version, size;
    unsigned char *data; /* follows the record in its allocation */
};

/*
 * A resource attached to a context, on both the context's list and the
 * object's, so that an object's close or free finds its own few records
 * without walking every buffer a context holds. A record lives from
 * CTX_ATTACH_RESOURCE to the DETACH that a file's close of its last handle
 * sends, the object's free, which forgets it since RESOURCE_UNREF detaches
 * the resource from every context, or the context's close, whose
 * CTX_DESTROY drops its attachments on the host. Both lists are under the
 * device's `attach_lock`.
 */
struct vgpu_attachment {
    struct vgpu_attachment *ctx_next;   /* the context's list */
    struct vgpu_attachment **ctx_pprev; /* the link that points here */
    struct vgpu_attachment *bo_next;    /* the object's list */
    struct vgpu_context *ctx;
    struct virtio_gpu_object *bo;
};

/* The most rings CONTEXT_INIT gives a context, and the longest debug
 * name, Linux's. */
#define VGPU_MAX_RINGS      64
#define VGPU_DEBUG_NAME_MAX 64

/*
 * A file's context. CONTEXT_INIT sets `context_init`, the rings and the
 * name before the context is created, which the first use does otherwise
 * with the defaults; `created` is set once CTX_CREATE is sent. Both happen
 * under `lock`, which is held across the CTX_CREATE's allocation, a sleep,
 * so that two threads of one file create the context once, as Linux's
 * `context_lock` serializes them. The links, the id, the attachments,
 * `holds` and `closed` are under the device's `attach_lock`. Ring `i`'s
 * fences are on the fence context `base_fence_ctx + i`.
 */
struct vgpu_context {
    struct vgpu_context *next;
    uint32_t id;
    struct vgpu_attachment *attached;
    int created;
    struct mutex lock;                    /* over `created` and the parameters, `vgpu_context` */
    uint32_t holds;                       /* closes asleep in a DETACH's allocation for it */
    int closed;                           /* the file has closed and the record is off the list;
                                           * the last hold frees it */
    uint32_t context_init;                /* the capability set id, 0 for the default */
    uint32_t num_rings;                   /* 0 when CONTEXT_INIT gave none */
    uint64_t ring_mask;                   /* rings whose fences send the file an event */
    uint64_t base_fence_ctx;              /* 0 when there are no rings */
    int explicit_debug_name;              /* CONTEXT_INIT gave a name, "" too */
    char debug_name[VGPU_DEBUG_NAME_MAX]; /* the name CONTEXT_INIT gave */
};

/*
 * A thread's pass over work that gives a device's memory back, on its
 * stack and on the device's list `passes` meanwhile: the completions of a
 * reap (`vgpu_reap`), the frees left to the worker (`vgpu_frees_run`), or
 * the free of one object (`vgpu_obj_free`), which the first two may make.
 * Another thread that finds the memory full waits for it (`unrefs_awaited`),
 * and the thread itself neither waits for what it alone can finish nor
 * begins the pass again. Under the device's `lock`.
 */
#define VGPU_PASS_REAP  1
#define VGPU_PASS_FREES 2
#define VGPU_PASS_FREE  4
#define VGPU_PASS_ANY   (VGPU_PASS_REAP | VGPU_PASS_FREES | VGPU_PASS_FREE)
struct vgpu_pass {
    struct vgpu_pass *next;
    const struct process *who; /* the thread, NULL before the first */
    int kind;                  /* VGPU_PASS_* */
};

/*
 * A bound device. No part of it needs the big lock: `lock`, a spinlock
 * taken with interrupts off, since a queue's answers come in its interrupt
 * handler, guards every member with no other lock named, the lists of
 * commands and each command's `done`, `waited` and `next`, as Linux's
 * `ctrlq.qlock` and `fence_drv.lock` do. The mutexes, each held across the
 * sleeps of what it guards, are taken in the order
 *
 *     a context's `lock`; `join_lock`; `mode_lock` of the core;
 *     `attach_lock`; `emit_lock`
 *
 * and `display_lock`, `host_visible_lock` and an object's `pages_lock`
 * after any of them, with no other after them. A wait for the device's
 * answers may be made under the first three alone, since a reap takes the
 * others.
 *
 * The queues and the registers are used between `vgpu_enter`, which refuses
 * once the device is dead, and `vgpu_exit`, so that `vgpu_stop` frees them
 * once nobody is left, as Linux's drm_dev_enter and drm_dev_exit keep its
 * queues.
 */
struct virtio_gpu_device {
    struct drm_device drm;
    struct virtio_dev *vdev;
    struct virtqueue *ctrlq, *cursorq;
    const pci_device_t *pci;
    int vga; /* a virtio-vga, which has a VGA's BARs */
    int has_virgl;
    struct vgpu_capset *capsets;
    uint32_t capset_mask;
    struct vgpu_caps_cache *caps_cache;
    struct vgpu_context *contexts;
    /* Over the contexts and every attachment, from the look to the queueing
     * of the command that follows it, so that the CTX_ATTACH_RESOURCEs, the
     * DETACHes and the CTX_DESTROYs reach the queue in the order the lists
     * changed. */
    struct mutex attach_lock;
    uint32_t unrefs;   /* UNREFs sent and not yet answered */
    uint32_t detaches; /* CTX_DETACH_RESOURCEs sent and not yet answered */
    uint32_t moves;    /* objects freed and DETACHes answered; it wraps */
    uint32_t sleepers; /* threads in `vgpu_sleep`, which a free wakes */
    struct vgpu_pass *passes;
    /* DMA pages of the commands started and not yet freed, answered or
     * not, which `vgpu_room` bounds. */
    uint32_t held;
    uint32_t commit_reserved; /* DMA pages promised to commits */
    /* One submission's stream in parts at a time, from its first part to
     * the start of its SUBMIT_3D, so that the device joins the parts of one
     * stream alone (`vgpu_cmd_payload`, VGS_TF_PARTS). */
    struct mutex join_lock;
    /* A fenced command's, from its fence's number to its place on the queue,
     * so that the numbers and the reservations' fences keep the queue's
     * order, as Linux emits a fence under `ctrlq.qlock`
     * (virtio_gpu_queue_ctrl_sgs, virtgpu_vq.c:338-380 in 6.12.115). */
    struct mutex emit_lock;
    /* Of `held`, those of the objects' backing asks not yet taken
     * (`back_ask`), which no reap frees; under `lock`. */
    uint32_t back_held;
    /* Objects whose last reference an answer let go of, which the worker
     * frees (`vgpu_obj_put_answered`), oldest first through `free_next`. */
    struct virtio_gpu_object *frees, *frees_tail;
    /* Objects whose deferred backing ask the device answered with other
     * than its page list, a refusal among them, before anyone took it, or
     * with a page list longer than one answer that a submission left, which
     * the worker takes (`vgpu_backing_refused_run`), through `refused_next`. */
    struct virtio_gpu_object *refused;
    uint32_t users; /* uses of the queues or registers under way (`vgpu_enter`) */
    char reset_path[48];
    char hold_path[48];   /* virtio_gpu_hold's, empty until registered */
    char attach_path[48]; /* virtio_gpu_attachments' */
    /* Open descriptors of virtio_gpu_hold, while which a live device's
     * reaps leave the answers on `done_list` (`vgpu_answers_held`). */
    uint32_t answer_holds;
    int has_edid;
    int has_indirect;
    int has_blob;                         /* VIRTIO_GPU_F_RESOURCE_BLOB */
    int has_context_init;                 /* VIRTIO_GPU_F_CONTEXT_INIT */
    int has_uuid;                         /* VIRTIO_GPU_F_RESOURCE_UUID */
    int has_host_visible;                 /* the region below, or the pages, can be mapped */
    int host_pages;                       /* blobs map from the device's own pages (VGS_TF_PAGES) */
    uint64_t hostmem_addr, hostmem_len;   /* the host-visible region */
    struct virtio_gpu_object *hostmem_bo; /* its pieces in use, by offset */
    struct mutex host_visible_lock;       /* over `hostmem_bo` and each object's `vmap` */
    uint32_t num_scanouts;
    uint32_t num_capsets;
    struct virtio_gpu_output *outputs; /* num_scanouts of them */
    struct mutex display_lock;         /* over what the device says of them */
    uint64_t fence_context;
    uint64_t fence_seq; /* the last fence id given, under emit_lock */
    uint32_t *res_ids;  /* a bit for each resource id in use, id 1 at bit 0 */
    struct spinlock lock;
    struct virtio_gpu_cmd *pending[2], *pending_tail[2]; /* by queue */
    /* By queue: a quiet command went in that no notify has carried yet, so
     * the next command that is not quiet notifies even when it is held. */
    int unkicked[2];
    struct virtio_gpu_cmd *done_list, *done_tail;
    struct virtio_gpu_cmd *live;
    /* The started commands whose fences wait for an answer, oldest first. */
    struct virtio_gpu_cmd *fences, *fences_tail;
    /* Set by the configuration interrupt; the worker, or an open, takes it
     * by an exchange and rereads the displays. */
    volatile unsigned int display_pending;
    volatile int dead; /* lost or unplugged: no more commands */
    int stopped;       /* dead, reset, and every command answered */
    int up;            /* its bind is done: a loss may unplug it */
    /* The unplug of a device found lost where one cannot run
     * (`vgpu_lose`). */
    struct drm_work lost;
    uint32_t errors;   /* answers that were errors */
    uint32_t commands; /* commands sent */
#ifdef RACH2_VGPU_PROFILE
    struct vgpu_profile_row profile[VGPU_PROFILE_ROWS];
    uint64_t notifies, notify_ns;      /* calls and wall time in virtqueue_kick */
    uint64_t execs;                    /* VIRTGPU_EXECBUFFERs that succeeded */
    uint64_t exec_ns[VGPU_EXEC_PARTS]; /* their parts' times, `vgpu_profile_exec` */
    struct vgpu_event *events;         /* VGPU_EVENTS of them, or NULL */
    struct vgpu_event *events_copy;    /* as many, the listing's copy, or NULL */
    struct mutex events_lock;          /* one listing at a time */
    uint64_t events_total;             /* recorded since the last clear */
#endif
};

/*
 * A buffer object of virtio-gpu: the shmem helper's pages and the host's
 * resource made over them. `res_id` is 0 until the host has the resource.
 * `dumb` marks a dumb buffer, whose pixels a scanout copies to the host
 * before each flush.
 */
struct virtio_gpu_object {
    struct drm_gem_shmem_object shmem;
    /* Over the giving and taking of its pages: a stopped device's transport
     * takes back those it gave (`object_strip`), and a fault or an importer
     * beside that finds the old page, which the zap after it takes away,
     * or a new one. Not held across a zap, which waits for regions' locks
     * that a holder of one may want this lock under. */
    struct mutex pages_lock;
    uint32_t res_id;
    uint32_t format; /* VIRTIO_GPU_FORMAT_* */
    uint32_t width, height;
    struct vgpu_attachment *attached;    /* the contexts it is attached to */
    struct virtio_gpu_object *free_next; /* on the device's `frees` */
    int dumb;
    /* A blob: its VIRTGPU_BLOB_MEM_*, 0 for a resource that is none, and
     * its VIRTGPU_BLOB_FLAG_*. A blob of host memory alone, HOST3D, has no
     * pages of its own and is reached, when mappable, through the piece of
     * the host-visible region at `hv_offset` that MAP_BLOB placed it in,
     * with the cache type `map_info`; `hv_next` links the device's pieces
     * in order of offset. `vmap` is the kernel's window onto the piece. */
    uint32_t blob_mem;
    uint32_t blob_flags;
    int host_visible; /* has its piece of the region */
    int map_ok;       /* MAP_BLOB answered with its cache type */
    int vm_pages;     /* its pages are the VM's backing (`vgpu_backing_pages`) */
    uint32_t map_info;
    uint64_t hv_offset;
    struct virtio_gpu_object *hv_next;
    /* On a device that maps blobs from its own pages, the frames MAP_BLOB's
     * page lists named, held by the transport, which takes them back first
     * when the device's memory changes or its VM ends; on one that also
     * backs resources with them, the frames of the backing too, which the
     * object's pages hold as well (`vgpu_backing_pages`). Published and
     * dropped under the device's `lock`, as `map_ok` is with it; `revoked`
     * is set once the transport has taken the frames back. */
    struct virtio_map *pages_map;
    int revoked;
    /* The zap of every program's mapping of the blob, or for a backing the
     * device's unplug, queued as a driver's work when the transport takes
     * `pages_map`'s frames back, since the change notice that takes them
     * must not sleep; the map holds the frames until it is freed. */
    struct drm_work revoke_zap;
    uintptr_t vmap;
    int uuid_ok; /* ASSIGN_UUID answered with `uuid` */
    uint8_t uuid[16];
    /* A backing of the device's pages asked for at the create and not yet
     * taken (`vgpu_backing_settle`): its first VGS_CMD_BACKING, started for
     * a waiter, whose answer is the object's to read; NULL once taken or
     * for none. `back_taking` marks a take under way, which another taker
     * waits for; `back_err` is the error of a take that failed other than
     * by refusal, which every later take returns, since the device may hold
     * a backing the object cannot reach. All three under the device's
     * `lock`. */
    struct virtio_gpu_cmd *back_ask;
    int back_taking;
    int32_t back_err;
    /* On the device's `refused` list, through `refused_next`; under the
     * device's `lock`. */
    int refused_listed;
    struct virtio_gpu_object *refused_next;
};

/**
 * The driver record and buffer record of core objects, or NULL for a
 * foreign buffer.
 */
struct virtio_gpu_device *vgpu_device(struct drm_device *dev);
struct virtio_gpu_object *vgpu_bo(struct drm_gem_object *obj);
/** Allocate a control or cursor command, or NULL; process context. */
struct virtio_gpu_cmd *vgpu_cmd_new(struct virtio_gpu_device *vg, struct virtqueue *vq,
                                    uint32_t type, uint32_t bytes);
/** As vgpu_cmd_new, waiting while the DMA pool is empty and started commands
 * hold pages; never under the mode lock. */
struct virtio_gpu_cmd *vgpu_cmd_new_wait(struct virtio_gpu_device *vg, struct virtqueue *vq,
                                         uint32_t type, uint32_t bytes);
/** Pages of the DMA pool, waiting as vgpu_cmd_new_wait does, or NULL. */
void *vgpu_dma_alloc_wait(struct virtio_gpu_device *vg, uint32_t bytes, uint64_t *addr);
/** Frames of any memory, as virtio_dma_frames gives them, waiting as
 * vgpu_cmd_new_wait does: 0, -ENOMEM, or -ENODEV for a transport without
 * them or a device that died. */
int32_t vgpu_dma_frames_wait(struct virtio_gpu_device *vg, uint32_t pages, uint64_t *addr);
/** Free an unsubmitted or completed command and its DMA pages. */
void vgpu_cmd_free(struct virtio_gpu_cmd *cmd);
/** Send a new control command without a fence, as Linux sends a command it
 * gives no fence; a wait for it sleeps on the device's answers alone. */
void vgpu_cmd_unfence(struct virtio_gpu_cmd *cmd);
/** Number and initialize a command's fence once, before exporting it; the
 * command then holds the device's `emit_lock` until it is started or freed,
 * so its sender waits for nothing between, and sends no other. */
void vgpu_cmd_prepare(struct virtio_gpu_cmd *cmd);
/** Begin a use of the queues or registers of `vg`, which lasts until
 * `vgpu_exit` and does not sleep: 1, or 0 for a dead device, which has
 * none. Any context. */
int vgpu_enter(struct virtio_gpu_device *vg);
void vgpu_exit(struct virtio_gpu_device *vg);
/** Whether the chain of `cmd`'s segments fits its queue
 * (`virtqueue_chain_fits`): 1 or 0, or -ENODEV for a dead device. */
int vgpu_chain_fits(struct virtio_gpu_cmd *cmd);
/** The `max_chain` and `max_bytes` of `cmd`'s queue: 0, or -ENODEV for a
 * dead device. */
int32_t vgpu_queue_bounds(struct virtio_gpu_cmd *cmd, uint32_t *chain, uint32_t *bytes);
/**
 * Send without waiting; complete owns arg until the process-context reaper
 * calls it.
 */
void vgpu_cmd_send(struct virtio_gpu_cmd *cmd, void (*complete)(struct virtio_gpu_cmd *),
                   void *arg);
/** As vgpu_cmd_send, without notifying the device, as vgpu_cmd_queue: for a
 * reap's frees, whose reap notifies once at its end (`vgpu_kick`), and for
 * a sender that holds `attach_lock`, which calls `vgpu_kick` once it has
 * let it go. */
void vgpu_cmd_send_quiet(struct virtio_gpu_cmd *cmd, void (*complete)(struct virtio_gpu_cmd *),
                         void *arg);
/** Start `cmd`, unwaited and with no completion, without notifying the
 * device, as Linux's virtio_gpu_queue_ctrl_sgs before its
 * virtio_gpu_notify: the next command sent on its queue, which the caller
 * makes sure of, notifies for both, even when a full queue holds it, so
 * that the device takes them in one exit. */
void vgpu_cmd_queue(struct virtio_gpu_cmd *cmd);

/** Send, wait, copy an inline response and free the command; 0 or -errno. */
int32_t vgpu_cmd_send_wait(struct virtio_gpu_cmd *cmd, void *out, uint32_t bytes);
/**
 * As vgpu_cmd_send_wait for RESOURCE_MAP_BLOB, whose answer a device may
 * take long to give, as when it pins the blob's pages: the wait has no
 * bound, as Linux's virtio_gpu_vram_mmap, and ends with the answer, the
 * device's death, or SIGKILL, which returns -EINTR and leaves the command,
 * response pages and all, to the reaper, as -ETIMEDOUT does. With `got`, a
 * shorter answer is taken as it is, its length in `*got`.
 */
int32_t vgpu_cmd_send_wait_map(struct virtio_gpu_cmd *cmd, void *out, uint32_t bytes,
                               uint32_t *got);
/** Start `cmd` for a waiter, who takes its answer with vgpu_cmd_take_map,
 * or hands it to the reaper with vgpu_cmd_give_up; the reaper leaves it
 * alone until then. */
void vgpu_cmd_send_waited(struct virtio_gpu_cmd *cmd);
/**
 * Take the answer to `cmd`, started with vgpu_cmd_send_waited, as
 * vgpu_cmd_send_wait_map does, but at SIGKILL before the answer return
 * -EINTR with the command still the caller's, to take or give up later.
 * May sleep.
 */
int32_t vgpu_cmd_take_map(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len, uint32_t *got);
/** Have the profiling build record the waits for `cmd` in the events as
 * `event` in place of its type; nothing in another build. */
void vgpu_cmd_event(struct virtio_gpu_cmd *cmd, uint32_t event);
/** Let go of `cmd`, started with vgpu_cmd_send_waited and not taken: freed
 * now when answered, else by the reaper once it is. Never sleeps. */
void vgpu_cmd_give_up(struct virtio_gpu_cmd *cmd);
/*
 * Give `cmd` a payload of `bytes`: the user's command stream at `user`, or
 * pages for the device's answer when `response` is nonzero. 0 or -errno.
 * The payload's pages reach the device with the command, but for a stream
 * the device joins from parts (VGS_TF_PARTS), which only notes the stream
 * in `stream_user` and `stream_bytes` for `vgpu_cmd_parts`. Process
 * context; may sleep. */
int32_t vgpu_cmd_payload(struct virtio_gpu_cmd *cmd, uint64_t user, uint32_t bytes, int response);
/*
 * Send the parts of the stream `vgpu_cmd_payload` noted for `cmd`, if any,
 * right before `cmd` is sent: from here `cmd` holds the device's
 * `join_lock` until it is started or freed, so its sender calls this after
 * every wait for another submission's fence. 0 or -errno, as
 * `vgpu_cmd_payload` gives them, and EINTR at SIGKILL. Process context;
 * may sleep. */
int32_t vgpu_cmd_parts(struct virtio_gpu_cmd *cmd);
/** Copy `bytes` of a completed response after its header to `to`; 0 or
 * -EIO when the response is shorter. */
int32_t vgpu_caps_copy(struct virtio_gpu_cmd *cmd, unsigned char *to, uint32_t bytes);
/** Free the device's cached capability sets. */
void vgpu_caps_cache_free(struct virtio_gpu_device *vg);
/** Fill an ATTACH_BACKING or CREATE_BLOB request of `req` bytes with the
 * memory entries of `bo`'s pages; *n gets their count. 0 or -errno. */
int32_t vgpu_backing_entries(struct virtio_gpu_cmd *cmd, struct virtio_gpu_object *bo, uint32_t *n);
/** Make `bo` an object of `vg` of `size` bytes, a whole number of pages:
 * of shmem pages, or of host memory alone with `host`, one reference. */
void vgpu_obj_init(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, uint64_t size,
                   int host);
/** Free `bo`'s frames, giving the transport's memory back first. */
void vgpu_obj_pages_free(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo);
/** The lowest free resource id, now taken, or 0; and its return. */
uint32_t vgpu_res_id_get(struct virtio_gpu_device *vg);
void vgpu_res_id_put(struct virtio_gpu_device *vg, uint32_t id);
/** The `free` of every object of the driver: its UNMAP_BLOB and
 * RESOURCE_UNREF, and its storage once the host has answered. */
void vgpu_obj_free(struct drm_gem_object *obj);
/** What a blob holds beyond an object: its piece of host-visible memory
 * and the kernel's window onto it, given back. */
void vgpu_blob_release(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo);
/** Let go of the frames of a blob mapped from the device's pages, after
 * taking every program's mapping of them away when `zap` says so; nothing
 * for another. The free passes 0, since a mapping holds a reference to the
 * object and none can be left once it is freed, as on Linux, whose GEM
 * free unmaps nothing (drm_gem.c drm_gem_vm_open, virtgpu_vram.c:6-25).
 * The map comes off the object before the zap, which may sleep, so that no
 * fault maps from it meanwhile and no other drop frees it twice; with `zap`
 * set the caller holds a reference to `bo`, which the sleep could free. It
 * waits for a revoke's work that runs on `bo`, so its caller holds no lock
 * that work takes. */
void vgpu_blob_pages_drop(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, int zap);
/* The most bytes of the answer to an ask for a page list, MAP_BLOB or
 * VGS_CMD_BACKING, in response pages: fifteen pages and the request fit the
 * shared region's chain of 16 descriptors (VGS_CHAIN_MAX) even when the
 * pages are not one block. So an ask holds at most VGPU_ASK_HELD DMA pages,
 * its command's own page and these. */
#define VGPU_MAP_ANSWER (15u * PAGE_SIZE)
#define VGPU_ASK_HELD   (1u + VGPU_MAP_ANSWER / PAGE_SIZE)
/** Back a resource just made with the device's own pages (VGS_TF_BACKING),
 * which become the object's; with `ask`, from the first ask that
 * vgpu_backing_ask started, taken first and set to NULL once taken, its
 * wait recorded as `event` (`vgpu_cmd_event`). 0, -EREMOTEIO when the
 * device refused, -EINTR at SIGKILL with `*ask` still the caller's, or
 * another error after which the object must be freed or kept from use.
 * May sleep. */
int32_t vgpu_backing_pages(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                           struct virtio_gpu_cmd **ask, uint32_t event);
/** Whether `ask`, a VGS_CMD_BACKING of `bo` answered with its page list,
 * lists every page of the object, so that its take sends no further ask;
 * a list that breaks the transport's rules counts, since its take fails at
 * once. Reads the answer in place, under the device's lock, which keeps
 * the ask from a taker. */
int vgpu_backing_whole(const struct virtio_gpu_object *bo, const struct virtio_gpu_cmd *ask);
/** Start the first VGS_CMD_BACKING of `bo`'s resource, just made, without
 * waiting, in `*ask`, whose answer vgpu_backing_pages takes; the ask holds
 * at most VGPU_ASK_HELD DMA pages. 0, or -ENOMEM. May sleep. */
int32_t vgpu_backing_ask(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                         struct virtio_gpu_cmd **ask);
/* Where a deferred backing is taken (`vgpu_backing_settle`), which the
 * profiling build's events record as VGPU_EVENT_SETTLE plus the place. */
#define VGPU_EVENT_SETTLE    0x20000u
#define VGPU_SETTLE_SUBMIT   1 /* an EXECBUFFER whose buffers name it */
#define VGPU_SETTLE_TRANSFER 2 /* TRANSFER_TO_HOST or TRANSFER_FROM_HOST */
#define VGPU_SETTLE_MAP      3 /* VIRTGPU_MAP, or an mmap of the object */
#define VGPU_SETTLE_EXPORT   4 /* a PRIME export */
#define VGPU_SETTLE_WORKER   5 /* the worker, after an answer not taken (`refused`) */
/**
 * Take `bo`'s deferred backing, if it has one not yet taken (`back_ask`),
 * before the first access to its pages or the first command after the
 * create that names it: the device's pages made the object's, or on a
 * refusal an ATTACH_BACKING of the transport's pages queued, so that every
 * later command finds the resource backed. One taker at a time; another
 * waits for it. `site` says where, VGPU_SETTLE_*. 0; -EINTR at SIGKILL
 * before the answer, the backing still to take; or the error of a take
 * that failed, which every later call returns and which keeps the object
 * from use. May sleep.
 */
int32_t vgpu_backing_settle(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                            uint32_t site);
/**
 * As vgpu_backing_settle, for a command that names `bo` and is queued after
 * its ask, which the device serves first: take the deferred backing only
 * when its answer has come, no other take is under way and the answer is
 * a page list whole in itself (`vgpu_backing_whole`), whose take sends no
 * further ask and waits for nothing, and otherwise leave it and return 0,
 * as Linux's execbuffer waits on no ATTACH_BACKING. A longer page list
 * goes to the worker (`vgpu_backing_refused_run`), and so does every other
 * answer, a refusal among them, whose heap ATTACH_BACKING may wait for
 * memory; that attach follows the commands queued meanwhile, which find
 * the resource without a backing, as a host's failed attach leaves it on
 * Linux. May sleep.
 */
int32_t vgpu_backing_settle_answered(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                                     uint32_t site);
/** Take, from the worker, the deferred backing of each object on the
 * device's `refused` list. Process context, may sleep. */
void vgpu_backing_refused_run(struct virtio_gpu_device *vg);
/** Queue the UNMAP_BLOB of a blob placed in host-visible memory; 0, or
 * -ENOMEM. */
int32_t vgpu_blob_unmap(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo);
/** Find the host-visible region at bind, when blobs were negotiated. */
void vgpu_hostmem_init(struct virtio_gpu_device *vg);
/** The object functions of a blob of host memory alone. */
extern const struct drm_gem_object_funcs vgpu_host_funcs;
/** Free completed commands; process context. */
void vgpu_reap(struct virtio_gpu_device *vg);
/** Drop a reference a command held until its answer, from the command's
 * completion; the last goes to the worker, which frees the object. */
void vgpu_obj_put_answered(struct drm_gem_object *obj);
/** Free the objects the worker has been given (`vgpu_obj_put_answered`),
 * stopping once `until` passes, or with `killable` at SIGKILL, while the
 * device has no room; process context, may sleep. */
void vgpu_frees_run(struct virtio_gpu_device *vg, int64_t until, int killable);
/** Notify the device of the commands queued on its control queue without a
 * notify (`vgpu_cmd_queue`), if any; on a dead device, free those that were
 * sent to it, which nothing else would. Process context, without
 * `attach_lock` or `emit_lock`. */
void vgpu_kick(struct virtio_gpu_device *vg);
/** Whether the caller may sleep for the device's answers: a process with
 * interrupts on, outside a reap, on a device still alive. */
int vgpu_may_wait(struct virtio_gpu_device *vg);
/** Wait, in a caller that may sleep, while the commands started and not yet
 * freed hold VGPU_HELD_MAX DMA pages or more; nothing in one that may not.
 * With `killable`, for an ioctl, SIGKILL ends the wait with -EINTR; a free
 * or a close passes 0. 0 or -EINTR. Process context. */
int32_t vgpu_room(struct virtio_gpu_device *vg, int killable);
/** Reset the device for good and answer every command it has with none, its
 * fence failing with -ENODEV; a call beside another returns once the other
 * is done. Takes the big lock for the transport's teardown alone. Process
 * context, may sleep. */
void vgpu_stop(struct virtio_gpu_device *vg);
/** The device was found lost where an unplug cannot run, in a completion or
 * a free: stop it now and unplug it in a driver's work. Process context,
 * may sleep. */
void vgpu_lose(struct virtio_gpu_device *vg);
/** Unplug `vg`, stopped, from a driver's work, unless its bind is still
 * under way, which then finds it dead and unplugs it. */
void vgpu_lost_unplug(struct virtio_gpu_device *vg);
/**
 * Create a buffer and 2D or 3D resource, with `fenced` its attach's fence
 * in its reservation; caller owns one reference, NULL sets err.
 */
struct virtio_gpu_object *vgpu_obj_create(struct virtio_gpu_device *vg, uint64_t size,
                                          const struct drm_virtgpu_resource_create *params,
                                          int virgl, int fenced, int32_t *err);
/** Read capability descriptions after DRIVER_OK; 0 or -errno. */
int32_t vgpu_capsets_read(struct virtio_gpu_device *vg);
/** Create a file's context lazily; 0 or -errno, may sleep. */
int32_t vgpu_context_ensure(struct virtio_gpu_device *vg, struct drm_file *file);
/** Send `ctx`'s CTX_CREATE unless it is created; `ctx->lock` held. 0,
 * -ENOMEM, or -ENODEV for a device that died; may sleep. */
int32_t vgpu_context_create(struct virtio_gpu_device *vg, struct vgpu_context *ctx);
/** Allocate and release a file's context record. */
int32_t vgpu_context_open(struct virtio_gpu_device *vg, struct drm_file *file);
void vgpu_context_close(struct drm_device *dev, struct drm_file *file);
/**
 * Attach a resource to the file's context; ordered before its next
 * submission.
 */
int32_t vgpu_context_attach(struct virtio_gpu_device *vg, struct drm_file *file,
                            struct virtio_gpu_object *bo);
/** The objects' `open` hook: attach the resource to the context of a file
 * that has just got a handle to it. */
int32_t vgpu_obj_open(struct drm_gem_object *obj, struct drm_file *file);
/** The objects' `close` hook: detach the resource from the context of a
 * file that lets go of its last handle to it. */
void vgpu_obj_close(struct drm_gem_object *obj, struct drm_file *file);
/** Forget every context's attachment of `bo`, sending nothing: before its
 * UNREF, which detaches it on the host. Takes `attach_lock`. */
void vgpu_resource_forget(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo);
/** Forget every attachment, after a reset, which leaves the host none; none
 * is made on a dead device after it. Takes `attach_lock`. */
void vgpu_attachments_forget(struct virtio_gpu_device *vg);
/** The driver's 3D, fence and blob ioctl handlers; core copies arguments. */
int32_t vgpu_execbuffer_ioctl(struct drm_device *, void *, struct drm_file *);
int32_t vgpu_get_caps_ioctl(struct drm_device *, void *, struct drm_file *);
int32_t vgpu_transfer_3d_ioctl(struct drm_device *, void *, struct drm_file *, int);
int32_t vgpu_wait_ioctl(struct drm_device *, void *, struct drm_file *);
int32_t vgpu_blob_ioctl(struct drm_device *, void *, struct drm_file *);
int32_t vgpu_context_init_ioctl(struct drm_device *, void *, struct drm_file *);
/** The bytes of a box of `w` by `h` by `d` texels of virgl format `format`,
 * by whole blocks of the format, or 0 for a format with no size here. */
uint64_t vgpu_box_bytes(uint32_t format, uint32_t w, uint32_t h, uint32_t d);
/** Add `bytes` that an answered transfer had the device copy to
 * virtio_gpu_copied_bytes. Any context. */
void vgpu_count_copied(uint64_t bytes);
/** The bytes the devices' transfers have copied since boot, both ways. */
uint64_t virtio_gpu_copied_bytes(void);
/** Add `delta`, 1 or -1, to virtio_gpu_objects. Any context. */
void vgpu_count_objects(int delta);
/** The devices' objects made and not yet released: those alive and those
 * whose UNREF the host has not yet answered. */
uint64_t virtio_gpu_objects(void);
/** Raise virtio_gpu_held_most to `held`, a device's `held` after a command
 * started, when it is more. Any context. */
void vgpu_count_held(uint32_t held);
/** The most DMA pages the started commands of one device have held at once
 * since boot, which `vgpu_room` bounds for the senders that wait. */
uint32_t virtio_gpu_held_most(void);
/**
 * Wait for the leaves of a dependency on any fence context but `context`,
 * the waiter's own, whose order the queue keeps; 0 or -errno,
 * interruptible, process context.
 */
int32_t vgpu_wait_dependency(struct virtio_gpu_device *vg, struct dma_fence *fence,
                             uint64_t context);
/** Register or remove the device's debugfs files: the reset trigger, the
 * answers' hold and the list of attachments; registration returns 0 or
 * -errno. */
int32_t vgpu_reset_register(struct virtio_gpu_device *vg);
void vgpu_reset_remove(struct virtio_gpu_device *vg);

#endif /* _VIRTIO_GPU_H_ */
