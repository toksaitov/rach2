/*
 * cpufreq.c: the lowest and highest rate an Intel processor states in its
 * registers, shown in /sys as Linux's cpufreq shows them. The kernel sets no
 * rate, so every file is read-only and there is no governor.
 */

#include "cpufreq.h"

#include "kcpu.h"

#include "../../fs/cpuinfo.h"
#include "../../fs/synthfs.h"
#include "../../fs/sysfs.h"
#include "../../klog.h"
#include "../../lib/kstd.h"
#include "../../lib/kstring.h"
#include "../../proc/percpu.h"

/* The registers, by the names of Intel's manual, volume 4. */
#define MSR_PLATFORM_INFO     0x0CEu /* 15:8 the ratio without turbo, 47:40 the lowest */
#define MSR_IA32_MISC_ENABLE  0x1A0u /* bit 38: turbo is off */
#define MSR_TURBO_RATIO_LIMIT 0x1ADu /* 7:0 the ratio with one core busy */

#define RATIO_KHZ 100000u /* the unit of a ratio from Sandy Bridge on */

/* The files of a policy; a file's `arg` is the processor << 8 | FILE_*. */
#define FILE_MAX 0
#define FILE_MIN 1
#define FILE_CUR 2
#define FILE_CPU 3

static struct cpufreq_rates rates;

int cpufreq_read(uint32_t tsc_khz, struct cpufreq_rates *r)
{
    uint32_t a, b, c, d, base, low, turbo;
    uint64_t info, limit, misc;

    kcpu_id(0, &a, &b, &c, &d);
    if (a < 1u || b != 0x756E6547u || d != 0x49656E69u || c != 0x6C65746Eu) {
        return 0; /* not GenuineIntel */
    }
    kcpu_id(1, &a, 0, &c, &d);
    if ((a >> 8 & 0xFu) != 6u || (c & 0x80000000u) || !(d & 0x20u) ||
        kcpu_rdmsr_safe(MSR_PLATFORM_INFO, &info) != 0) {
        return 0; /* another family, a guest, or no such register */
    }
    base = ((uint32_t)info >> 8 & 0xFFu) * RATIO_KHZ;
    low = ((uint32_t)(info >> 32) >> 8 & 0xFFu) * RATIO_KHZ;
    if (low == 0 || base < low ||
        (base > tsc_khz ? base - tsc_khz : tsc_khz - base) > tsc_khz / 100u) {
        return 0;
    }
    r->min = low;
    r->max = base;
    if (kcpu_rdmsr_safe(MSR_IA32_MISC_ENABLE, &misc) == 0 && !((uint32_t)(misc >> 32) & 0x40u) &&
        kcpu_rdmsr_safe(MSR_TURBO_RATIO_LIMIT, &limit) == 0) {
        turbo = ((uint32_t)limit & 0xFFu) * RATIO_KHZ;
        if (turbo > base) {
            r->max = turbo;
        }
    }
    return 1;
}

/** A policy's file `arg`: a number and a newline. The present rate is the
 * TSC's, which "cpu MHz" of /proc/cpuinfo gives too. */
static int32_t cpufreq_show(void *obj, int arg, char *buf, uint32_t cap)
{
    char text[16];
    uint32_t value, len;
    int file = arg & 0xFF;

    (void)obj;
    value = file == FILE_MAX   ? rates.max
            : file == FILE_MIN ? rates.min
            : file == FILE_CUR ? cpuinfo_tsc_khz()
                               : (uint32_t)arg >> 8;
    (void)k_itoa((int)value, text, sizeof(text) - 1u, 10, false);
    len = (uint32_t)k_strlen(text);
    text[len++] = '\n';
    k_memcpy(buf, text, len < cap ? len : cap);
    return (int32_t)len;
}

/** Make processor `cpu`'s policy below `dir` and the link to it; 0 or
 * -errno. */
static int cpufreq_policy(int dir, int cpu)
{
    static const struct {
        struct sysfs_attr attr;
        int file;
    } files[] = {{{"affected_cpus", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_CPU},
                 {{"cpuinfo_max_freq", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_MAX},
                 {{"cpuinfo_min_freq", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_MIN},
                 {{"related_cpus", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_CPU},
                 {{"scaling_cur_freq", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_CUR},
                 {{"scaling_max_freq", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_MAX},
                 {{"scaling_min_freq", 0444u | SYSFS_SHOW_FREE, cpufreq_show, NULL}, FILE_MIN}};
    char name[SYSFS_NAME_MAX];
    int policy, rc;
    unsigned int i;

    k_memcpy(name, "policy", 6);
    (void)k_itoa(cpu, name + 6, sizeof(name) - 6, 10, false);
    policy = sysfs_add_dir(dir, name);
    if (policy < 0) {
        return policy;
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        rc = sysfs_add_attr(policy, &files[i].attr, NULL, cpu << 8 | files[i].file);
        if (rc < 0) {
            sysfs_remove(policy);
            return rc;
        }
    }
    rc = sysfs_add_link(sysfs_anchor(SYSFS_CPUN, cpu), "cpufreq", policy);
    if (rc < 0) {
        sysfs_remove(policy);
        return rc;
    }
    return 0;
}

void cpufreq_start(void)
{
    int dir, cpu, rc;

    if (!cpufreq_read(cpuinfo_tsc_khz(), &rates)) {
        return;
    }
    dir = sysfs_add_dir(sysfs_anchor(SYSFS_CPU, 0), "cpufreq");
    if (dir < 0) {
        klog(KLOG_WARN, "cpufreq", "failed: /sys/devices/system/cpu/cpufreq not made: %d", dir);
        return;
    }
    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        if (cpu_table[cpu].online && (rc = cpufreq_policy(dir, cpu)) != 0) {
            klog(KLOG_WARN, "cpufreq", "failed: policy%d not made: %d", cpu, rc);
        }
    }
    klog(KLOG_DEBUG, "cpufreq", "rates: %u to %u kHz", rates.min, rates.max);
}
