/* stall-probe.c: measure from the host how long the guest's SSH server
 * leaves its clients waiting, phase by phase of tests/kvm/stall-load.sh.
 *
 * Usage: stall-probe -f
 *        stall-probe -p PORT -i KEY -c CONSOLE -e ERRORS -q QEMU_PID -t SECONDS
 *                    [-n UDP_PORT -N NETCONSOLE]
 *
 * With -f it prints a free TCP port and a free UDP port of the loopback
 * address. Otherwise it writes each datagram that reaches UDP_PORT, the
 * guest's netconsole, to the file NETCONSOLE, and follows the guest's
 * console file; once the guest prints `stall-load:
 * ready` it keeps three kinds of SSH traffic going: one session that echoes a
 * byte sent every 100 ms, one that takes 16 KiB every 50 ms, and a fresh
 * login every 5 s. It ends at the guest's `stall-load: status` line, when
 * QEMU_PID is gone, or after SECONDS, and prints for each phase the guest
 * named the longest gap between two echoes, the longest echo and the longest
 * login. The times are the host's monotonic clock, for the record. */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PHASES       16
#define OUTSTANDING  4096u /* echo bytes in flight at most */
#define ECHO_EVERY   0.1
#define STREAM_EVERY 0.05
#define STREAM_CHUNK 16384
#define LOGIN_EVERY  5.0
#define REPORT_EVERY 5.0
#define GAP_NOTED    1.0 /* a gap at least this long is printed when it ends */

struct phase {
    char name[32];
    double begun;
    double gap, echo, login; /* the longest of each, in seconds */
    unsigned replies, logins, failed;
    unsigned long long streamed;
};

struct session {
    pid_t pid;
    int in, out; /* the client's standard input and output, -1 for none */
};

static const char *port, *key, *errors;
static struct phase phases[PHASES];
static unsigned nphases;
static struct session echo = {0, -1, -1}, stream = {0, -1, -1}, login = {0, -1, -1};
static double sent[OUTSTANDING];
static unsigned sent_head, sent_count;
static double last_reply, login_started, start;

/** Seconds on the monotonic clock since the probe started. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9 - start;
}

/** Print one line of the record at once. */
static void note(const char *line)
{
    printf("stall-probe: %8.3f %s\n", now(), line);
    fflush(stdout);
}

/** The phase now running. */
static struct phase *current(void)
{
    return &phases[nphases - 1];
}

/** Begin the phase `name`, the last one again when all are used. */
static void begin_phase(const char *name)
{
    char line[96];

    if (nphases < PHASES) {
        nphases++;
    }
    memset(current(), 0, sizeof(*current()));
    snprintf(current()->name, sizeof(current()->name), "%s", name);
    current()->begun = now();
    snprintf(line, sizeof(line), "phase %s", current()->name);
    note(line);
}

/** Start `ssh` on the guest's port running `command`, with pipes to its
 * standard input and from its output when asked for, and its errors
 * appended to the errors file. */
static void spawn(struct session *s, const char *command, int want_in, int want_out)
{
    int in[2] = {-1, -1}, out[2] = {-1, -1}, err;
    pid_t pid;

    if ((want_in && pipe(in) != 0) || (want_out && pipe(out) != 0)) {
        perror("stall-probe: pipe");
        exit(1);
    }
    pid = fork();
    if (pid < 0) {
        perror("stall-probe: fork");
        exit(1);
    }
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);

        err = open(errors, O_WRONLY | O_CREAT | O_APPEND, 0644);
        dup2(want_in ? in[0] : null, 0);
        dup2(want_out ? out[1] : null, 1);
        dup2(err >= 0 ? err : null, 2);
        execlp("ssh", "ssh", "-F", "/dev/null", "-i", key, "-p", port, "-o",
               "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o",
               "LogLevel=ERROR", "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-T",
               "root@127.0.0.1", command, (char *)NULL);
        _exit(127);
    }
    s->pid = pid;
    s->in = -1;
    s->out = -1;
    if (want_in) {
        close(in[0]);
        s->in = in[1];
        fcntl(s->in, F_SETFL, fcntl(s->in, F_GETFL) | O_NONBLOCK);
    }
    if (want_out) {
        close(out[1]);
        s->out = out[0];
        fcntl(s->out, F_SETFL, fcntl(s->out, F_GETFL) | O_NONBLOCK);
    }
}

/** Close a session's pipes and reap its client; with `kill_it`, end it
 * first. Returns its wait status. */
