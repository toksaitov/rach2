/*
 * tailscale_scenario.c: SSH to a system that runs from RAM, through its
 * userspace Tailscale node, on a tailnet of the case's own
 * (tests/cases/machine.tailscale.json).
 *
 * The guest is the metal kernel with the rach2-tailscale image and a USB
 * stick that keeps the node's identity. It reaches the control server and
 * the relay of the `tailnet` service through QEMU's TCP forwards.
 * A login goes from the client machine to a peer's port on the host, and from
 * that peer through Tailscale to Dropbear. The direct case also reaches the
 * allowed peer through QEMU's host alias and checks the UDP data counters.
 * Port SETUP is QEMU's own forward to Dropbear, used to write the stick and
 * read the guest's log.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The node's directory on the stick, and the log of the guest's services. */
#define VOLUME "/var/lib/rach2-state"
#define STATE  VOLUME "/rach2/tailscale"
#define LOG    "/var/log/services"

/* What the node says in LOG when it starts with the state of the stick. */
#define KEPT "with the identity it had"

/* What a peer's web server answers (tailnet/main.go). */
#define GREETING "hello from the tailnet"

/* Where the guest finds the control server, as the manifest forwards it. */
#define LOGIN_SERVER "https://10.0.2.100:443"

/* The case's local ports, by their index in the manifest. */
enum port { SETUP, CONTROL, RELAY, ADMIN, ALLOWED, DENIED, UDP, PORTS };

/* What the steps share. */
struct ts_case {
    struct net_case u;
    struct net_boot b;
    char port[PORTS][16];
    char key[4096];    /* the private copy of root's key */
    char node[256];    /* the first node, `ID ADDRESS KEY` */
    char boot_id[128]; /* the boot_id last read through the allowed peer */
    unsigned runs;     /* the host tools run, to name their evidence */
    const char *shell; /* the client's script the next login runs in, or NULL */
    int udp;           /* the case requires a direct Tailscale path */
};

/** Give a name of its own to the evidence of a tool run for `what`. */
static const char *evidence(struct ts_case *s, const char *what, char name[64])
{
    snprintf(name, 64, "%02u.%s", ++s->runs, what);
    return name;
}

/** Whether `text`, a run's output that is NULL when the run was lost or not
 * made, has `part`. */
static int has(const char *text, const char *part)
{
    return text != NULL && strstr(text, part) != NULL;
}

/** Whether the run `r` ended by itself with a status other than 0 and both
 * its texts were read, as a refused login's do; a run that was lost, or not
 * made after an earlier failure, did neither. */
static int refused(const struct net_run *r)
{
    return r->end.end == ETUDE_END_EXITED && r->end.value != 0 && r->out != NULL && r->err != NULL;
}

/** Copy the first line of `r`'s standard error, or of its output when that
 * is empty, into `buf` of `size` bytes, to show in a failure. */
static const char *said(const struct net_run *r, char *buf, size_t size)
{
    const char *text = r->err != NULL && r->err[0] != '\0' ? r->err : r->out;

    return net_copy_line(text != NULL ? text + strspn(text, "\r\n") : NULL, buf, size);
}

/** Run `command` as root by QEMU's forward, with the host file `input`, or
 * nothing for NULL, as its standard input. Nothing depends on the host key. */
static void direct(struct ts_case *s, const char *command, const char *input, struct net_run *r)
{
    char name[64];
    char *argv[] = {NET_SSH,          NET_SSH_KEY(s->key), "-T", "-p", s->port[SETUP],
                    "root@127.0.0.1", (char *)command,     NULL};

    net_ssh_input(&s->u, argv, input, evidence(s, "direct", name), r);
}

/** Run `command` as direct does and fail the case, as `what`, unless it
 * exits 0. */
static void set_up(struct ts_case *s, const char *what, const char *command, const char *input)
{
    struct net_run r;
    char line[160];

    direct(s, command, input, &r);
    if (net_ok(&s->u) && !net_exited0(&r))
        net_fail(&s->u, "%s: %s", what, said(&r, line, sizeof(line)));
    net_run_free(&r);
}

/**
 * Run `command` as root through the peer whose port is `to`, by the client
 * machine's shell script s->shell with the SSH command as "$@", or by
 * itself when that is NULL. The client checks the guest's host key against
 * its file `hosts`, or takes it into that file when `fresh` is nonzero.
 */
