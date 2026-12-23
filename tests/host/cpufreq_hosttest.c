/**
 * cpufreq_hosttest.c: the rates of /sys/devices/system/cpu/cpufreq
 * (`rach2/sys/arch/x86/cpufreq.c`), over a modelled `cpuid`, three MSRs and
 * a registry of /sys that keeps the names it is given.
 *
 * Rows: a processor without turbo, one with turbo, and the same with turbo
 * off in IA32_MISC_ENABLE; no rates for another vendor, a guest, a register
 * that faults, a ratio that is not the TSC's and a processor without a TSC
 * rate; and the files, their texts and the links of two processors, with
 * the policy taken away when its link cannot be made. Prints each failure;
 * the exit status is the number of failed checks.
 *
 * host-deps: rach2/sys/lib/kstd.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 */

#include "../../rach2/sys/arch/x86/cpufreq.c"

extern int printf(const char *fmt, ...);
extern int strcmp(const char *a, const char *b);

static int fails;

/** Count and print a failure when `cond` is false; `what` says what held. */
#define CHECK(cond, what)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/* The modelled processor. */
static uint32_t vendor_ebx, leaf1_ecx, tsc;
static uint64_t msr_info, msr_limit, msr_misc;
static int no_info;

struct percpu cpu_table[NR_CPUS];

/** `cpuid` leaves 0 and 1: GenuineIntel by default, family 6 with MSRs. */
void kcpu_id(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a = leaf ? 0x40651u : 1u;
    if (b) {
        *b = vendor_ebx;
    }
    *c = leaf ? leaf1_ecx : 0x6C65746Eu;
    *d = leaf ? 0x20u : 0x49656E69u;
}

/** `rdmsr` of the three registers; the first faults under `no_info`. */
int kcpu_rdmsr_safe(uint32_t msr, uint64_t *value)
{
    if (msr == 0xCEu && no_info) {
        return -1;
    }
    *value = msr == 0xCEu ? msr_info : msr == 0x1ADu ? msr_limit : msr == 0x1A0u ? msr_misc : 0;
    return 0;
}

/** The model's TSC rate. */
uint32_t cpuinfo_tsc_khz(void)
{
    return tsc;
}

/* The registry: an entry's handle is its place, from 1. */
static struct {
    int parent, arg, target;
    char name[SYSFS_NAME_MAX];
    const struct sysfs_attr *attr;
} nodes[64];
static int nnodes, refuse_links;

/** Note an entry; its handle. */
static int add(int parent, const char *name)
{
    nnodes++;
    nodes[nnodes].parent = parent;
    k_strncpy(nodes[nnodes].name, name, SYSFS_NAME_MAX - 1);
    nodes[nnodes].attr = NULL;
    nodes[nnodes].target = 0;
    return nnodes;
}

/** 1000 for the processors' directory, 1001 and up for a processor's. */
int sysfs_anchor(int node, int key)
{
    return node == SYSFS_CPU ? 1000 : 1001 + key;
}

/** Note a directory. */
int sysfs_add_dir(int parent, const char *name)
{
    return add(parent, name);
}

/** Note a file with its table entry and argument. */
int sysfs_add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg)
{
    int h = add(parent, attr->name);

    (void)obj;
    nodes[h].attr = attr;
    nodes[h].arg = arg;
    return h;
}

/** Note a link, or refuse it under `refuse_links`. */
int sysfs_add_link(int parent, const char *name, int target)
{
    int h;

    if (refuse_links) {
        return -28;
    }
    h = add(parent, name);
    nodes[h].target = target;
    return h;
}

/** Forget an entry and those below it. */
void sysfs_remove(int handle)
{
    int i;

    for (i = 1; i <= nnodes; i++) {
        if (i == handle || nodes[i].parent == handle) {
            nodes[i].parent = 0;
        }
    }
}

