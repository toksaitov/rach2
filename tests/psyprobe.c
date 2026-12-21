/**
 * psyprobe: the ACPI battery and AC adapter of the acpi suite's SSDT
 * (tests/cases/machine/acpi_battery.asl) as Linux's power_supply class gives
 * them to upower: their files under /sys/class/power_supply, and the uevents
 * of each change on NETLINK_KOBJECT_UEVENT.
 *
 * The probe reads the files of AC and BAT0 and requires the SSDT's figures
 * in Linux's units and words: an adapter online, a battery charging with 20
 * of 25 Wh left of its design's 41.44. It binds a uevent socket, then fires
 * the SSDT's methods through /proc/acpi/call one at a time and waits for
 * the uevents each must give: \RUNP unplugs the adapter, a "change" of AC
 * offline and of BAT0 discharging; \RPLG plugs it in and notifies the
 * battery alone, a "change" of AC online and of BAT0 charging; \RWRN wears
 * the battery, a "change" of its full charge; \ROUT takes it out, a
 * "remove" after which BAT0 is gone; \RINS puts it back, an "add"; \RDRN
 * drains it with no Notify, a "change" of its capacity that only the
 * kernel's refresh of every minute sends. It prints "PSYPROBE EVENT
 * ACTION@DEVPATH" for each uevent of the class and "PSYPROBE OK" at the end,
 * and exits 0; a failure prints "PSYPROBE FAIL: what" and exits 1.
 * Freestanding; direct system calls (probe.h).
 */

#include "probe.h"

#define O_RDONLY 0
#define O_WRONLY 1

#define AF_NETLINK             16
#define SOCK_DGRAM             2
#define NETLINK_KOBJECT_UEVENT 15

#define CLASS "/sys/class/power_supply/"

/* The device paths of the SSDT's supplies, as a uevent's DEVPATH gives them. */
#define AC_PATH  "/devices/LNXSYSTM:00/LNXSYBUS:00/ACPI0003:00/power_supply/AC"
#define BAT_PATH "/devices/LNXSYSTM:00/LNXSYBUS:00/PNP0C0A:00/power_supply/BAT0"

struct sockaddr_nl {
    unsigned short nl_family;
    unsigned short nl_pad;
    unsigned int nl_pid;
    unsigned int nl_groups;
};

/* The uevent socket, bound before the first call. */
static long sock = -1;

/** End the process with `status`; it does not return. */
static __attribute__((noreturn)) void sys_exit(int status)
{
    syscall1(SYS_EXIT, (long)status);
    __builtin_unreachable();
}

/** Say that `what` failed, with `detail`, and exit 1. */
static __attribute__((noreturn)) void fail(const char *what, const char *detail)
{
    probe_line("PSYPROBE FAIL: ", what, detail);
    sys_exit(1);
}

/** Clear `n` bytes at `p`, through a volatile pointer so that the compiler
 * makes no call to memset. */
static void clear(void *p, unsigned long n)
{
    volatile unsigned char *b = (volatile unsigned char *)p;

    while (n-- > 0) {
        *b++ = 0;
    }
}