static void login(struct ts_case *s, enum port to, const char *hosts, int fresh,
                  const char *command, struct net_run *r)
{
    char name[64], file[64];
    char *argv[] = {"ssh",
                    "-F",
                    "/dev/null",
                    "-o",
                    "LogLevel=ERROR",
                    "-o",
                    "HostKeyAlias=guest",
                    "-o",
                    fresh ? "StrictHostKeyChecking=accept-new" : "StrictHostKeyChecking=yes",
                    "-o",
                    file,
                    NET_SSH_KEY(s->key),
                    "-T",
                    "-p",
                    s->port[to],
                    "root@127.0.0.1",
                    (char *)command,
                    NULL};

    snprintf(file, sizeof(file), "UserKnownHostsFile=%s", hosts);
    evidence(s, to == DENIED ? "denied" : "allowed", name);
    if (s->shell != NULL)
        net_ssh_shell(&s->u, argv, s->shell, name, r);
    else
        net_host(&s->u, argv, name, r);
}

/** Wait until Dropbear answers on port `to`. */
static void answered(struct ts_case *s, enum port to)
{
    char *argv[] = {"sshpeer", "wait", s->port[to], NULL};
    struct net_run r;
    char name[64], line[160];

    net_host(&s->u, argv, evidence(s, "answered", name), &r);
    if (net_ok(&s->u) && !net_exited0(&r))
        net_fail(&s->u, "sshpeer: %s", said(&r, line, sizeof(line)));
    net_run_free(&r);
}

/** Give in `r` what the tailnet's admin port answers to `path`, with `url`
 * unless it is NULL; fail the case when it refuses. */
static void ask(struct ts_case *s, const char *path, const char *url, struct net_run *r)
{
    char *argv[] = {"tailnet", "ask", s->port[ADMIN], (char *)path, (char *)url, NULL};
    char name[64], line[160];

    net_host(&s->u, argv, evidence(s, "ask", name), r);
    if (net_ok(&s->u) && !net_exited0(r))
        net_fail(&s->u, "tailnet ask %s: %s", path, said(r, line, sizeof(line)));
}

/** Say whether the first node under test is still the one in s->node, and
 * count the nodes in `*count`. */
static int same_node(struct ts_case *s, unsigned *count)
{
    struct net_run r;
    char line[256];
    int same;

    ask(s, "/nodes", NULL, &r);
    *count = r.out != NULL ? net_count(r.out, " ") : 0;
    same = strcmp(net_copy_line(r.out, line, sizeof(line)), s->node) == 0;
    net_run_free(&r);
    return same;
}

/** Start the tailnet on the case's ports, its files in the evidence. */
static void tailnet(struct ts_case *s, char *ca, char *authkey, size_t size)
{
    char dir[4096], *end;
    char *args[] = {"serve",
                    dir,
                    s->port[CONTROL],
                    s->port[RELAY],
                    s->port[ADMIN],
                    s->port[ALLOWED],
                    s->port[DENIED],
                    s->udp ? s->port[UDP] : NULL,
                    NULL};
    struct etude_case_service *service;
    struct etude_termination ended;

    net_step(&s->u, "tailnet");
    if (net_path(&s->u, "ca.pem", ca, size) == NULL ||
        net_path(&s->u, "authkey", authkey, size) == NULL)
        return;
    snprintf(dir, sizeof(dir), "%s", ca);
    if ((end = strrchr(dir, '/')) == NULL) {
        net_fail(&s->u, "the evidence has no directory");
        return;
    }
    *end = '\0';
    if (etude_service(s->u.c, "tailnet", args, &service, &ended) != ETUDE_OK)
        net_fail(&s->u, "the tailnet did not start");
}

/** Boot the guest for the first time and write on its stick what the owner
 * of a stick writes: the CA, an auth key and the control server's address. */
