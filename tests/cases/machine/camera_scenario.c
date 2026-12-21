/* Drive the V4L2 camera cases and own the emulated camera's server. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "netcase.h"

#define PROBE  "/tmp/rach2-camera.py"
#define FRAMES "/tmp/frames.py"

/* What QEMU's usb-redir, at debug level 4, writes to its standard error when
 * it drops the isochronous packets that passed 120 ms in its queue, of
 * which it tells the guest nothing. */
#define DROPPED "usb-redir: bufpq overflow, dropping packets"

struct camera {
    struct etude_case_service *server;
    int commands;  /* keeps the server's command pipe open */
    int directory; /* keeps a short name for the socket on Linux */
    uint64_t at;   /* server output already read */
    uint64_t lost; /* QEMU's standard error read past its last DROPPED */
    char pipe[4096];
    char socket[4096];
};

/** Boot the GNU root and install the probe and its frame decoder. */
static void boot(struct net_case *u, struct net_boot *b)
{
    char password[128];

    net_secret(u, "demo-password", password, sizeof(password));
    if (net_step(u, "boot") != ETUDE_OK || net_boot(b, u, "camera", 1, NULL) != ETUDE_OK)
        return;
    net_seen(b, "ext2: root: /dev/disk0p1");
    if (net_login(b, "root", password, "# ") != ETUDE_OK)
        return;
    if (etude_guest_open(b->m) != ETUDE_OK ||
        etude_guest_put(b->m, etude_artifact(u->c, "camera-probe"), PROBE, "0644") != ETUDE_OK ||
        etude_guest_put(b->m, etude_artifact(u->c, "frames"), FRAMES, "0644") != ETUDE_OK)
        net_fail(u, "could not install the camera probe in the guest");
}

/** Send a QMP command and record its reply on failure. */
static void qmp(struct net_boot *b, const char *name, const char *args)
{
    char *reply = NULL;

    if (net_ok(b->u) && etude_qmp(b->m, name, args, &reply) != ETUDE_OK)
        net_fail(b->u, "qmp %s: %s", name, reply != NULL ? reply : "no reply");
    free(reply);
}

/** Wait for the server to report the next expected event. */
static void event(struct net_case *u, struct camera *cam, const char *text)
{
    if (net_ok(u) && etude_service_wait(cam->server, text, cam->at, &cam->at) != ETUDE_OK)
        net_fail(u, "the camera server did not report %s", text);
}

/** Send a whole command, including its newline, to the server. */
static void command(struct net_case *u, struct camera *cam, const char *line)
{
    size_t length = strlen(line);

    if (net_ok(u) && write(cam->commands, line, length) != (ssize_t)length)
        net_fail(u, "could not write a command to the camera server");
}

