/*
 * Test the V4L2 core through vtest, the kernel's test camera, which a boot
 * with rach2.vtest=1 has: its capabilities, formats and controls, 120
 * frames with no gap, a buffer exported as a DMA-BUF and imported by a DRM
 * card, STREAMOFF with buffers queued, close while streaming, and an unplug
 * while one buffer is mapped and another exported. Runs as root, which
 * opens the node and writes vtest's `connected`.
 */
#include "probe.h"
#include "probe_report.h"
#include "../rach2/sys/drm/uapi.h"
#include "../rach2/sys/media/videodev2.h"

#define EINVAL 22
#define EBUSY  16
#define ENODEV 19
#define ENOENT 2
#define EAGAIN 11

#define PROT_RW    3
#define MAP_SHARED 1
#define O_RDWR     2
#define O_NONBLOCK 04000
#define O_CLOEXEC  02000000

#define POLLIN_  0x001
#define POLLERR_ 0x008
#define POLLHUP_ 0x010

#define WIDTH   640u
#define HEIGHT  480u
#define SIZE    (WIDTH * 2u * HEIGHT)
#define BUFS    8u
#define FRAMES  120u
#define SEQBITS 32u

#define CONNECTED "/sys/devices/platform/vtest.0/connected"

static int fds[16], nfds;
static long maps[24];
static unsigned nmaps;
static char node[24], node_dir[64];
static int minor = -1;

/** Unmap and close everything the probe made. */
static void cleanup(void)
{
    while (nmaps) {
        syscall2(SYS_MUNMAP, maps[--nmaps], SIZE);
    }
    while (nfds) {
        syscall1(SYS_CLOSE, fds[--nfds]);
    }
}

/** Report a failed check, release everything and exit 1. */
static void check(int condition, const char *detail)
{
    if (condition) {
        return;
    }
    report_stop(detail);
    probe_line("V4L2PROBE FAIL: ", detail, 0);
    cleanup();
    syscall1(SYS_EXIT, 1);
    for (;;) {
    }
}

/** Keep `fd` for cleanup. */
static int keep(long fd, const char *what)
{
    check(fd >= 0 && nfds < 16, what);
    fds[nfds++] = (int)fd;
    return (int)fd;
}

/** Close a kept descriptor now. */
static void drop(int fd)
{
    int i;

    for (i = 0; i < nfds; i++) {
        if (fds[i] == fd) {
            fds[i] = fds[--nfds];
            break;
        }
    }
    syscall1(SYS_CLOSE, fd);
}

/** Map `len` bytes of `fd` at `off`, shared, kept for cleanup. */
static unsigned char *map(int fd, long off, const char *what)
{
    long at = probe_mmap(0, SIZE, PROT_RW, MAP_SHARED, fd, off);

    check(!sys_failed(at) && nmaps < 24, what);
    maps[nmaps++] = at;
    return (unsigned char *)at;
}

/** Unmap a kept mapping now. */
static void unmap(unsigned char *p)
{
    unsigned i;

    for (i = 0; i < nmaps; i++) {
        if (maps[i] == (long)p) {
            maps[i] = maps[--nmaps];
            break;
        }
    }
    syscall2(SYS_MUNMAP, (long)p, SIZE);
}

/** ioctl(2). */
static long io(int fd, unsigned long req, void *arg)
{
    return syscall3(SYS_IOCTL, fd, (long)req, (long)arg);
}

/** Zero `n` bytes at `p`. */
static void zero(void *p, unsigned n)
{
    unsigned char *b = p;

    while (n--) {
        *b++ = 0;
    }
}

/** Whether the strings are equal. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Whether `text` holds `want`. */
static int contains(const char *text, const char *want)
{
    const char *a, *b;

    for (; *text; text++) {
        for (a = text, b = want; *b && *a == *b; a++, b++) {
        }
        if (!*b) {
            return 1;
        }
    }
    return 0;
}