static void enrol(struct ts_case *s)
{
    const char *type = strcmp(etude_case_architecture(s->u.c), "x86_64") == 0 ? "exfat" : "vfat";
    char ca[4096] = "", authkey[4096] = "", command[512], line[160];
    struct net_run r;

    tailnet(s, ca, authkey, sizeof(ca));
    net_step(&s->u, "boot");
    net_boot(&s->b, &s->u, "guest", 1, NULL);
    net_step(&s->u, "stick");
    answered(s, SETUP);
    if (s->udp) {
        set_up(s, "isolating the IPv4 link", "echo 1 > /proc/sys/net/ipv6/conf/all/disable_ipv6",
               NULL);
    } else {
        set_up(s, "the node's first start",
               "until [ -s " STATE "/ssh/dropbear_rsa_host_key ]; do sleep 1; done", NULL);
    }
    snprintf(command, sizeof(command),
             "tailscale-node stop; until dev=$(findfs LABEL=RACH2); do sleep 1; done; "
             "mount -t %s -o umask=177 \"$dev\" " VOLUME " && mkdir -p " STATE " && cat > " STATE
             "/ca.pem",
             type);
    set_up(s, "writing the CA", command, ca);
    set_up(s, "writing the auth key", "cat > " STATE "/authkey", authkey);
    set_up(s, "writing node.conf",
           "printf 'login-server=" LOGIN_SERVER "\\nhostname=ram\\n' > " STATE
           "/node.conf && sync && tailscale-node start",
           NULL);

    net_step(&s->u, "enrol");
    if (s->udp)
        set_up(s, "enrolling the node",
               "until grep -q 'node: logged in as' " LOG "; do sleep 1; done", NULL);
    else
        answered(s, ALLOWED);
    ask(s, "/nodes", NULL, &r);
    net_copy_line(r.out, s->node, sizeof(s->node));
    net_assert(&s->u, "enrolled", s->node[0] != '\0' && net_count(r.out, " ") == 1,
               "the tailnet's nodes are [%s]", said(&r, line, sizeof(line)));
    net_run_free(&r);
    direct(s, "until grep -q 'node: logged in as' " LOG "; do sleep 1; done; ls " STATE, NULL, &r);
    net_assert(&s->u, "key-removed",
               net_exited0(&r) && has(r.out, "node.conf") && !has(r.out, "authkey"),
               "the auth key is still on the stick");
    net_run_free(&r);
}

/** Read the guest's boot_id through the allowed peer into s->boot_id, the
 * host key checked as login says, and give the last one in `before`. */
static int read_boot_id(struct ts_case *s, const char *hosts, int fresh, char before[128])
{
    struct net_run r;
    int read;

    strcpy(before, s->boot_id);
    login(s, ALLOWED, hosts, fresh, "cat /proc/sys/kernel/random/boot_id", &r);
    net_copy_line(r.out, s->boot_id, sizeof(s->boot_id));
    read = net_ok(&s->u) && net_exited0(&r) && s->boot_id[0] != '\0';
    net_run_free(&r);
    return read;
}

/** The two peers: the one the policy allows gets a shell, and the other's
 * connection is dropped by the guest's own filter. */
static void peers(struct ts_case *s)
{
    struct net_run r;
    char before[128], line[160];
    int read;

    net_step(&s->u, "allowed");
    read = read_boot_id(s, "known", 1, before);
    direct(s, "cat /proc/sys/kernel/random/boot_id", NULL, &r);
    net_copy_line(r.out, line, sizeof(line));
    net_assert(&s->u, "allowed", read && strcmp(line, s->boot_id) == 0,
               "boot_id [%s] through the peer, [%s] in the guest", s->boot_id, line);
    net_run_free(&r);

    net_step(&s->u, "denied");
    login(s, DENIED, "known", 0, "echo IN\"\"SIDE", &r);
    net_assert(&s->u, "denied", refused(&r) && !has(r.out, "INSIDE"),
               "the denied peer logged in, or its login was not tried: %s",
               said(&r, line, sizeof(line)));
    net_run_free(&r);
    direct(s, "grep 'Drop: TCP{100' " LOG, NULL, &r);
    net_assert(&s->u, "filter", net_exited0(&r) && net_count(r.out, "Drop: TCP{100") != 0,
               "the guest's filter dropped nothing");
    net_run_free(&r);
}

/** The guest reaches the allowed peer's web server in both ways a userspace
 * node gives: `tailscale nc`, which ends at the end of its input, so that the
 * input stays open until the answer is there, and the HTTP proxy. */
static void outbound(struct ts_case *s)
{
    struct net_run r;
    char peer[64], command[512], line[160];

    net_step(&s->u, "outbound");
    ask(s, "/peer", NULL, &r);
    net_copy_line(r.out, peer, sizeof(peer));
    net_run_free(&r);
    snprintf(command, sizeof(command),
             "{ printf 'GET / HTTP/1.0\\r\\n\\r\\n'; until grep -q tailnet /tmp/nc; do sleep 1; "
             "done; } | tailscale nc %s 80 > /tmp/nc; tail -n 1 /tmp/nc",
             peer);
    direct(s, command, NULL, &r);
    net_assert(&s->u, "nc", strcmp(net_copy_line(r.out, line, sizeof(line)), GREETING) == 0,
               "tailscale nc gave [%s]", said(&r, line, sizeof(line)));
    net_run_free(&r);
    snprintf(command, sizeof(command), "http_proxy=http://127.0.0.1:1055 wget -q -O - http://%s/",
             peer);
    direct(s, command, NULL, &r);
    net_assert(&s->u, "proxy", strcmp(net_copy_line(r.out, line, sizeof(line)), GREETING) == 0,
               "the proxy gave [%s]", said(&r, line, sizeof(line)));
    net_run_free(&r);
}

