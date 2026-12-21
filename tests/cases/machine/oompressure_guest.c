/* Run the memory pressure fixture as init or as one SSH session. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096u
#define MIB  (1024u * 1024u)

#define CLIENT_KEY     "/tmp/oom-key"
#define CLIENT_PUBLIC  "/root/.ssh/authorized_keys"
#define SERVER_PIDFILE "/tmp/oom-server.pid"

static pid_t supervisor, children[3];

/** End the workers and reap them on every supervisor exit path. */
static void cleanup(void)
{
    size_t i;

    for (i = 0; i < 3; i++) {
        if (children[i] != 0) {
            kill(children[i], SIGKILL);
            while (waitpid(children[i], NULL, 0) == -1 && errno == EINTR) {
            }
        }
    }
}

/** End the fixture role if a required step failed. */
static void require(int ok, const char *what)
{
    if (!ok) {
        dprintf(STDERR_FILENO, "oompressure: %s: %s\n", what, strerror(errno));
        if (getpid() == supervisor) {
            exit(1);
        }
        _exit(1);
    }
}

/** Write an adjustment as root, before a worker drops its credentials. */
static void adjust(const char *value)
{
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);
    size_t n = strlen(value);

    require(fd >= 0 && write(fd, value, n) == (ssize_t)n && close(fd) == 0, "set adjustment");
}

/** Read a decimal proc file whose whole content is one number. */
static long score(pid_t pid, const char *name)
{
    char path[80], text[32], *end;
    long value;
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%ld/%s", (long)pid, name);
    fd = open(path, O_RDONLY);
    require(fd >= 0, path);
    n = read(fd, text, sizeof(text) - 1);
    require(n > 0 && close(fd) == 0, path);
    text[n] = '\0';
    value = strtol(text, &end, 10);
    require(end != text && strcmp(end, "\n") == 0, path);
    return value;
}

/** Read a named counter in /proc/vmstat. */
static unsigned long vmstat(const char *name)
{
    char key[80];
    unsigned long value;
    FILE *fp = fopen("/proc/vmstat", "r");

    require(fp != NULL, "open vmstat");
    while (fscanf(fp, "%79s %lu", key, &value) == 2) {
        if (strcmp(key, name) == 0) {
            require(fclose(fp) == 0, "close vmstat");
            return value;
        }
    }
    fclose(fp);
    require(0, name);
    return 0;
}

/** Reserve `bytes` of anonymous memory, in 4 KiB pages on both kernels. */
static volatile unsigned char *mapping(size_t bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    require(p != MAP_FAILED && madvise(p, bytes, MADV_NOHUGEPAGE) == 0, "map pages");
    return p;
}

/** Back `bytes` with separate frames and leave those frames in the process. */
static void fill(size_t bytes)
{
    volatile unsigned char *p = mapping(bytes);
    size_t i;

    for (i = 0; i < bytes; i += PAGE) {
        p[i] = 1;
    }
}

/** Make an unprivileged worker with the given OOM adjustment. */
static void identity(uid_t uid, const char *value)
{
    adjust(value);
    require(setgid(uid) == 0 && setuid(uid) == 0 && getuid() == uid, "drop credentials");
}

/** An unprivileged worker cannot lower the adjustment set by root. */
static void check_floor(void)
{
    int fd;

    require(prctl(PR_SET_DUMPABLE, 1) == 0, "restore ownership of proc files");
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    require(fd >= 0 && write(fd, "-1000", 5) == -1 && errno == EACCES && close(fd) == 0,
            "enforce the privileged adjustment floor");
}

/** Commit memory under `uid`, then hold it until the control pipe closes. */
static pid_t holder(uid_t uid, const char *value, size_t bytes, int go[2], int ready[2])
{
    pid_t pid = fork();
    char mark;

    require(pid >= 0, "fork holder");
    if (pid == 0) {
        close(go[1]);
        close(ready[0]);
        identity(uid, value);
        if (uid == 1001) {
            check_floor();
        }
        fill(bytes);
        require(write(ready[1], "r", 1) == 1 && close(ready[1]) == 0, "holder ready");
        require(read(go[0], &mark, 1) == 0, "holder released");
        _exit(0);
    }
    return pid;
}