static int finish(struct session *s, int kill_it)
{
    int status = 0;

    if (s->in >= 0) {
        close(s->in);
    }
    if (s->out >= 0) {
        close(s->out);
    }
    s->in = s->out = -1;
    if (s->pid > 0) {
        if (kill_it) {
            kill(s->pid, SIGTERM);
        }
        while (waitpid(s->pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    s->pid = 0;
    return status;
}

/** Start the echo session afresh, forgetting the bytes of the last one. */
static void start_echo(void)
{
    spawn(&echo, "exec /data/busybox cat", 1, 1);
    sent_head = sent_count = 0;
    last_reply = -1.0;
}

/** Take the echo session's replies: each answers the oldest byte in flight.
 * A lost session is noted and started again. */
static void read_echo(void)
{
    char buf[512], line[128];
    ssize_t n;
    ssize_t i;
    double t;

    n = read(echo.out, buf, sizeof(buf));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        snprintf(line, sizeof(line), "echo session lost with %u bytes unanswered", sent_count);
        note(line);
        finish(&echo, 1);
        start_echo();
        return;
    }
    t = now();
    for (i = 0; i < n && sent_count > 0; i++) {
        double took = t - sent[sent_head];

        sent_head = (sent_head + 1u) % OUTSTANDING;
        sent_count--;
        if (took > current()->echo) {
            current()->echo = took;
        }
        if (last_reply >= 0.0) {
            double gap = t - last_reply;

            if (gap > current()->gap) {
                current()->gap = gap;
            }
            if (gap >= GAP_NOTED) {
                snprintf(line, sizeof(line), "gap %.3f s ended, echo %.3f s", gap, took);
                note(line);
            }
        }
        last_reply = t;
        current()->replies++;
    }
}

/** Send the next echo byte when its time has come. */
static void send_echo(double t, double *next)
{
    char byte = 'e';

    if (t < *next) {
        return;
    }
    *next += ECHO_EVERY;
    if (*next < t) {
        *next = t + ECHO_EVERY;
    }
    if (sent_count < OUTSTANDING && write(echo.in, &byte, 1) == 1) {
        sent[(sent_head + sent_count) % OUTSTANDING] = t;
        sent_count++;
    }
}

/** Give the stream session its next chunk, as much as its pipe takes. */
static void send_stream(double t, double *next)
{
    static char chunk[STREAM_CHUNK];
    ssize_t n;

    if (t < *next) {
        return;
    }
    *next = t + STREAM_EVERY;
    n = write(stream.in, chunk, sizeof(chunk));
    if (n > 0) {
        current()->streamed += (unsigned long long)n;
    } else if (n < 0 && errno == EPIPE) {
        note("stream session lost");
        finish(&stream, 1);
        spawn(&stream, "exec /data/busybox cat > /dev/null", 1, 0);
    }
}

/** Start a login when none runs and its time has come; record one that
 * ended. */
static void tend_login(double t, double *next)
{
    char line[96];
    int status;

    if (login.pid > 0 && waitpid(login.pid, &status, WNOHANG) == login.pid) {
        double took = t - login_started;

        login.pid = 0;
        current()->logins++;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            current()->failed++;
            snprintf(line, sizeof(line), "login failed after %.3f s", took);
            note(line);
        }
        if (took > current()->login) {
            current()->login = took;
        }
        if (took >= GAP_NOTED) {
            snprintf(line, sizeof(line), "login took %.3f s", took);
            note(line);
        }
    }
    if (login.pid == 0 && t >= *next) {
        *next = t + LOGIN_EVERY;
        login_started = t;
        spawn(&login, "echo stall-login", 0, 0);
    }
}

/** Print the phase's figures so far, and how long the oldest echo byte and
 * the running login have waited. */
static void report(double t)
{
    char line[256];
    struct phase *p = current();

    snprintf(line, sizeof(line),
             "%s: %u echoes, longest gap %.3f s, longest echo %.3f s, waiting %.3f s; "
             "%u logins, longest %.3f s, running %.3f s; streamed %llu KiB",
             p->name, p->replies, p->gap, p->echo, sent_count ? t - sent[sent_head] : 0.0,
             p->logins, p->login, login.pid > 0 ? t - login_started : 0.0, p->streamed / 1024u);
    note(line);
}

/** Bind a socket of `type` to `port` of the loopback address, 0 for any
 * free one, and return it with the port bound in `*port`; -1 on failure. */
static int loopback(int type, unsigned *port)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int fd = socket(AF_INET, type, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((unsigned short)*port);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &len) != 0) {
        perror("stall-probe: bind");
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    *port = ntohs(a.sin_port);
    return fd;
}

/** Print a free TCP port, which QEMU then forwards to the guest's SSH, and a
 * free UDP port, for the guest's netconsole. */
static int free_ports(void)
{
    unsigned tcp = 0, udp = 0;
    int a = loopback(SOCK_STREAM, &tcp), b = loopback(SOCK_DGRAM, &udp);

    if (a < 0 || b < 0) {
        return 1;
    }
    printf("%u %u\n", tcp, udp);
    close(a);
    close(b);
    return 0;
}