/** The kernel's log, dropped. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** The entry `name` below `parent`, or 0. */
static int find(int parent, const char *name)
{
    int i;

    for (i = 1; i <= nnodes; i++) {
        if (nodes[i].parent == parent && !strcmp(nodes[i].name, name)) {
            return i;
        }
    }
    return 0;
}

/** Whether the file `name` of the directory `dir` reads `want`. */
static int reads(int dir, const char *name, const char *want)
{
    char text[32];
    int h = find(dir, name);
    int32_t n;

    if (!h || !nodes[h].attr || nodes[h].attr->mode != 0444u || nodes[h].attr->store) {
        return 0;
    }
    n = nodes[h].attr->show(NULL, nodes[h].arg, text, sizeof(text) - 1);
    text[n] = '\0';
    return !strcmp(text, want);
}

/** An i3-4030U: 1.9 GHz, 800 MHz at the lowest, no turbo, two processors. */
static void reset(void)
{
    vendor_ebx = 0x756E6547u;
    leaf1_ecx = 0;
    tsc = 1895612u;
    msr_info = (uint64_t)8 << 40 | 19u << 8;
    msr_limit = 0;
    msr_misc = 0;
    no_info = 0;
    nnodes = refuse_links = 0;
    k_memset(cpu_table, 0, sizeof(cpu_table));
    cpu_table[0].online = cpu_table[2].online = 1;
}

/** Run the rows. */
int main(void)
{
    struct cpufreq_rates r;
    int dir, policy;

    reset();
    CHECK(cpufreq_read(tsc, &r) && r.min == 800000u && r.max == 1900000u, "no turbo");
    msr_limit = 0x1717171Bu;
    CHECK(cpufreq_read(tsc, &r) && r.max == 2700000u, "turbo's highest ratio");
    msr_misc = (uint64_t)1 << 38;
    CHECK(cpufreq_read(tsc, &r) && r.max == 1900000u, "turbo turned off");

    reset();
    r.max = 7;
    vendor_ebx = 0x68747541u;
    CHECK(!cpufreq_read(tsc, &r) && r.max == 7, "another vendor states none");
    reset();
    leaf1_ecx = 0x80000000u;
    CHECK(!cpufreq_read(tsc, &r), "a guest states none");
    reset();
    no_info = 1;
    CHECK(!cpufreq_read(tsc, &r), "a register that faults");
    reset();
    CHECK(!cpufreq_read(2533000u, &r), "a ratio that is not the TSC's");
    CHECK(!cpufreq_read(0, &r), "no TSC rate");
    msr_info = 19u << 8;
    CHECK(!cpufreq_read(tsc, &r), "no lowest ratio");

    reset();
    cpufreq_start();
    dir = find(1000, "cpufreq");
    policy = find(dir, "policy2");
    CHECK(dir && policy && !find(dir, "policy1"), "a policy for each processor online");
    CHECK(reads(policy, "cpuinfo_max_freq", "1900000\n") &&
              reads(policy, "cpuinfo_min_freq", "800000\n") &&
              reads(policy, "scaling_max_freq", "1900000\n") &&
              reads(policy, "scaling_min_freq", "800000\n") &&
              reads(policy, "scaling_cur_freq", "1895612\n"),
          "the rates in kHz");
    CHECK(reads(policy, "affected_cpus", "2\n") && reads(policy, "related_cpus", "2\n"),
          "a policy's one processor");
    CHECK(nodes[find(1003, "cpufreq")].target == policy &&
              nodes[find(1001, "cpufreq")].target == find(dir, "policy0"),
          "each processor's link leads to its policy");

    reset();
    refuse_links = 1;
    cpufreq_start();
    CHECK(!find(find(1000, "cpufreq"), "policy0"), "no policy without its link");

    reset();
    leaf1_ecx = 0x80000000u;
    cpufreq_start();
    CHECK(nnodes == 0, "no directory without rates");
    printf("cpufreq_hosttest: %s\n", fails ? "failed" : "OK");
    return fails;
}