/** Start the owned server, then attach it to the running guest by QMP. */
static void attach(struct net_boot *b, struct camera *cam, int bad)
{
    static char launch[] = "import os, runpy, sys, types\n"
                           "module = types.ModuleType('frames')\n"
                           "module.__dict__.update(runpy.run_path(sys.argv[2]))\n"
                           "sys.modules['frames'] = module\n"
                           "with open(sys.argv[3], 'rb', buffering=0) as commands:\n"
                           "    os.dup2(commands.fileno(), 0)\n"
                           "sys.argv = [sys.argv[1], *sys.argv[4:]]\n"
                           "runpy.run_path(sys.argv[0], run_name='__main__')\n";
    struct net_case *u = b->u;
    struct etude_termination end;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char json[2 * sizeof(path)], args[512];
    char *argv[] = {"-B",
                    "-c",
                    launch,
                    (char *)etude_artifact(u->c, "uvcredir"),
                    (char *)etude_artifact(u->c, "frames"),
                    cam->pipe,
                    "-e",
                    bad ? "10" : "-1",
                    path,
                    NULL};
    char *slash;

    if (!net_path(u, "uvc.cmd", cam->pipe, sizeof(cam->pipe)) ||
        !net_path(u, "uvc.sock", cam->socket, sizeof(cam->socket)))
        return;
    if (strlen(cam->socket) < sizeof(path))
        strcpy(path, cam->socket);
    else {
        /* Linux resolves this directory alias before looking up the socket. */
        slash = strrchr(cam->socket, '/');
        *slash = '\0';
        cam->directory = open(cam->socket, O_RDONLY | O_CLOEXEC);
        *slash = '/';
        if (cam->directory < 0) {
            net_fail(u, "could not open the camera server's directory");
            return;
        }
        snprintf(path, sizeof(path), "/proc/%ld/fd/%d/uvc.sock", (long)getpid(), cam->directory);
    }
    if (argv[3] == NULL || argv[4] == NULL || mkfifo(cam->pipe, 0600) != 0 ||
        (cam->commands = open(cam->pipe, O_RDWR | O_CLOEXEC)) < 0 ||
        etude_service(u->c, "uvcredir", argv, &cam->server, &end) != ETUDE_OK) {
        net_fail(u, "could not start the camera server");
        return;
    }
    if (net_json_text(u, path, json, sizeof(json)) == NULL)
        return;
    snprintf(args, sizeof(args),
             "{\"id\":\"camera\",\"backend\":{\"type\":\"socket\",\"data\":"
             "{\"addr\":{\"type\":\"unix\",\"data\":{\"path\":\"%s\"}},\"server\":false}}}",
             json);
    qmp(b, "chardev-add", args);
    qmp(b, "device_add",
        "{\"driver\":\"usb-redir\",\"id\":\"camera\",\"chardev\":\"camera\",\"bus\":\"xhci.0\","
        "\"debug\":4}");
    event(u, cam, "uvcredir: plugged");
}

/** Reap the owned server before closing its pipe and removing its endpoints. */
static void cleanup(struct camera *cam)
{
    struct etude_termination end;

    if (cam->server != NULL)
        etude_service_stop(cam->server, &end);
    if (cam->commands >= 0)
        close(cam->commands);
    if (cam->directory >= 0)
        close(cam->directory);
    if (*cam->pipe != '\0')
        unlink(cam->pipe);
    if (*cam->socket != '\0')
        unlink(cam->socket);
}

/**
 * Read QEMU's standard error past each report of dropped packets: 1 when
 * there was one since the last call, 0 when there was none, and -1 when
 * there was none in what the library kept of it.
 */
static int dropped(struct net_boot *b, struct camera *cam)
{
    enum etude_status st;
    uint64_t at;
    int seen = 0;

    while ((st = etude_qemu_error_find(b->m, DROPPED, cam->lost, &at)) == ETUDE_OK) {
        cam->lost = at;
        seen = 1;
    }
    return seen ? 1 : st == ETUDE_LOST ? -1 : 0;
}

/**
 * Run one guest probe as uid 1001 and record its output. With `cam`, the
 * probe captures from the USB camera, and a capture it judges lossy, as
 * frames lost before the driver, passes only when QEMU dropped packets
 * while it ran.
 */
static void check(struct net_boot *b, struct camera *cam, const char *row)
{
    char line[128], token[80];
    const char *argv[] = {"/bin/su", "-s", "/bin/sh", "desktop", "-c", line, NULL};
    const char *note = "";
    struct net_run r;

    snprintf(line, sizeof(line), "exec /usr/bin/python3 -B " PROBE " %s", row);
    snprintf(token, sizeof(token), "camera: result: %s\n", row);
    if (cam != NULL)
        dropped(b, cam);
    net_guest(b->u, b->m, argv, NULL, NULL, row, &r);
    if (net_ok(b->u) && (!net_exited0(&r) || strstr(r.out, token) == NULL))
        net_fail(b->u, "the %s probe did not pass; see %s and %s.err", row, row, row);
    if (net_ok(b->u) && cam != NULL && strstr(r.out, "camera: capture: lossy: ") != NULL) {
        int drops = dropped(b, cam);

        if (drops < 0)
            net_fail(b->u, "the %s probe lost frames past what was kept of QEMU's errors; see %s",
                     row, row);
        else if (drops == 0)
            net_fail(b->u, "the %s probe lost frames and QEMU dropped no packet; see %s", row, row);
        note = ", across packets QEMU dropped";
    }
    net_assert(b->u, row, 1, "the %s probe passed%s", row, note);
    net_run_free(&r);
}

