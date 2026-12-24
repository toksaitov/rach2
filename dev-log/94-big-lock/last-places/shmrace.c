/*
 * shmrace.c: forced races of virtio-gpu's shared-memory transport, as a
 * guest's init that is itself the device at the other end of the region
 * (vgpushm.h): it attaches the region and has it detached again, answers the
 * driver's commands, and tells it of display events and of failures, while a third
 * thread reads the transport's report and a fourth resets the card.
 * `only=polls` gives no doorbells, `only=bells` four.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#define VGS_IMPLEMENTATION
#include "rach2/sys/virtio/vgpushm.h"

#define NODE   "/dev/vgpu-shm"
#define REGION (16u << 20)
#define DRI    "/sys/kernel/debug/dri"

static volatile uint8_t *region;
static int memfd, bell[4];
static volatile int ringing, stop, live, fresh, broken;
static struct { uint32_t epoch, served; uint16_t used[2], avail[2]; struct vgs_driver drv; struct vgs_device dev; } m;

static void offer_store(void)
{
    volatile struct vgs_device *v = VGS_DEVICE(region);
    volatile uint8_t *dst = (volatile uint8_t *)v;
    uint32_t i;
    v->state = VGS_DEV_NONE;
    VGS_MB();
    for (i = 0; i < sizeof(m.dev); i++) if (i < 4 || i >= 8) dst[i] = ((const uint8_t *)&m.dev)[i];
    VGS_MB();
    v->state = m.dev.state;
    VGS_MB();
}
static void offer(uint32_t epoch)
{
    memset(&m.dev, 0, sizeof(m.dev));
    memset(m.used, 0, sizeof(m.used));
    memset(m.avail, 0, sizeof(m.avail));
    m.epoch = m.dev.epoch = epoch;
    m.dev.state = VGS_DEV_READY;
    m.dev.peer = 1;
    m.dev.transport_features = VGS_TF_DOORBELL;
    m.dev.features = VGS_F_VERSION_1 | 1u; /* virgl, for the reset file */
    m.dev.limits.max_resources = 512; m.dev.limits.max_contexts = 64;
    m.dev.limits.max_backing = REGION; m.dev.limits.max_entries = 1024;
    m.dev.limits.max_chain = VGS_CHAIN_MAX; m.dev.limits.max_cmd = 1u << 20;
    m.dev.limits.max_queue = 256;
    m.dev.num_scanouts = 1;
    offer_store();
}
/* Answer each command of queue `n`: one display of 640 by 480 for
 * GET_DISPLAY_INFO, and no data for the others. */
static void answer(int n)
{
    const struct vgs_queue *q = &m.drv.queue[n];
    struct vgs_layout l;
    struct vgs_chain c;
    uint32_t in[6], out[102], head, len, some = 0;
    uint16_t idx;
    if (!q->size || vgs_snap_layout(region, &l) != VGS_OK || vgs_avail_read(region, q, m.avail[n], &idx)) return;
    while (m.avail[n] != idx) {
        head = vgs_avail_head(region, q, m.avail[n]++);
        if (vgs_chain_read(region, &l, q, &m.dev.limits, head, &c) != VGS_OK) continue;
        memcpy(in, (const void *)(region + c.seg[0].addr), sizeof(in));
        memset(out, 0, sizeof(out));
        out[0] = in[0] == 0x100 ? 0x1101 : 0x1100;
        memcpy(out + 1, in + 1, 20);
        out[8] = 640; out[9] = 480; out[10] = 1;
        len = in[0] == 0x100 ? sizeof(out) : 24;
        if (c.nread < c.n) {
            if (len > c.seg[c.nread].len) len = c.seg[c.nread].len;
            memcpy((void *)(region + c.seg[c.nread].addr), out, len);
        } else len = 0;
        vgs_used_push(region, q, &m.used[n], head, len);
        m.served++; some = 1;
    }
    if (some && ringing) { uint64_t one = 1; write(bell[VGS_VEC_QUEUE], &one, 8); }
}
/* One look at the driver's block; each 512th look at a running driver says
 * that the displays changed, and `broken` that the device needs a reset. */