/** The length of the string `s`. */
static long str_len(const char *s)
{
    long n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/** Whether `s` begins with `prefix`. */
static int starts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

/** Whether the strings `a` and `b` are the same. */
static int same(const char *a, const char *b)
{
    return starts(a, b) && starts(b, a);
}

/** The path CLASS `file`, in a buffer of the probe's. */
static const char *class_path(const char *file)
{
    static char path[128];
    long n = str_len(CLASS), i;

    for (i = 0; i < n; i++) {
        path[i] = CLASS[i];
    }
    for (i = 0; file[i] != '\0' && n + i < (long)sizeof(path) - 1; i++) {
        path[n + i] = file[i];
    }
    path[n + i] = '\0';
    return path;
}

/** Read the file `file` below CLASS into `buf` of `cap` bytes, as a string:
 * its length, or a negated errno. */
static long read_file(const char *file, char *buf, long cap)
{
    long fd = syscall3(SYS_OPEN, (long)class_path(file), O_RDONLY, 0), n;

    if (fd < 0) {
        return fd;
    }
    n = syscall3(SYS_READ, fd, (long)buf, cap - 1);
    syscall1(SYS_CLOSE, fd);
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

/** Require the file `file` below CLASS to read as `want` and a newline. */
static void expect(const char *file, const char *want)
{
    char got[96];
    long n = read_file(file, got, sizeof(got)), w = str_len(want);

    if (n != w + 1 || got[w] != '\n') {
        fail(file, n < 0 ? ": did not read" : ": not one line");
    }
    got[w] = '\0';
    if (!same(got, want)) {
        probe_line("PSYPROBE: ", file, got);
        fail(file, ": another value");
    }
}

/**
 * Fire `method` of the SSDT through /proc/acpi/call, which must take the
 * request whole, and read its result from a second open: 0x0, as a method
 * with no Return gives it.
 */
static void call(const char *method)
{
    char got[64];
    long n, fd = syscall3(SYS_OPEN, (long)"/proc/acpi/call", O_WRONLY, 0);

    if (fd < 0) {
        fail(method, ": /proc/acpi/call did not open to write");
    }
    n = syscall3(SYS_WRITE, fd, (long)method, str_len(method));
    syscall1(SYS_CLOSE, fd);
    if (n != str_len(method)) {
        fail(method, ": the call was refused");
    }
    fd = syscall3(SYS_OPEN, (long)"/proc/acpi/call", O_RDONLY, 0);
    if (fd < 0) {
        fail(method, ": /proc/acpi/call did not open to read");
    }
    clear(got, sizeof(got));
    n = syscall3(SYS_READ, fd, (long)got, sizeof(got) - 1);
    syscall1(SYS_CLOSE, fd);
    if (n <= 0 || !same(got, "0x0")) {
        fail(method, ": the call's result is not 0x0");
    }
    probe_line("PSYPROBE: called ", method, 0);
}

/** Whether the uevent `msg` of `n` bytes holds the variable `var`, a whole
 * NUL-ended string. */
static int msg_has(const char *msg, long n, const char *var)
{
    long at = 0;

    while (at < n) {
        if (same(msg + at, var)) {
            return 1;
        }
        at += str_len(msg + at) + 1;
    }
    return 0;
}

/** Bind the uevent socket to the kernel's group. */
static void listen_uevents(void)
{
    struct sockaddr_nl sa;

    sock = syscall3(SYS_SOCKET, AF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);
    if (sock < 0) {
        fail("socket of NETLINK_KOBJECT_UEVENT", 0);
    }
    sa.nl_family = AF_NETLINK;
    sa.nl_pad = 0;
    sa.nl_pid = 0;
    sa.nl_groups = 1;
    if (syscall3(SYS_BIND, sock, (long)&sa, sizeof(sa)) != 0) {
        fail("bind of a uevent socket", 0);
    }
}

/**
 * Wait for the uevent `head`, ACTION@DEVPATH, of the class that holds
 * `var`, and NULL for any, skipping the others the class sends, which a
 * refresh between the calls may add. Each uevent of the class is printed.
 */
static void await(const char *head, const char *var)
{
    static char msg[4096];
    long n;

    for (;;) {
        n = syscall6(SYS_RECVFROM, sock, (long)msg, sizeof(msg) - 1, 0, 0, 0);
        if (n < 0) {
            fail("recvfrom of a uevent", 0);
        }
        msg[n] = '\0';
        if (!msg_has(msg, n, "SUBSYSTEM=power_supply")) {
            continue;
        }
        probe_line("PSYPROBE EVENT ", msg, 0);
        if (same(msg, head) && (var == 0 || msg_has(msg, n, var))) {
            return;
        }
    }
}

/** The files of the boot's adapter and battery: the SSDT's figures in
 * Linux's units, micro-watts, micro-watt-hours and micro-volts. */
static void files(void)
{
    expect("AC/type", "Mains");
    expect("AC/online", "1");
    expect("BAT0/type", "Battery");
    expect("BAT0/present", "1");
    expect("BAT0/status", "Charging");
    expect("BAT0/technology", "Li-ion");
    expect("BAT0/cycle_count", "342");
    expect("BAT0/voltage_min_design", "10800000");
    expect("BAT0/voltage_now", "11100000");
    expect("BAT0/power_now", "5000000");
    expect("BAT0/energy_full_design", "41440000");
    expect("BAT0/energy_full", "25000000");
    expect("BAT0/energy_now", "20000000");
    expect("BAT0/capacity", "80");
    expect("BAT0/capacity_level", "Normal");
    expect("BAT0/model_name", "L13L4A61");
    expect("BAT0/manufacturer", "SANYO");
    expect("BAT0/serial_number", "1234");
    probe_line("PSYPROBE: the files read as the SSDT's figures", 0, 0);
}

/** The uevent files, which udev reads at its start: each supply's name and
 * type, and the battery's figures. */
static void uevent_files(void)
{
    char text[1024];

    if (read_file("AC/uevent", text, sizeof(text)) <= 0 ||
        !starts(text, "POWER_SUPPLY_NAME=AC\nPOWER_SUPPLY_TYPE=Mains\nPOWER_SUPPLY_ONLINE=1\n")) {
        fail("AC/uevent", ": other variables");
    }
    if (read_file("BAT0/uevent", text, sizeof(text)) <= 0 ||
        !starts(text, "POWER_SUPPLY_NAME=BAT0\nPOWER_SUPPLY_TYPE=Battery\n"
                      "POWER_SUPPLY_STATUS=Charging\nPOWER_SUPPLY_PRESENT=1\n")) {
        fail("BAT0/uevent", ": other variables");
    }
}

/** The adapter unplugged and plugged in again. */
static void plug(void)
{
    call("\\RUNP");
    await("change@" AC_PATH, "POWER_SUPPLY_ONLINE=0");
    await("change@" BAT_PATH, "POWER_SUPPLY_STATUS=Discharging");
    expect("AC/online", "0");
    expect("BAT0/status", "Discharging");
    expect("BAT0/power_now", "10000000");
    call("\\RPLG");
    await("change@" AC_PATH, "POWER_SUPPLY_ONLINE=1");
    await("change@" BAT_PATH, "POWER_SUPPLY_STATUS=Charging");
    expect("AC/online", "1");
    expect("BAT0/status", "Charging");
}

/** The battery worn, taken out and put back. */
static void slot(void)
{
    char text[16];

    call("\\RWRN");
    await("change@" BAT_PATH, "POWER_SUPPLY_ENERGY_FULL=24000000");
    expect("BAT0/energy_full", "24000000");
    expect("BAT0/capacity", "83");
    call("\\ROUT");
    await("remove@" BAT_PATH, 0);
    if (read_file("BAT0/present", text, sizeof(text)) >= 0) {
        fail("BAT0", ": still there after its battery was taken out");
    }
    call("\\RINS");
    await("add@" BAT_PATH, "POWER_SUPPLY_PRESENT=1");
    expect("BAT0/present", "1");
    expect("BAT0/energy_full", "24000000");
}

/** The battery drained with no Notify: the refresh's uevent, within a
 * minute. */
static void refresh(void)
{
    call("\\RDRN");
    await("change@" BAT_PATH, "POWER_SUPPLY_CAPACITY=75");
    expect("BAT0/energy_now", "18000000");
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Read the files, then fire each change and wait for its uevents; `_start`
 * calls it with the initial stack. */
void probe_main(unsigned long *sp)
{
    (void)sp;
    files();
    uevent_files();
    listen_uevents();
    plug();
    slot();
    refresh();
    probe_line("PSYPROBE OK", 0, 0);
    sys_exit(0);
}