/* The bytes of the copy each way, 16 MiB. */
#define COPY_BYTES      16777216
#define COPY_STRING_(n) #n
#define COPY_STRING(n)  COPY_STRING_(n)
#define COPY_LENGTH     COPY_STRING(COPY_BYTES)
#define COPY_TEMP       "f=; trap '[ -z \"$f\" ] || rm -f \"$f\"' EXIT; f=$(mktemp) || exit 1; "
#define COPY_SIZE       "[ \"$(wc -c < \"$f\")\" -eq " COPY_LENGTH " ]"
#define COPY_RANDOM     "head -c " COPY_LENGTH " /dev/urandom > \"$f\" && " COPY_SIZE

/** Say whether the first lines of `a` and `b` begin with the same SHA-256,
 * 64 hexadecimal digits, and give the first in `sum`. */
static int same_sum(const char *a, const char *b, char sum[80])
{
    char other[80];

    net_copy_line(a, sum, 80);
    net_copy_line(b, other, sizeof(other));
    return strlen(sum) >= 64 && strspn(sum, "0123456789abcdef") == 64 &&
           strncmp(sum, other, 64) == 0;
}

/** Give the line after the first of `text`, or NULL when it has none. */
static const char *next_line(const char *text)
{
    const char *end = text != NULL ? strchr(text, '\n') : NULL;

    return end != NULL ? end + 1 : NULL;
}

/**
 * Copy 16 MiB of random bytes each way through the allowed peer and compare
 * the SHA-256 that each end takes. The sending end checks the file size
 * before it sums the file. Only the sums cross the client's console channel.
 */
static void copy(struct ts_case *s)
{
    struct net_run r;
    char sum[80], line[160];

    net_step(&s->u, "copy");
    s->shell = COPY_TEMP COPY_RANDOM " && sha256sum < \"$f\" && \"$@\" < \"$f\"";
    login(s, ALLOWED, "known", 0, "sha256sum", &r);
    net_assert(&s->u, "copy-up", net_exited0(&r) && same_sum(r.out, next_line(r.out), sum),
               "the guest's and the client's sums differ: %s", said(&r, line, sizeof(line)));
    net_run_free(&r);
    s->shell = COPY_TEMP "\"$@\" > \"$f\" && " COPY_SIZE " && sha256sum < \"$f\"";
    login(s, ALLOWED, "known", 0, COPY_TEMP COPY_RANDOM " && sha256sum < \"$f\" >&2 && cat \"$f\"",
          &r);
    s->shell = NULL;
    sum[0] = '\0';
    net_assert(&s->u, "copy-down", net_exited0(&r) && same_sum(r.err, r.out, sum),
               "the guest's sum [%s] is not the client's [%s]",
               net_copy_line(r.err, line, sizeof(line)), sum);
    net_run_free(&r);
}

/* WireGuard data counters from the RAM guest, excluding discovery. */
struct transport {
    uint64_t in_packets, out_packets, in_bytes, out_bytes;
    uint64_t relay_in, relay_out;
};

/** Read the named series of a metrics report, `text` or NULL for none, into
 * `*value`. */
static int metric(const char *text, const char *series, uint64_t *value)
{
    char prefix[96];
    const char *line;

    snprintf(prefix, sizeof(prefix), "\n%s ", series);
    line = text != NULL ? strstr(text, prefix) : NULL;
    return line != NULL && sscanf(line + strlen(prefix), "%" SCNu64, value) == 1;
}