/** Return the managed memory, in bytes. */
static size_t managed(void)
{
    struct sysinfo info;

    require(sysinfo(&info) == 0 && info.mem_unit == 1, "read managed bytes");
    return info.totalram;
}

/**
 * Fill memory as the second user, after 12 MiB, page by page until the
 * kernel counts the kill of a victim, then let the fill go and fork once.
 * Below the min watermark each fault reclaims for itself, and at the
 * worker's floor in the reserve it is refused and waits for reclaim, which
 * with nothing left to give has the OOM killer end the space with the
 * highest adjustment, as Linux's direct reclaim does (`mem_balance`,
 * `mem_oom_fault`, mm/pressure.c). The worker alone fills, so that no
 * other process meets the shortage first: below the min watermark a fault
 * of any process from user mode, root's too, has a victim chosen, and the
 * SSH server takes many as the session starts. The free count is no sign
 * of the kill, since the worker takes the victim's frames as they come
 * back, so the kernel's count is read every 16 pages. A system call refused
 * a frame waits for reclaim and runs again as a fault does
 * (`mem_call_wait`), so none fails at the reserve to be tried. As memory
 * runs out reclaim takes the worker's own text and read-only data, which each
 * read of the count needs again: the kernel must have counted pages of the
 * boot root that came back, or it takes each of them for progress and may
 * end no process.
 */
static pid_t faulting(int go[2], int ready[2])
{
    pid_t pid = fork();
    volatile unsigned char *p;
    unsigned long kills, back;
    size_t bytes, i;
    char byte;
    int status;

    require(pid >= 0, "fork pressure worker");
    if (pid != 0) {
        return pid;
    }
    close(go[1]);
    close(ready[0]);
    identity(1002, "0");
    fill(12 * MIB);
    bytes = managed();
    p = mapping(bytes);
    kills = vmstat("oom_kill");
    back = vmstat("workingset_refault_file");
    require(write(ready[1], "r", 1) == 1 && close(ready[1]) == 0, "pressure worker ready");
    require(read(go[0], &byte, 1) == 1, "start pressure faults");
    for (i = 0; i < bytes && (i % (16 * PAGE) != 0 || vmstat("oom_kill") == kills); i += PAGE) {
        p[i] = 1;
    }
    require(i != 0 && i < bytes && vmstat("oom_kill") == kills + 1, "fault until a victim ends");
    require(vmstat("workingset_refault_file") > back, "count the file pages read back");
    require(munmap((void *)p, bytes) == 0, "let the fill go");
    pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    require(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, "fork after the kill");
    _exit(0);
}

/** Read the ready byte of each of the three workers from `fd`, whose
 * writers are the workers alone, each until it has written its byte: a
 * worker that fails first closes its end, so the read comes short. */
static void three_ready(int fd)
{
    char bytes[3];
    size_t got = 0;
    ssize_t n = 1;

    while (got < sizeof(bytes) && n > 0) {
        n = read(fd, bytes + got, sizeof(bytes) - got);
        got += n > 0 ? (size_t)n : 0;
    }
    errno = n < 0 ? errno : EPIPE;
    require(got == sizeof(bytes) && close(fd) == 0, "three workers ready");
}

/** Reap a worker and return its wait status. */
static int reap(size_t index)
{
    int status;
    pid_t pid = children[index];

    require(waitpid(pid, &status, 0) == pid, "reap worker");
    children[index] = 0;
    return status;
}

/** Run both users' workers on the open SSH connection and report the result. */
static void pressure(void)
{
    int ready[2], hold[2], go[2], status;
    unsigned long kills;
    pid_t victim;

    supervisor = getpid();
    require(getuid() == 0 && atexit(cleanup) == 0, "prepare pressure workers");
    adjust("-1000");
    require(score(1, "oom_score_adj") == 1000 && score(1, "oom_score") == 0, "protect init");
    kills = vmstat("oom_kill");
    require(pipe(ready) == 0 && pipe(hold) == 0 && pipe(go) == 0, "make control pipes");
    children[0] = victim = holder(1001, "950", 6 * MIB, hold, ready);
    children[1] = holder(1002, "-1000", 8 * MIB, hold, ready);
    children[2] = faulting(go, ready);
    require(close(ready[1]) == 0, "leave the workers the ready pipe's writing");
    three_ready(ready[0]);
    require(score(victim, "oom_score_adj") == 950 && score(children[1], "oom_score") == 0 &&
                score(victim, "oom_score") > score(children[2], "oom_score"),
            "rank workers by adjustment");
    require(write(go[1], "g", 1) == 1, "let worker fault");
    require(reap(2) == 0, "survive the faults that end the victim");
    status = reap(0);
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "kill adjusted worker");
    require(waitpid(children[1], &status, WNOHANG) == 0 && kill(1, 0) == 0, "keep protected tasks");
    require(vmstat("oom_kill") == kills + 1, "count one victim");
    printf("oompressure: victim %ld, 1 oom kill\n", (long)victim);
    puts("OOMPRESSURE OK");
}