static void look(unsigned long turn)
{
    struct vgs_layout l;
    int err;
    if (vgs_snap_driver(region, &m.drv) != VGS_OK || m.drv.epoch == 0) return;
    if (m.drv.epoch != m.epoch) { if (m.drv.state == VGS_DRV_RESET) offer(m.drv.epoch); return; }
    if (m.dev.state == VGS_DEV_READY && m.drv.state == VGS_DRV_OK) {
        if (vgs_snap_layout(region, &l) != VGS_OK) return;
        err = vgs_check_accept(&l, &m.drv, &m.dev);
        m.dev.error = err;
        m.dev.state = err == VGS_OK ? VGS_DEV_RUNNING : VGS_DEV_FAILED;
        offer_store();
        if (err != VGS_OK) bad("the driver's setup", err, m.epoch);
    } else if (m.dev.state == VGS_DEV_RUNNING) {
        answer(0); answer(1);
        if (broken) { broken = 0; m.dev.state = VGS_DEV_NEEDS_RESET; offer_store(); }
        else if (turn % 512 == 511) { m.dev.events_seq++; VGS_DEVICE(region)->events_seq = m.dev.events_seq; VGS_MB(); }
    }
}
static int attach(int fd)
{
    struct vgs_attach a;
    int i;
    memset(&a, 0, sizeof(a));
    a.memfd = memfd;
    for (i = 0; i < 2; i++) {
        a.bell_in[i] = ringing ? bell[i] : -1;
        a.bell_out[i] = ringing ? bell[2 + i] : -1;
    }
    return ioctl(fd, VGS_IOC_ATTACH, &a) == 0 ? 0 : errno;
}
static int info(int fd, struct vgs_info *v) { return ioctl(fd, VGS_IOC_INFO, v) == 0 ? 0 : errno; }
/* Write to the reset file of the card, whichever number it has. */
static int reset(void)
{
    char path[80];
    int i, n = 0;
    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), DRI "/%d/virtio_gpu_reset", i);
        n += put(path, "1") == 1;
    }
    return n;
}
static void attacher(void)
{
    struct vgs_info v;
    struct vgs_driver d;
    uint32_t how, epoch;
    int i, k, fd = open(NODE, O_RDWR | O_CLOEXEC), rc;
    long bound = 0;
    for (i = 0; i < rounds; i++) {
        epoch = VGS_DRIVER(region)->epoch;
        broken = 0;
        fresh = 1; /* each attach counts its epochs from 1 */
        while (fresh) sched_yield();
        if ((rc = attach(fd)) != 0) { bad("attach", rc, i); break; }
        live = 1;
        for (k = 0; k < 2000; k++) { if (info(fd, &v) == 0 && v.bound) break; usleep(500); }
        bound += v.bound;
        if (!v.bound) bad("no bind", v.epoch, v.dev_state);
        broken = i % 4 == 3;
        usleep(1000 * (i % 13));
        live = 0;
        how = i & 1;
        if (i % 3 == 2) { close(fd); fd = open(NODE, O_RDWR | O_CLOEXEC); }
        else {
            if (ioctl(fd, VGS_IOC_DETACH, &how) != 0) bad("detach", errno, i);
            if (ioctl(fd, VGS_IOC_DETACH, &how) == 0 || errno != ENXIO) bad("a second detach", errno, i);
        }
        if (info(fd, &v) != 0 || v.attached) bad("attached after a detach", v.attached, i);
        if (vgs_snap_driver(region, &d) != VGS_OK || d.state != VGS_DRV_GONE) bad("the driver's last word", d.state, i);
        (void)epoch;
    }
    sh->at[1] = bound;
    stop = 1;
}
static void thread(int me)
{
    struct vgs_info v;
    unsigned long turn = 0;
    int fd = open(NODE, O_RDWR | O_CLOEXEC);
    uint32_t how = 0;
    pin(me);
    if (fd < 0) bad("open", errno, me);
    if (me == 0) attacher();
    while (!stop) {
        turn++;
        if (me == 1) { if (fresh) { m.epoch = 0; fresh = 0; } look(turn); if (turn % 64 == 0) sched_yield(); continue; }
        if (me == 2) {
            memset(&v, 0, sizeof(v));
            if (info(fd, &v) != 0 || v.attached > 1 || v.heap_used > v.heap_pages) bad("a report", v.attached, v.heap_used);
            if (v.attached && v.drv_state == VGS_DRV_RESET && v.dev_state == VGS_DEV_RUNNING) bad("a torn report", v.epoch, v.dev_state);
            if (turn % 16 == 0 && (ioctl(fd, VGS_IOC_DETACH, &how) == 0 || errno != ENXIO)) bad("another's detach", errno, 0);
            continue;
        }
        if (live) sh->at[2] += reset();
        usleep(3000);
    }
    close(fd);
}
static void run(void)
{
    int i;
    alarm(60);
    memfd = memfd_create("region", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (memfd < 0 || ftruncate(memfd, REGION) != 0 || fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) bad("memfd", errno, 0);
    region = mmap(NULL, REGION, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    for (i = 0; i < 4; i++) bell[i] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    crew(thread);
    printf("shmrace: %ld of %d attaches bound, %ld resets, %u commands\n", sh->at[1], rounds, sh->at[2], m.served);
    fflush(stdout);
    if (!sh->at[1] || !sh->at[2] || !m.served) bad("nothing met", sh->at[1], sh->at[2]);
}
static void polls_child(void) { ringing = 0; run(); }
static void bells_child(void) { ringing = 1; run(); }
static void prepare(void)
{
    sh->at[1] = sh->at[2] = 0;
    if (access(DRI, F_OK) != 0 && mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL) != 0) bad("debugfs", errno, 0);
}
static void polls(void) { prepare(); apart(polls_child, 0); }
static void bells(void) { prepare(); apart(bells_child, 0); }

static const struct row rows[] = {{"polls", polls}, {"bells", bells}};
int main(void) { return crew_main("shmrace", rows, sizeof(rows) / sizeof(rows[0])); }