/** Read the direct IPv4 data and DERP packet counters into `*t`. */
static void counters(struct ts_case *s, struct transport *t)
{
    struct net_run r;

    direct(s, "tailscale metrics print", NULL, &r);
    if (net_ok(&s->u) &&
        (!net_exited0(&r) ||
         !metric(r.out, "tailscaled_inbound_packets_total{path=\"direct_ipv4\"}", &t->in_packets) ||
         !metric(r.out, "tailscaled_outbound_packets_total{path=\"direct_ipv4\"}",
                 &t->out_packets) ||
         !metric(r.out, "tailscaled_inbound_bytes_total{path=\"direct_ipv4\"}", &t->in_bytes) ||
         !metric(r.out, "tailscaled_outbound_bytes_total{path=\"direct_ipv4\"}", &t->out_bytes) ||
         !metric(r.out, "tailscaled_inbound_packets_total{path=\"derp\"}", &t->relay_in) ||
         !metric(r.out, "tailscaled_outbound_packets_total{path=\"derp\"}", &t->relay_out)))
        net_fail(&s->u, "the guest did not report its Tailscale data counters");
    net_run_free(&r);
}

/** Find the allowed peer's direct endpoint, establish SSH, and judge the
 * copy against the changes in the guest's WireGuard data counters. */
static void direct_copy(struct ts_case *s)
{
    struct net_run r;
    struct transport before = {0}, after = {0};
    char peer[64], command[128], endpoint[48], line[160];
    int held;

    net_step(&s->u, "direct-before");
    login(s, ALLOWED, "known", 1, "true", &r);
    if (net_ok(&s->u) && !net_exited0(&r))
        net_fail(&s->u, "the allowed peer could not log in: %s", said(&r, line, sizeof(line)));
    net_run_free(&r);
    ask(s, "/stop-relay", NULL, &r);
    net_run_free(&r);
    set_up(s, "waiting for the empty relay map",
           "until tailscale debug derp-map | grep -Fq '\"Regions\": {}'; do sleep 1; done", NULL);
    ask(s, "/peer", NULL, &r);
    net_copy_line(r.out, peer, sizeof(peer));
    net_run_free(&r);
    snprintf(command, sizeof(command), "tailscale ping --c=10 %s", peer);
    snprintf(endpoint, sizeof(endpoint), "via 10.0.2.2:%s ", s->port[UDP]);
    direct(s, command, NULL, &r);
    held = net_exited0(&r) && has(r.out, endpoint);
    net_assert(&s->u, "direct-before", held, "expected %sbut got [%s]", endpoint,
               said(&r, line, sizeof(line)));
    net_run_free(&r);
    if (!held)
        net_fail(&s->u, "the direct path did not come up");
    counters(s, &before);

    copy(s);

    net_step(&s->u, "direct-after");
    counters(s, &after);
    snprintf(command, sizeof(command), "tailscale status | grep -F 'direct 10.0.2.2:%s,'",
             s->port[UDP]);
    direct(s, command, NULL, &r);
    net_assert(&s->u, "direct-after", net_exited0(&r), "the connection is no longer direct");
    net_run_free(&r);
    held = after.in_packets > before.in_packets && after.out_packets > before.out_packets &&
           after.in_bytes >= before.in_bytes && after.in_bytes - before.in_bytes >= COPY_BYTES &&
           after.out_bytes >= before.out_bytes &&
           after.out_bytes - before.out_bytes >= COPY_BYTES && after.relay_in == before.relay_in &&
           after.relay_out == before.relay_out;
    if (held) {
        fprintf(stderr,
                "tailscale: direct udp: received %" PRIu64 " packets (%" PRIu64
                " bytes), sent %" PRIu64 " packets (%" PRIu64 " bytes), no derp data\n",
                after.in_packets - before.in_packets, after.in_bytes - before.in_bytes,
                after.out_packets - before.out_packets, after.out_bytes - before.out_bytes);
    }
    net_assert(&s->u, "direct-data", held,
               "direct UDP packets: in %" PRIu64 ", out %" PRIu64 "; DERP packets: in %" PRIu64
               ", out %" PRIu64,
               after.in_packets >= before.in_packets ? after.in_packets - before.in_packets : 0,
               after.out_packets >= before.out_packets ? after.out_packets - before.out_packets : 0,
               after.relay_in - before.relay_in, after.relay_out - before.relay_out);
}

/** Run `command`, which ends the machine, wait for its end and require it to
 * be `want`. The login may end with the machine, so its exit says nothing. */
static void end_guest(struct ts_case *s, const char *command, enum etude_end want)
{
    struct etude_termination end;
    struct net_run r;

    direct(s, command, NULL, &r);
    net_run_free(&r);
    if (net_ok(&s->u) && (etude_wait_end(s->b.m, &end) != ETUDE_OK || end.end != want))
        net_fail(&s->u, "the guest did not end by `%s`", command);
}

/** Restart the machine, and then the node with the clock at 2001: each time
 * the stick gives it the node and the SSH host key it had. */