/** Generate a client key on the RAM root and install its public half. */
static void client_key(void)
{
    int pair[2], status;
    char line[256] = "";
    pid_t keygen;
    FILE *input, *pub;

    require(pipe(pair) == 0, "make key pipe");
    keygen = fork();
    require(keygen >= 0, "fork key generator");
    if (keygen == 0) {
        require(dup2(pair[1], STDOUT_FILENO) >= 0, "redirect public key");
        close(pair[0]);
        close(pair[1]);
        execl("/bin/dropbearmulti", "dropbearmulti", "dropbearkey", "-t", "ed25519", "-f",
              CLIENT_KEY, NULL);
        require(0, "start key generator");
    }
    close(pair[1]);
    input = fdopen(pair[0], "r");
    require(input != NULL, "read public key");
    while (fgets(line, sizeof(line), input) != NULL) {
        if (strncmp(line, "ssh-ed25519 ", 12) == 0) {
            break;
        }
    }
    require(strncmp(line, "ssh-ed25519 ", 12) == 0 && fclose(input) == 0 &&
                waitpid(keygen, &status, 0) == keygen && status == 0,
            "generate public key");
    pub = fopen(CLIENT_PUBLIC, "w");
    require(pub != NULL && fputs(line, pub) >= 0 && fclose(pub) == 0, "install public key");
}

/** Connect a Dropbear client to the test's listener on the guest loopback. */
static pid_t ssh_client(void)
{
    pid_t client = fork();

    require(client >= 0, "fork ssh client");
    if (client == 0) {
        adjust("-1000");
        execl("/bin/dropbearmulti", "dropbearmulti", "dbclient", "-y", "-y", "-T", "-p", "2222",
              "-i", CLIENT_KEY, "root@127.0.0.1", "pressure", NULL);
        require(0, "start ssh client");
    }
    return client;
}

/** Start Dropbear on loopback and wait for the pid file it creates after
 * listening. No external port or key is needed by the case. */
static pid_t ssh_server(void)
{
    pid_t server = fork();

    require(server >= 0, "fork ssh server");
    if (server == 0) {
        adjust("-1000");
        execl("/bin/dropbearmulti", "dropbearmulti", "dropbear", "-F", "-R", "-s", "-p",
              "127.0.0.1:2222", "-P", SERVER_PIDFILE, NULL);
        require(0, "start ssh server");
    }
    while (access(SERVER_PIDFILE, F_OK) != 0) {
        require(errno == ENOENT && waitpid(server, NULL, WNOHANG) == 0, "wait for ssh listener");
        sched_yield();
    }
    return server;
}

/** Keep process 1 alive while a single SSH command runs across loopback. */
static void boot(void)
{
    int status;
    pid_t client, server;

    adjust("1000");
    client_key();
    server = ssh_server();
    puts("oompressure: ready");
    fflush(stdout);
    client = ssh_client();
    require(waitpid(client, &status, 0) == client, "reap ssh client");
    kill(server, SIGTERM);
    waitpid(server, NULL, 0);
    unlink(SERVER_PIDFILE);
    unlink(CLIENT_KEY);
    unlink(CLIENT_PUBLIC);
    printf("oompressure: ssh status %d\n", status);
    fflush(stdout);
    for (;;) {
        pause();
    }
}

/** Boot as init, or run the pressure case as the shell of an SSH command. */
int main(int argc, char **argv)
{
    if (getpid() == 1) {
        boot();
    }
    require(argc == 3 && strcmp(argv[1], "-c") == 0 && strcmp(argv[2], "pressure") == 0,
            "expected pressure command");
    pressure();
    return 0;
}
