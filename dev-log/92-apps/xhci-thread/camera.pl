#!/usr/bin/perl
# camera.pl: turn the stall load's stick reader into a camera reader, for a
# machine whose only USB device that sends data unasked is its UVC camera.
# Reads tests/kvm/stall-load.c on stdin and writes the changed program on
# stdout. The reader streams /dev/video0 in its current format through four
# mapped buffers; each phase counts its frames, their bytes, the frames the
# sequence skipped and those flagged in error, and the longest gap between
# two frames, in the fields the stick's reads used.
use strict;
use warnings;

local $/;
my $s = <STDIN>;

$s =~ s{(    unsigned errors;[^\n]*\n)}{$1    unsigned frames;        /* camera frames taken */\n    unsigned dropped;       /* frames the sequence skipped */\n}
    or die "camera.pl: no usb_phase errors field\n";

my $reader = <<'EOF';
/* V4L2's structures and calls as Linux's videodev2.h lays them out, for the
 * camera reader; `long` gives Linux's timeval on both ABIs. */
struct cam_pix {
    uint32_t width, height, pixelformat, field, bytesperline, sizeimage, colorspace, priv, flags,
        ycbcr_enc, quantization, xfer_func;
};
struct cam_format {
    uint32_t type;
    union {
        struct cam_pix pix;
        uint8_t raw[200];
        void *align;
    } fmt;
};
struct cam_reqbufs {
    uint32_t count, type, memory, capabilities;
    uint8_t flags, reserved[3];
};
struct cam_buffer {
    uint32_t index, type, bytesused, flags, field;
    struct {
        long sec, usec;
    } timestamp;
    struct {
        uint32_t type, flags;
        uint8_t frames, seconds, minutes, hours, userbits[4];
    } timecode;
    uint32_t sequence, memory;
    union {
        uint32_t offset;
        unsigned long userptr;
        void *planes;
        int32_t fd;
    } m;
    uint32_t length, reserved2, reserved;
};
#define CAM_G_FMT      _IOWR('V', 4, struct cam_format)
#define CAM_REQBUFS    _IOWR('V', 8, struct cam_reqbufs)
#define CAM_QUERYBUF   _IOWR('V', 9, struct cam_buffer)
#define CAM_QBUF       _IOWR('V', 15, struct cam_buffer)
#define CAM_DQBUF      _IOWR('V', 17, struct cam_buffer)
#define CAM_STREAMON   _IOW('V', 18, int)
#define CAM_CAPTURE    1u
#define CAM_MMAP       1u
#define CAM_BUFS       4u
#define CAM_FLAG_ERROR 0x40u

/** The camera reader, in place of the stick's: stream /dev/video0 in its
 * current format and count each frame in the phase it arrives in. Wait up
 * to 30 s for the camera to come; a failed call after that counts as an
 * error and is tried again 100 ms later. */
static void stick(unsigned index)
{
    struct cam_format fmt;
    struct cam_reqbufs rb;
    struct cam_buffer b;
    struct usb_phase *ph;
    uint32_t next = 0;
    unsigned i, tries;
    int fd = -1, type = CAM_CAPTURE, first = 1;
    double t, last = 0.0;

    (void)index;
    for (tries = 0; fd < 0 && tries < 300; tries++) {
        fd = open("/dev/video0", O_RDWR);
        if (fd < 0) {
            pause_ms(100);
        }
    }
    check(fd >= 0, "/dev/video0");
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = CAM_CAPTURE;
    check(ioctl(fd, CAM_G_FMT, &fmt) == 0, "VIDIOC_G_FMT");
    memset(&rb, 0, sizeof(rb));
    rb.count = CAM_BUFS;
    rb.type = CAM_CAPTURE;
    rb.memory = CAM_MMAP;
    check(ioctl(fd, CAM_REQBUFS, &rb) == 0 && rb.count > 0, "VIDIOC_REQBUFS");
    for (i = 0; i < rb.count; i++) {
        memset(&b, 0, sizeof(b));
        b.index = i;
        b.type = CAM_CAPTURE;
        b.memory = CAM_MMAP;
        check(ioctl(fd, CAM_QUERYBUF, &b) == 0, "VIDIOC_QUERYBUF");
        check(mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)b.m.offset) !=
                  MAP_FAILED,
              "map a frame buffer");
        check(ioctl(fd, CAM_QBUF, &b) == 0, "VIDIOC_QBUF");
    }
    check(ioctl(fd, CAM_STREAMON, &type) == 0, "VIDIOC_STREAMON");
    record("camera %.4s %ux%u, %u buffers of %u bytes", (const char *)&fmt.fmt.pix.pixelformat,
           fmt.fmt.pix.width, fmt.fmt.pix.height, rb.count, b.length);
    (void)__sync_fetch_and_add(&shared->usb_ready, 1u);
    for (;;) {
        memset(&b, 0, sizeof(b));
        b.type = CAM_CAPTURE;
        b.memory = CAM_MMAP;
        if (ioctl(fd, CAM_DQBUF, &b) != 0) {
            phase_figures()->errors++;
            pause_ms(100);
            continue;
        }
        t = now();
        ph = phase_figures();
        ph->frames++;
        ph->kib += b.bytesused / 1024u;
        if (b.flags & CAM_FLAG_ERROR) {
            ph->errors++;
        }
        if (!first) {
            ph->dropped += b.sequence - next;
            ph->longest = t - last > ph->longest ? t - last : ph->longest;
        }
        next = b.sequence + 1u;
        last = t;
        first = 0;
        while (ioctl(fd, CAM_QBUF, &b) != 0) {
            phase_figures()->errors++;
            pause_ms(100);
        }
    }
}

EOF
$s =~ s{/\*\* The stick reader:.*?\n\}\n\n(?=/\*\* Start the USB readers)}{$reader}s
    or die "camera.pl: no stick reader\n";

$s =~ s{record\("usb %s keys %u lost %u longest %\.1f ms read %\.1f ms; stick %llu KiB longest %\.1f "\s*"ms errors %u",(.*?)ph->kib,\s*ph->longest \* 1e3, ph->errors\);}
       {record("usb %s keys %u lost %u longest %.1f ms read %.1f ms; camera %u frames %llu KiB "
               "longest gap %.1f ms dropped %u errors %u",$1ph->frames, ph->kib,
               ph->longest * 1e3, ph->dropped, ph->errors);}s
    or die "camera.pl: no results line\n";

# The key reader records a keyboard that is absent or goes away and waits,
# so that the load and the camera go on: nobody presses keys on the Lenovo,
# and the release drops the keyboard when its endpoint will not reset.
$s =~ s{    check\(0, "a USB keyboard"\);\n    return -1;}
       {    record("usb: no USB keyboard");\n    return -1;}
    or die "camera.pl: no keyboard check\n";
$s =~ s{(    \(void\)__sync_fetch_and_add\(&shared->usb_ready, 1u\);\n)(    for \(;;\) \{\n        check\(read\(fd, &ev, sizeof\(ev\)\) == \(ssize_t\)sizeof\(ev\), "read a key"\);)}
       {$1    while (fd < 0) {\n        pause();\n    }\n$2}
    or die "camera.pl: no key loop\n";
$s =~ s{        check\(read\(fd, &ev, sizeof\(ev\)\) == \(ssize_t\)sizeof\(ev\), "read a key"\);}
       {        if (read(fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {\n            record("usb: the keyboard went away at %.1f s: %s", now(), strerror(errno));\n            for (;;) {\n                pause();\n            }\n        }}
    or die "camera.pl: no key read\n";

print $s;