/** Append the datagrams waiting at the netconsole socket to its file. */
static void take_netconsole(int sock, int file)
{
    char buf[2048];
    ssize_t n;

    while ((n = recv(sock, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
        if (write(file, buf, (size_t)n) != n) {
            break;
        }
    }
}

/** Act on a line of the guest's console: the start of the traffic, a phase,
 * or the end. Returns 1 at the end. */
static int console_line(char *line, int *ready)
{
    static const char prefix[] = "stall-load: ";
    char *cr = strchr(line, '\r'), name[32];

    if (cr != NULL) {
        *cr = '\0';
    }
    if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
        return 0;
    }
    line += sizeof(prefix) - 1;
    if (strcmp(line, "ready") == 0 && !*ready) {
        *ready = 1;
        begin_phase("ready");
        start_echo();
        spawn(&stream, "exec /data/busybox cat > /dev/null", 1, 0);
    } else if (sscanf(line, "phase %31s", name) == 1) {
        begin_phase(name);
    } else if (strncmp(line, "status ", 7) == 0) {
        note(line);
        return 1;
    }
    return 0;
}

/** Read what the console file has gained and act on each whole line.
 * Returns 1 once the guest has printed its status. */
static int follow(int fd, int *ready)
{
    static char line[4096];
    static size_t have;
    char buf[65536];
    ssize_t n, i;

    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                line[have] = '\0';
                have = 0;
                if (console_line(line, ready)) {
                    return 1;
                }
            } else if (have < sizeof(line) - 1) {
                line[have++] = buf[i];
            }
        }
    }
    return 0;
}

/* The settings from the command line. */
static const char *console_path, *netconsole_path;
static unsigned udp;
static pid_t qemu;
static double limit;

/** Read the command line into the settings. Returns -1 to go on, or the
 * status to exit with: -f's, or 2 for a bad line. */
static int options(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "fp:i:c:e:q:t:n:N:")) != -1) {
        switch (c) {
        case 'f':
            return free_ports();
        case 'n':
            udp = (unsigned)atoi(optarg);
            break;
        case 'N':
            netconsole_path = optarg;
            break;
        case 'p':
            port = optarg;
            break;
        case 'i':
            key = optarg;
            break;
        case 'c':
            console_path = optarg;
            break;
        case 'e':
            errors = optarg;
            break;
        case 'q':
            qemu = (pid_t)atol(optarg);
            break;
        case 't':
            limit = atof(optarg);
            break;
        default:
            return 2;
        }
    }
    if (!port || !key || !console_path || !errors || qemu <= 0 || limit <= 0) {
        fprintf(stderr, "usage: stall-probe -p PORT -i KEY -c CONSOLE -e ERRORS -q QEMU_PID "
                        "-t SECONDS [-n UDP_PORT -N NETCONSOLE]\n");
        return 2;
    }
    return -1;
}

/** Follow the console and keep the traffic going until the guest's status,
 * QEMU's exit or the time limit; `sock` and `netfile` are the netconsole's
 * socket and file, -1 for none. */
static void probe(int sock, int netfile)
{
    double next_echo = 0, next_stream = 0, next_login = 0, next_report = REPORT_EVERY;
    int fd = -1, ready = 0, ended = 0;

    while (!ended) {
        struct pollfd p[2] = {{echo.out, POLLIN, 0}, {sock, POLLIN, 0}};
        double t;

        poll(p, 2, 10);
        t = now();
        if (sock >= 0) {
            take_netconsole(sock, netfile);
        }
        if (fd < 0) {
            fd = open(console_path, O_RDONLY);
        }
        if (fd >= 0 && follow(fd, &ready)) {
            ended = 1;
        }
        if (ready) {
            if (echo.out >= 0 && (p[0].revents & (POLLIN | POLLHUP))) {
                read_echo();
            }
            send_echo(t, &next_echo);
            send_stream(t, &next_stream);
            tend_login(t, &next_login);
        }
        if (t >= next_report) {
            next_report = t + REPORT_EVERY;
            report(t);
        }
        if (t >= limit) {
            note("time limit reached");
            ended = 1;
        }
        if (kill(qemu, 0) != 0 && errno == ESRCH) {
            note("qemu has exited");
            ended = 1;
        }
    }
}

int main(int argc, char **argv)
{
    int sock = -1, netfile = -1, rc = options(argc, argv);
    unsigned i;
    struct timespec t0;

    if (rc >= 0) {
        return rc;
    }
    if (udp != 0 && netconsole_path != NULL) {
        sock = loopback(SOCK_DGRAM, &udp);
        netfile = open(netconsole_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (sock < 0 || netfile < 0) {
            perror("stall-probe: netconsole");
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    start = (double)t0.tv_sec + (double)t0.tv_nsec / 1e9;
    begin_phase("boot");
    probe(sock, netfile);
    report(now());
    finish(&echo, 1);
    finish(&stream, 1);
    finish(&login, 1);
    for (i = 0; i < nphases; i++) {
        printf("stall-probe: result: %s: %.1f s, longest gap %.3f s, longest echo %.3f s, "
               "%u echoes; %u logins, longest %.3f s, %u failed; streamed %llu KiB\n",
               phases[i].name, (i + 1 < nphases ? phases[i + 1].begun : now()) - phases[i].begun,
               phases[i].gap, phases[i].echo, phases[i].replies, phases[i].logins, phases[i].login,
               phases[i].failed, phases[i].streamed / 1024u);
    }
    return 0;
}