/** `n` in decimal at `out`, ended by a NUL; the end. */
static char *num(char *out, unsigned n)
{
    char d[12];
    int i = 0;

    do {
        d[i++] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n);
    while (i) {
        *out++ = d[--i];
    }
    *out = '\0';
    return out;
}

/** `a` then `b` at `out`; the end. */
static char *cat(char *out, const char *a, const char *b)
{
    while (*a) {
        *out++ = *a++;
    }
    while (b && *b) {
        *out++ = *b++;
    }
    *out = '\0';
    return out;
}

/** The text of the file `path` into `buf` of `cap` bytes, ended by a NUL: its
 * length, or a negated errno. */
static long read_file(const char *path, char *buf, long cap)
{
    long fd = syscall3(SYS_OPEN, (long)path, 0, 0), n;

    if (fd < 0) {
        return fd;
    }
    n = syscall3(SYS_READ, fd, (long)buf, cap - 1);
    syscall1(SYS_CLOSE, fd);
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

/** Write `text` to the file `path`: 0, or a negated errno. */
static long write_file(const char *path, const char *text)
{
    long fd = syscall3(SYS_OPEN, (long)path, 1, 0), n;
    int len = 0;

    if (fd < 0) {
        return fd;
    }
    while (text[len]) {
        len++;
    }
    n = syscall3(SYS_WRITE, fd, (long)text, len);
    syscall1(SYS_CLOSE, fd);
    return n == len ? 0 : n < 0 ? n : -5;
}

/** Sleep `ms` milliseconds. */
static void nap(long ms)
{
    long ts[2];

    ts[0] = ms / 1000;
    ts[1] = (ms % 1000) * 1000000L;
    /* interval: naps between looks at the node kvideod publishes */
    syscall2(SYS_NANOSLEEP, (long)ts, 0);
}

/** poll(2) of one descriptor with `timeout` ms: its revents, or a negated
 * errno. */
static long poll_one(int fd, short events, int timeout)
{
    struct {
        int fd;
        short events, revents;
    } p;
    long rc;

    p.fd = fd;
    p.events = events;
    p.revents = 0;
    rc = syscall3(SYS_POLL, (long)&p, 1, timeout);
    return rc < 0 ? rc : p.revents;
}

/** The sequence vtest drew in the first pixels of frame `p`. */
static unsigned drawn(const unsigned char *p)
{
    unsigned i, v = 0;

    for (i = 0; i < SEQBITS; i++) {
        v |= (p[2u * i] > 128u ? 1u : 0u) << i;
    }
    return v;
}

/** Open the node vtest has now, found by its QUERYCAP driver: the
 * descriptor, kept, with `node`, `node_dir` and `minor` set; -1 when none
 * answers. */
static int find_vtest(int flags)
{
    struct v4l2_capability cap;
    char *e;
    unsigned i;
    long fd;

    for (i = 0; i < 64; i++) {
        e = cat(node, "/dev/video", 0);
        num(e, i);
        fd = syscall3(SYS_OPEN, (long)node, O_RDWR | flags, 0);
        if (fd < 0) {
            continue;
        }
        zero(&cap, sizeof(cap));
        if (io((int)fd, VIDIOC_QUERYCAP, &cap) == 0 && same((char *)cap.driver, "vtest")) {
            minor = (int)i;
            cat(node_dir, "/sys/class/video4linux/", node + 5);
            return keep(fd, "keep the node");
        }
        syscall1(SYS_CLOSE, fd);
    }
    return -1;
}

/** The attribute `name` of the node's directory, read into `buf`. */
static long node_attr(const char *name, char *buf, long cap)
{
    char path[96], *e = cat(path, node_dir, "/");

    cat(e, name, 0);
    return read_file(path, buf, cap);
}

/** QUERYCAP, inputs, priorities and the node's entries in /sys. */
static void caps_rows(int fd)
{
    struct v4l2_capability cap;
    struct v4l2_input in;
    char text[256], want[32], *e;
    unsigned prio;
    int i;

    zero(&cap, sizeof(cap));
    check(io(fd, VIDIOC_QUERYCAP, &cap) == 0, "QUERYCAP");
    check(same((char *)cap.card, "vtest") && same((char *)cap.bus_info, "platform:vtest"),
          "QUERYCAP names the card vtest on platform:vtest");
    check(cap.device_caps ==
                  (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT) &&
              cap.capabilities == (cap.device_caps | V4L2_CAP_DEVICE_CAPS) && cap.version != 0,
          "QUERYCAP gives capture and streaming");
    zero(&in, sizeof(in));
    check(io(fd, VIDIOC_ENUMINPUT, &in) == 0 && in.type == V4L2_INPUT_TYPE_CAMERA,
          "ENUMINPUT 0 is a camera");
    in.index = 1;
    check(io(fd, VIDIOC_ENUMINPUT, &in) == -EINVAL, "ENUMINPUT 1 is refused");
    i = 5;
    check(io(fd, VIDIOC_G_INPUT, &i) == 0 && i == 0, "G_INPUT is 0");
    prio = 0;
    check(io(fd, VIDIOC_G_PRIORITY, &prio) == 0 && prio == V4L2_PRIORITY_DEFAULT,
          "G_PRIORITY is the default");
    check(node_attr("name", text, sizeof(text)) > 0 && same(text, "vtest\n"),
          "/sys/class/video4linux/videoN/name is vtest");
    e = num(want, 81u);
    e = cat(e, ":", 0);
    e = num(e, (unsigned)minor);
    cat(e, "\n", 0);
    check(node_attr("dev", text, sizeof(text)) > 0 && same(text, want),
          "/sys/class/video4linux/videoN/dev is 81:N");
    check(node_attr("index", text, sizeof(text)) > 0 && same(text, "0\n"), "index is 0");
    check(node_attr("uevent", text, sizeof(text)) > 0, "the node has a uevent");
    cat(want, "DEVNAME=", node + 5);
    check(contains(text, want) && contains(text, "MAJOR=81\n"),
          "the uevent names MAJOR=81 and DEVNAME=videoN");
    check(read_file("/sys/devices/platform/vtest.0/connected", text, sizeof(text)) > 0 &&
              same(text, "1\n"),
          "vtest.0 is connected");
    report_held();
}

/** The brightness control, clamped, read back and reset through the
 * extended controls. */
static void ctrl_rows(int fd)
{
    struct v4l2_queryctrl q;
    struct v4l2_control c;
    struct v4l2_ext_control ec;
    struct v4l2_ext_controls x;

    zero(&q, sizeof(q));
    q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    check(io(fd, VIDIOC_QUERYCTRL, &q) == 0 && q.id == V4L2_CID_BRIGHTNESS && q.maximum == 255 &&
              q.default_value == 128,
          "QUERYCTRL's first control is the brightness");
    q.id = V4L2_CID_BRIGHTNESS | V4L2_CTRL_FLAG_NEXT_CTRL;
    check(io(fd, VIDIOC_QUERYCTRL, &q) == -EINVAL, "no control follows it");
    c.id = V4L2_CID_BRIGHTNESS;
    c.value = 300;
    check(io(fd, VIDIOC_S_CTRL, &c) == 0 && c.value == 255, "S_CTRL clamps 300 to 255");
    c.value = 0;
    check(io(fd, VIDIOC_G_CTRL, &c) == 0 && c.value == 255, "G_CTRL reads 255");
    zero(&ec, sizeof(ec));
    zero(&x, sizeof(x));
    ec.id = V4L2_CID_BRIGHTNESS;
    x.which = V4L2_CTRL_WHICH_DEF_VAL;
    x.count = 1;
    x.controls = &ec;
    check(io(fd, VIDIOC_G_EXT_CTRLS, &x) == 0 && ec.u.value == 128,
          "G_EXT_CTRLS gives the default 128");
    x.which = V4L2_CTRL_WHICH_CUR_VAL;
    ec.u.value = 128;
    check(io(fd, VIDIOC_S_EXT_CTRLS, &x) == 0, "S_EXT_CTRLS sets 128");
    c.value = 0;
    check(io(fd, VIDIOC_G_CTRL, &c) == 0 && c.value == 128, "the brightness is 128 again");
    ec.id = V4L2_CID_CONTRAST;
    check(io(fd, VIDIOC_TRY_EXT_CTRLS, &x) == -EINVAL && x.error_idx == 0,
          "TRY_EXT_CTRLS of a control vtest lacks fails at index 0");
}

/** The format, its sizes and rate. */
static void format_rows(int fd)
{
    struct v4l2_fmtdesc d;
    struct v4l2_format f;
    struct v4l2_frmsizeenum s;
    struct v4l2_frmivalenum iv;
    struct v4l2_streamparm parm;

    zero(&d, sizeof(d));
    d.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    check(io(fd, VIDIOC_ENUM_FMT, &d) == 0 && d.pixelformat == V4L2_PIX_FMT_YUYV &&
              same((char *)d.description, "YUYV 4:2:2"),
          "ENUM_FMT 0 is YUYV 4:2:2");
    d.index = 1;
    check(io(fd, VIDIOC_ENUM_FMT, &d) == -EINVAL, "ENUM_FMT 1 is refused");
    zero(&f, sizeof(f));
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    check(io(fd, VIDIOC_G_FMT, &f) == 0 && f.fmt.pix.width == WIDTH && f.fmt.pix.height == HEIGHT &&
              f.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV && f.fmt.pix.bytesperline == WIDTH * 2u &&
              f.fmt.pix.sizeimage == SIZE,
          "G_FMT is YUYV 640x480");
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    f.fmt.pix.width = 1920;
    f.fmt.pix.height = 1080;
    check(io(fd, VIDIOC_TRY_FMT, &f) == 0 && f.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV &&
              f.fmt.pix.width == WIDTH && f.fmt.pix.priv == V4L2_PIX_FMT_PRIV_MAGIC,
          "TRY_FMT of MJPEG 1920x1080 gives YUYV 640x480");
    check(io(fd, VIDIOC_S_FMT, &f) == 0 && f.fmt.pix.sizeimage == SIZE, "S_FMT");
    f.type = 2;
    check(io(fd, VIDIOC_G_FMT, &f) == -EINVAL, "G_FMT of another type is refused");
    zero(&s, sizeof(s));
    s.pixel_format = V4L2_PIX_FMT_YUYV;
    check(io(fd, VIDIOC_ENUM_FRAMESIZES, &s) == 0 && s.type == V4L2_FRMSIZE_TYPE_DISCRETE &&
              s.u.discrete.width == WIDTH && s.u.discrete.height == HEIGHT,
          "ENUM_FRAMESIZES gives 640x480");
    s.index = 1;
    check(io(fd, VIDIOC_ENUM_FRAMESIZES, &s) == -EINVAL, "ENUM_FRAMESIZES 1 is refused");
    zero(&iv, sizeof(iv));
    iv.pixel_format = V4L2_PIX_FMT_YUYV;
    iv.width = WIDTH;
    iv.height = HEIGHT;
    check(io(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) == 0 && iv.type == V4L2_FRMIVAL_TYPE_DISCRETE &&
              iv.u.discrete.numerator == 1 && iv.u.discrete.denominator == 30,
          "ENUM_FRAMEINTERVALS gives 1/30");
    zero(&parm, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    check(io(fd, VIDIOC_G_PARM, &parm) == 0 && parm.parm.capture.timeperframe.denominator == 30 &&
              (parm.parm.capture.capability & V4L2_CAP_TIMEPERFRAME),
          "G_PARM gives 1/30");
    ctrl_rows(fd);
    report_held();
}

/** REQBUFS of `count` buffers on `fd`: the count given, or a negated errno. */
static long reqbufs(int fd, unsigned count)
{
    struct v4l2_requestbuffers r;
    long rc;

    zero(&r, sizeof(r));
    r.count = count;
    r.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    r.memory = V4L2_MEMORY_MMAP;
    rc = io(fd, VIDIOC_REQBUFS, &r);
    return rc < 0 ? rc : (long)r.count;
}

/** QUERYBUF, QBUF or DQBUF of buffer `index` into `b`: 0 or a negated
 * errno. */
static long buf_op(int fd, unsigned long req, unsigned index, struct v4l2_buffer *b)
{
    zero(b, sizeof(*b));
    b->index = index;
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b->memory = V4L2_MEMORY_MMAP;
    return io(fd, req, b);
}

/** STREAMON or STREAMOFF. */
static long stream(int fd, unsigned long req)
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    return io(fd, req, &type);
}

/** Map every buffer of `fd`'s queue of `count` into `mem`. */
static void map_all(int fd, unsigned count, unsigned char **mem)
{
    struct v4l2_buffer b;
    unsigned i;

    for (i = 0; i < count; i++) {
        check(buf_op(fd, VIDIOC_QUERYBUF, i, &b) == 0 && b.length == SIZE &&
                  (b.m.offset & 4095u) == 0 && !(b.flags & V4L2_BUF_FLAG_MAPPED),
              "QUERYBUF gives each buffer's offset and length");
        mem[i] = map(fd, (long)b.m.offset, "mmap of a buffer");
        check(buf_op(fd, VIDIOC_QUERYBUF, i, &b) == 0 && (b.flags & V4L2_BUF_FLAG_MAPPED),
              "a mapped buffer is MAPPED");
    }
}

/** Queue every buffer of `fd`'s queue of `count`. */
static void queue_all(int fd, unsigned count)
{
    struct v4l2_buffer b;
    unsigned i;

    for (i = 0; i < count; i++) {
        check(buf_op(fd, VIDIOC_QBUF, i, &b) == 0 && (b.flags & V4L2_BUF_FLAG_QUEUED), "QBUF");
    }
    check(buf_op(fd, VIDIOC_QBUF, 0, &b) == -EINVAL, "a second QBUF of a buffer is refused");
}

/** Take `frames` frames from `fd`, each dequeued, checked and queued again:
 * the sequence from `first` with no gap, the frame whole, its drawn
 * sequence its own, and its time after the one before. */
static void take(int fd, unsigned char **mem, unsigned first, unsigned frames)
{
    struct v4l2_buffer b;
    long long last = -1, t;
    unsigned n;

    for (n = 0; n < frames; n++) {
        check((poll_one(fd, 1, -1) & POLLIN_) != 0, "poll gives POLLIN for a frame");
        check(buf_op(fd, VIDIOC_DQBUF, 0, &b) == 0, "DQBUF");
        check(b.sequence == first + n, "the frames' sequence has no gap");
        check(b.bytesused == SIZE && (b.flags & V4L2_BUF_FLAG_DONE) &&
                  !(b.flags & (V4L2_BUF_FLAG_ERROR | V4L2_BUF_FLAG_QUEUED)) &&
                  (b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC,
              "a frame is whole, without error, with a monotonic time");
        check(drawn(mem[b.index]) == b.sequence, "the frame's first pixels carry its sequence");
        t = b.timestamp.tv_sec * 1000000LL + b.timestamp.tv_usec;
        check(t > last, "each frame's time is after the one before");
        last = t;
        check(buf_op(fd, VIDIOC_QBUF, b.index, &b) == 0, "QBUF again");
    }
}

/** Dequeue the next frame and keep it: its index. */
static unsigned hold(int fd)
{
    struct v4l2_buffer b;

    check((poll_one(fd, 1, -1) & POLLIN_) != 0, "poll gives POLLIN for a frame");
    check(buf_op(fd, VIDIOC_DQBUF, 0, &b) == 0 && (b.flags & V4L2_BUF_FLAG_DONE), "DQBUF");
    return b.index;
}

/** 120 frames from 8 buffers with no gap. */
static void stream_rows(int fd, unsigned char **mem)
{
    struct v4l2_buffer b;
    long rc;

    check(stream(fd, VIDIOC_STREAMON) == -EINVAL, "STREAMON without buffers is refused");
    check(reqbufs(fd, BUFS) == (long)BUFS, "REQBUFS of 8");
    map_all(fd, BUFS, mem);
    check(buf_op(fd, VIDIOC_DQBUF, 0, &b) == -EINVAL, "DQBUF before STREAMON is refused");
    check((poll_one(fd, 1, 0) & POLLERR_) != 0, "poll before STREAMON gives POLLERR");
    queue_all(fd, BUFS);
    check(stream(fd, VIDIOC_STREAMON) == 0, "STREAMON");
    take(fd, mem, 0, FRAMES);
    rc = 0;
#if !defined __x86_64__
    {
        struct v4l2_buffer_time32 t;

        zero(&t, sizeof(t));
        t.index = 1;
        t.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        t.memory = V4L2_MEMORY_MMAP;
        rc = io(fd, VIDIOC_QUERYBUF_TIME32, &t);
        check(rc == 0 && t.length == SIZE && (t.flags & V4L2_BUF_FLAG_MAPPED),
              "the 32-bit time_t QUERYBUF");
    }
#endif
    (void)rc;
    report_held();
}

/** Export a dequeued buffer and import it into a DRM card: the card's
 * handle exported again is the same DMA-BUF, which maps the frame the V4L2
 * mapping shows. The buffer is queued again after. */
static void export_rows(int fd, unsigned char **mem)
{
    static const char *const cards[] = {"/dev/dri/card0", "/dev/dri/card1", "/dev/dri/card2",
                                        "/dev/dri/card3"};
    struct v4l2_exportbuffer x;
    struct v4l2_buffer b;
    struct drm_prime_handle h;
    long long size = 0;
    unsigned char *via_buf, *via_card = 0;
    unsigned i, k, at = hold(fd);
    long card;
    int dmabuf, again;

    zero(&x, sizeof(x));
    x.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    x.index = at;
    x.flags = O_RDWR | O_CLOEXEC | 0100;
    check(io(fd, VIDIOC_EXPBUF, &x) == -EINVAL, "EXPBUF with another flag is refused");
    x.flags = O_RDWR | O_CLOEXEC;
    check(io(fd, VIDIOC_EXPBUF, &x) == 0, "EXPBUF");
    dmabuf = keep(x.fd, "keep the DMA-BUF");
    check(probe_llseek(dmabuf, 0, 2, &size) == 0 && size == SIZE, "the DMA-BUF's size");
    via_buf = map(dmabuf, 0, "mmap of the DMA-BUF");
    for (k = 0; k < SIZE; k += 4096u) {
        check(via_buf[k] == mem[at][k] && via_buf[k + 1] == mem[at][k + 1],
              "the DMA-BUF maps the buffer's pages");
    }
    for (i = 0; i < 4 && !via_card; i++) {
        card = syscall3(SYS_OPEN, (long)cards[i], O_RDWR | O_CLOEXEC, 0);
        if (card < 0) {
            continue;
        }
        keep(card, "keep the card");
        zero(&h, sizeof(h));
        h.fd = dmabuf;
        if (io((int)card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &h) != 0 || h.handle == 0) {
            continue;
        }
        h.fd = -1;
        h.flags = O_RDWR | O_CLOEXEC;
        if (io((int)card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h) != 0) {
            continue;
        }
        again = keep(h.fd, "keep the export of the import");
        via_card = map(again, 0, "mmap of the card's export of its import");
    }
    check(via_card != 0, "a DRM card imports the DMA-BUF and exports its handle again");
    for (k = 0; k < SIZE; k += 4096u) {
        check(via_card[k] == mem[at][k] && via_card[k + 7] == mem[at][k + 7],
              "the card's import holds the buffer's pages");
    }
    check(drawn(via_card) == drawn(mem[at]), "the import shows the frame's sequence");
    unmap(via_card);
    unmap(via_buf);
    drop(dmabuf);
    check(buf_op(fd, VIDIOC_QBUF, at, &b) == 0, "QBUF of the exported buffer");
    report_held();
}

/** STREAMOFF with buffers queued gives them all back, and a new STREAMON
 * counts the sequence from 0 again. */
static void streamoff_rows(int fd, unsigned char **mem)
{
    struct v4l2_buffer b;
    unsigned i;

    check(stream(fd, VIDIOC_STREAMOFF) == 0, "STREAMOFF with buffers queued");
    for (i = 0; i < BUFS; i++) {
        check(buf_op(fd, VIDIOC_QUERYBUF, i, &b) == 0 &&
                  !(b.flags & (V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_DONE)),
              "STREAMOFF gives every buffer back");
    }
    check(buf_op(fd, VIDIOC_DQBUF, 0, &b) == -EINVAL, "DQBUF after STREAMOFF is refused");
    check(stream(fd, VIDIOC_STREAMOFF) == 0, "a second STREAMOFF");
    queue_all(fd, BUFS);
    check(stream(fd, VIDIOC_STREAMON) == 0, "STREAMON again");
    take(fd, mem, 0, 10);
    report_held();
}

/** Close the streaming owner: another file then takes the queue, the old
 * mappings stay, and its own stream starts from 0. */
static int close_rows(int fd, unsigned char **mem)
{
    unsigned char *fresh[BUFS];
    struct v4l2_buffer b;
    unsigned at = hold(fd), seq = drawn(mem[at]), first = 0, i;
    unsigned char *old = mem[at];
    long rc;
    int other;

    other = keep(syscall3(SYS_OPEN, (long)node, O_RDWR | O_NONBLOCK, 0), "a second open");
    check(reqbufs(other, 2) == -EBUSY, "REQBUFS by a second file is refused while one owns it");
    check(stream(other, VIDIOC_STREAMOFF) == -EBUSY, "STREAMOFF by a second file is refused");
    drop(fd);
    check(drawn(old) == seq, "a mapping outlives the close of its file");
    check(reqbufs(other, BUFS) == (long)BUFS, "the second file takes the queue after the close");
    map_all(other, BUFS, fresh);
    queue_all(other, BUFS);
    check(stream(other, VIDIOC_STREAMON) == 0, "STREAMON by the second file");
    rc = buf_op(other, VIDIOC_DQBUF, 0, &b);
    check(rc == 0 || rc == -EAGAIN, "a nonblocking DQBUF gives a frame or EAGAIN");
    if (rc == 0) {
        check(b.sequence == 0, "the new stream starts at sequence 0");
        first = 1;
        check(buf_op(other, VIDIOC_QBUF, b.index, &b) == 0, "QBUF again");
    }
    take(other, fresh, first, 10);
    check(drawn(old) == seq, "the closed file's mapping keeps its frame");
    for (i = 0; i < BUFS; i++) {
        mem[i] = fresh[i];
    }
    report_held();
    return other;
}

/** Unplug vtest while it streams, holding two dequeued buffers, one mapped
 * and one exported and mapped through its DMA-BUF: every call fails with
 * ENODEV, poll hangs up, both keep their frames after every descriptor
 * closes, the node leaves /dev and /sys, and vtest plugged in again makes
 * a working node. */
static void unplug_rows(int fd, unsigned char **mem)
{
    struct v4l2_exportbuffer x;
    struct v4l2_capability cap;
    struct v4l2_buffer b;
    unsigned char *exported, *mapped;
    unsigned a = hold(fd), e = hold(fd), seq_a, seq_e;
    long long size = 0;
    char text[16];
    int dmabuf;

    mapped = mem[a];
    zero(&x, sizeof(x));
    x.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    x.index = e;
    x.flags = O_RDWR;
    check(io(fd, VIDIOC_EXPBUF, &x) == 0, "EXPBUF before the unplug");
    dmabuf = keep(x.fd, "keep the DMA-BUF");
    exported = map(dmabuf, 0, "mmap of the DMA-BUF");
    unmap(mem[e]);
    seq_a = drawn(mapped);
    seq_e = drawn(exported);
    check(seq_e == seq_a + 1u, "the two held frames are consecutive");
    check(write_file(CONNECTED, "0\n") == 0, "unplug vtest");
    zero(&cap, sizeof(cap));
    check(io(fd, VIDIOC_QUERYCAP, &cap) == -ENODEV, "QUERYCAP after the unplug fails with ENODEV");
    check(buf_op(fd, VIDIOC_DQBUF, 0, &b) == -ENODEV, "DQBUF after the unplug fails with ENODEV");
    check(stream(fd, VIDIOC_STREAMOFF) == -ENODEV, "STREAMOFF after the unplug fails");
    check((poll_one(fd, 1, 0) & (POLLERR_ | POLLHUP_)) == (POLLERR_ | POLLHUP_),
          "poll after the unplug gives POLLERR and POLLHUP");
    check(sys_failed(probe_mmap(0, SIZE, PROT_RW, MAP_SHARED, fd, 0)),
          "a new mmap after the unplug is refused");
    check(probe_llseek(dmabuf, 0, 2, &size) == 0 && size == SIZE, "the DMA-BUF keeps its size");
    while (nfds) {
        syscall1(SYS_CLOSE, fds[--nfds]);
    }
    check(drawn(mapped) == seq_a && drawn(exported) == seq_e,
          "the mapped and the exported buffer keep their frames after every close");
    check(read_file(CONNECTED, text, sizeof(text)) > 0 && same(text, "0\n"),
          "vtest reads disconnected");
    while (read_file(node_dir, text, sizeof(text)) != -ENOENT) {
        nap(10);
    }
    check(syscall3(SYS_OPEN, (long)node, O_RDWR, 0) == -ENOENT, "the node leaves /dev");
    cleanup();
    check(write_file(CONNECTED, "1\n") == 0, "plug vtest in again");
    while ((fd = find_vtest(0)) < 0) {
        nap(10);
    }
    check(reqbufs(fd, 2) == 2 && reqbufs(fd, 0) == 0, "the new node takes buffers");
    report_held();
}

void probe_main(unsigned long *sp);
PROBE_SP_ENTRY;

/** Run the rows in order, releasing everything on every exit. */
void probe_main(unsigned long *sp)
{
    unsigned char *mem[BUFS];
    int fd;

    report_begin(report_case((char **)(sp + 1) + sp[0] + 1, "guest.dmabuf.v4l2"));
    report_plan("caps");
    report_plan("formats");
    report_plan("stream");
    report_plan("expbuf");
    report_plan("streamoff");
    report_plan("close");
    report_plan("unplug");
    fd = find_vtest(0);
    check(fd >= 0, "a node answers QUERYCAP as vtest; boot with rach2.vtest=1");
    caps_rows(fd);
    format_rows(fd);
    stream_rows(fd, mem);
    export_rows(fd, mem);
    streamoff_rows(fd, mem);
    fd = close_rows(fd, mem);
    unplug_rows(fd, mem);
    cleanup();
    report_end();
    probe_line("V4L2PROBE OK", 0, 0);
    syscall1(SYS_EXIT, 0);
    for (;;) {
    }
}