/** Stream from the same endpoint again after each return to alternate zero. */
static void capture(struct net_boot *b, struct camera *cam)
{
    struct net_case *u = b->u;
    static const char *const session[] = {"/bin/sh", "-c",
                                          "kill -HUP \"$(cat /run/rach2-desktop.pid)\"", NULL};
    struct net_run r;

    if (net_step(u, "capture") != ETUDE_OK)
        return;
    check(b, cam, "usb-bad");
    event(u, cam, "uvcredir: alternate setting: 3");
    event(u, cam, "uvcredir: bad frame: 10");
    event(u, cam, "uvcredir: alternate setting: 0");
    check(b, cam, "usb-yuyv");
    event(u, cam, "uvcredir: alternate setting: 3");
    event(u, cam, "uvcredir: alternate setting: 0");
    check(b, cam, "usb-mjpeg");
    event(u, cam, "uvcredir: alternate setting: 1");
    event(u, cam, "uvcredir: alternate setting: 0");
    net_assert(u, "alternate", net_ok(u), "the isochronous endpoint changed settings");
    if (net_step(u, "session") != ETUDE_OK)
        return;
    net_guest(u, b->m, session, NULL, NULL, "session", &r);
    if (net_ok(u) && !net_exited0(&r))
        net_fail(u, "could not start the desktop session");
    net_run_free(&r);
    check(b, NULL, "pipewire");
}

/**
 * Hold the guest's brightness transfer at the fixture, then unplug. The
 * driver reads a control's ranges at its first use, so the transfer the
 * probe's VIDIOC_S_CTRL waits on is the control's GET_INFO, request 0x86.
 */
static void unplug(struct net_boot *b, struct camera *cam)
{
    static const char *const argv[] = {"/bin/su", "-s", "/bin/sh",
                                       "desktop", "-c", "exec /usr/bin/python3 -B " PROBE " unplug",
                                       NULL};
    struct net_case *u = b->u;
    struct net_run r;

    if (net_step(u, "unplug") != ETUDE_OK)
        return;
    command(u, cam, "hold\n");
    event(u, cam, "uvcredir: holding: VideoControl requests");
    if (net_ok(u) && etude_guest_start(b->m, argv, NULL, NULL) == ETUDE_OK) {
        if (etude_guest_output_wait(b->m, "camera: unplug: buffers ready") != ETUDE_OK ||
            etude_service_wait_guest(cam->server, b->m,
                                     "uvcredir: held: request 0x86 value 0x200 index 0x200",
                                     cam->at, &cam->at) != ETUDE_OK)
            net_fail(u, "the brightness transfer was not held with both buffers live");
        command(u, cam, "unplug\n");
        event(u, cam, "uvcredir: unplugged");
        net_guest_finish(u, b->m, !net_ok(u), "unplug", &r);
        net_assert(u, "unplug",
                   net_ok(u) && net_exited0(&r) &&
                       strstr(r.out, "camera: result: unplug\n") != NULL,
                   "the unplug probe did not pass; see unplug and unplug.err");
        net_run_free(&r);
    } else {
        net_fail(u, "could not start the unplug probe");
        net_assert(u, "unplug", 0, "the unplug probe did not start");
    }
}

/** Boot the selected case, run its probe and collect its owned service. */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;
    struct net_boot b;
    struct camera cam = {NULL, -1, -1, 0, 0, "", ""};
    const char *id = etude_case_id(c);
    int usb = strcmp(id, "machine.camera.usb") == 0;

    net_case(&u, c);
    boot(&u, &b);
    if (strcmp(id, "machine.camera.vtest") == 0) {
        if (net_step(&u, "capture") == ETUDE_OK)
            check(&b, NULL, "vtest");
    } else {
        if (net_step(&u, "attach") == ETUDE_OK)
            attach(&b, &cam, usb);
        if (usb)
            capture(&b, &cam);
        else
            unplug(&b, &cam);
    }
    cleanup(&cam);
    return net_end(&u);
}