static void restarts(struct ts_case *s)
{
    struct net_run r;
    char before[128], line[160];
    unsigned count;
    int read, same;

    net_step(&s->u, "reboot");
    end_guest(s, "reboot", ETUDE_END_RESET);
    net_boot(&s->b, &s->u, "guest", 2, NULL);
    answered(s, ALLOWED);
    read = read_boot_id(s, "known", 0, before);
    same = same_node(s, &count);
    net_assert(&s->u, "reboot", read && strcmp(s->boot_id, before) != 0,
               "no login with the host key it had, or the boot_id is still %s", before);
    net_assert(&s->u, "reboot-node", same && count == 1, "the node is another, of %u", count);

    net_step(&s->u, "clock");
    direct(s,
           "until grep -q '" KEPT "' " LOG "; do sleep 1; done; n=$(grep -c '" KEPT "' " LOG "); "
           "tailscale-node stop; date -s @978307200 > /dev/null; tailscale-node start; "
           "until [ $(grep -c '" KEPT "' " LOG ") -gt $n ]; do sleep 1; done; "
           "grep 'clock: moved from 9783072' " LOG,
           NULL, &r);
    net_assert(&s->u, "clock-moved", net_exited0(&r) && net_count(r.out, "clock: moved") == 1,
               "the node did not move the clock: %s", said(&r, line, sizeof(line)));
    net_run_free(&r);
    answered(s, ALLOWED);
    read = read_boot_id(s, "known", 0, before);
    same = same_node(s, &count);
    net_assert(&s->u, "clock", read && strcmp(s->boot_id, before) == 0 && same && count == 1,
               "the node did not come back as itself after the clock's loss");
}

/** Take the node's state and the host keys off the stick: the machine is
 * then a new node with a new host key, which waits for a person to approve
 * the address on its console. */
static void lost(struct ts_case *s)
{
    struct net_run r;
    char before[128], line[160], url[512] = "", *text;
    unsigned count;
    uint64_t from;
    int same;

    net_step(&s->u, "lost");
    ask(s, "/approvals", NULL, &r);
    net_run_free(&r);
    end_guest(s,
              "kill $(cat /var/run/tailscale/node.pid); "
              "while [ -e /var/run/tailscale/node.pid ]; do sleep 1; done; "
              "rm -rf " STATE "/ssh " STATE "/tailscaled.state; sync; poweroff",
              ETUDE_END_SHUTDOWN);
    net_boot(&s->b, &s->u, "guest", 3, NULL);
    net_wait(&s->b, "to let this machine in, open ");
    from = s->b.at;
    if (net_wait(&s->b, "\n") == ETUDE_OK) {
        text = net_text(&s->b, from, s->b.at);
        net_copy_line(text, url, sizeof(url));
        free(text);
    }
    net_assert(&s->u, "asks", strncmp(url, "https://", 8) == 0, "the console shows [%s]", url);
    ask(s, "/approve", url, &r);
    net_run_free(&r);
    answered(s, ALLOWED);
    same = same_node(s, &count);
    net_assert(&s->u, "new-node", same && count == 2, "the tailnet has %u nodes", count);
    login(s, ALLOWED, "known", 0, "true", &r);
    net_assert(&s->u, "old-key-gone", refused(&r) && has(r.err, "Host key verification failed"),
               "the machine has the host key it lost: %s", said(&r, line, sizeof(line)));
    net_run_free(&r);
    net_assert(&s->u, "new-key", read_boot_id(s, "known.new", 1, before),
               "no login with the new host key");
}

/** Run the case. libetude-case stops the machines and the service on every
 * exit. */
int etude_scenario(struct etude_case *c)
{
    struct ts_case s;
    unsigned i;

    memset(&s, 0, sizeof(s));
    net_case(&s.u, c);
    s.udp = strcmp(etude_case_id(c), "machine.tailscale.direct-copy") == 0;
    for (i = 0; i < PORTS; i++)
        snprintf(s.port[i], sizeof(s.port[i]), "%u", etude_port(c, i));
    net_key(&s.u, "demo-key", s.key, sizeof(s.key));
    enrol(&s);
    if (s.udp) {
        direct_copy(&s);
    } else {
        peers(&s);
        outbound(&s);
        copy(&s);
        restarts(&s);
        lost(&s);
    }
    net_step(&s.u, "power-off");
    end_guest(&s, "poweroff", ETUDE_END_SHUTDOWN);
    net_assert(&s.u, "power-off", 1, "");
    return net_end(&s.u);
}
