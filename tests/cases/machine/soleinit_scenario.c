/*
 * soleinit_scenario.c: judge a check that is process 1 of a RAM root of its
 * own, as the cgroup2, devbpf, fuse, containers, overlay, uring and maprace
 * cases have one (tests/cases/machine.cgroup2.json, machine.devbpf.json,
 * machine.fuse.json, machine.containers.json, machine.overlay.json,
 * machine.uring.json and machine.maprace.json).
 *
 * Such a check prints a line as each of its parts passes and powers the
 * machine off after the last. One that fails names what failed on a line of
 * its own and powers the machine off at once.
 */
#include <stdio.h>
#include <string.h>

#include "lifecycle.h"

#define MAX_PARTS 20

/* A case: the start of the line that names a failure, and its parts in
 * order, each an assertion and the line that its pass prints. */
static const struct sole {
    const char *id, *failed;
    struct {
        const char *id, *line;
    } parts[MAX_PARTS];
} soles[] = {
    {"machine.cgroup2.hierarchy",
     "CGROUP2 FAIL: ",
     {{"membership", "cgroup2: membership and manager restart passed"},
      {"delegation", "cgroup2: delegation passed"},
      {"kill", "CGROUP2 OK"}}},
    {"machine.cgroup2.limits",
     "LIMITS FAIL: ",
     {{"pids", "limits: pids passed"},
      {"memory", "limits: memory passed"},
      {"held-victim", "limits: held victim passed"},
      {"cpu", "limits: cpu passed"},
      {"freezer", "LIMITS OK"}}},
    {"machine.cgroup2.reclaim-none",
     "RECLAIM FAIL: ",
     {{"high", "reclaim: high passed"},
      {"low", "reclaim: low passed"},
      {"low-breach", "RECLAIM OK"}}},
    {"machine.cgroup2.reclaim-partition",
     "RECLAIM FAIL: ",
     {{"high", "reclaim: high passed"},
      {"low", "reclaim: low passed"},
      {"low-breach", "RECLAIM OK"}}},
    {"machine.devbpf.devices",
     "DEVBPF FAIL: ",
     {{"refusals", "devbpf: checker refusals passed"},
      {"maps", "devbpf: maps passed"},
      {"packets", "devbpf: packets passed"},
      {"filters", "devbpf: filters passed"},
      {"rule", "devbpf: rule passed"},
      {"replacement", "devbpf: replacement passed"},
      {"child", "devbpf: child passed"},
      {"detach", "DEVBPF OK"}}},
    {"machine.fuse.core",
     "FUSE FAIL: ",
     {{"handshake", "fuse: INIT and reply validation passed"},
      {"transport", "fuse: descriptor passing, owner gate and interprocess I/O passed"},
      {"control-abort", "fuse: descriptor passing, owner gate and interprocess I/O passed"},
      {"signals", "fuse: signals to clients that wait passed"},
      {"aborted-open", "fuse: an open whose look-up a forced unmount ends passed"},
      {"fuseblk", "fuse: fuseblk sends DESTROY at the unmount"},
      {"outlast", "fuse: a look-up that outlasts an unmount ends the mount"},
      {"default-permissions", "fuse: an ordinary user's mount with default_permissions passed"},
      {"daemon-permissions", "fuse: an ordinary user's mount without default_permissions passed"},
      {"writers", "fuse: writers of a bind passed"},
      {"unmount", "FUSE OK"}}},
    {"machine.fuse.cache",
     "FUSE CACHE FAIL: ",
     {{"names", "fuse cache: names, absent names, attributes and links passed"},
      {"dotdot", "fuse cache: .. in the mount passed"},
      {"release", "fuse cache: RELEASE in the background passed"},
      {"pages", "fuse cache: pages, readahead, write-through and mappings passed"},
      {"notifications", "fuse cache: STORE, RETRIEVE, INVAL_INODE, INVAL_ENTRY and DELETE passed"},
      {"readdirplus", "fuse cache: READDIRPLUS and its references passed"},
      {"transfers", "fuse cache: transfers of MAX_PAGES and asynchronous reads passed"},
      {"parallel-lookups", "fuse cache: lookups at once in one directory passed"},
      {"reused-number", "fuse cache: a node number given again passed"},
      {"attributes", "fuse cache: extended attributes passed"},
      {"acls", "fuse cache: ACLs of two users and two namespaces across a change of owner passed"},
      {"files", "fuse cache: O_TMPFILE, the umask and fallocate passed"},
      {"create-flags", "fuse cache: the flags of an open that makes a file passed"},
      {"truncate", "fuse cache: O_TRUNC carried by OPEN passed"},
      {"unmount", "FUSE CACHE OK"}}},
    {"machine.fuse.uring",
     "FUSE RING FAIL: ",
     {{"device", "fuse ring: device integrity and lifetime passed"},
      {"registration", "fuse ring: registrations and revocation passed"},
      {"ring", "fuse ring: ring integrity and lifetime passed"},
      {"unmount", "FUSE RING OK"}}},
    {"machine.fuse.io",
     "FUSE IO FAIL: ",
     {{"splice", "fuse io: requests and replies by splice passed"},
      {"registration", "fuse io: what registration refuses passed"},
      {"passthrough", "fuse io: passthrough to a backing file passed"},
      {"passthrough-mapped", "fuse io: passthrough to a mapped file of a disk passed"},
      {"passthrough-stacked", "fuse io: passthrough to a file that passes through passed"},
      {"depth", "fuse io: a depth past the limit passed"},
      {"writeback", "fuse io: writes kept in pages and written back passed"},
      {"range", "fuse io: sync_file_range sends the pages of its range passed"},
      {"errors", "fuse io: a failed write-back reported once passed"},
      {"one-number", "fuse io: locks of two files of one inode number passed"},
      {"statx", "fuse io: a statx that asks once passed"},
      {"two-names", "fuse io: a failed write-back of a file with one name removed passed"},
      {"direct", "fuse io: direct I/O after a failed write-back passed"},
      {"times", "fuse io: times sent again after a failure passed"},
      {"signals", "fuse io: write-backs under signals and syncfs passed"},
      {"truncation", "fuse io: a truncation of dirty pages passed"},
      {"pressure", "fuse io: the dirty limit and reclaim passed"},
      {"sync-unmount", "fuse io: an unmount beside a syncfs passed"},
      {"death", "fuse io: dirty pages at the daemon's death passed"},
      {"unmount", "FUSE IO OK"}}},
    {"machine.containers.runtime",
     "RUNTIME FAIL: ",
     {{"user", "RUNTIME user: ok"},
      {"capabilities", "RUNTIME capabilities: ok"},
      {"namespaces", "RUNTIME namespaces: ok"},
      {"mounts", "RUNTIME mounts: ok"},
      {"network", "RUNTIME network: ok"},
      {"terminal", "RUNTIME terminal: ok"},
      {"signals", "RUNTIME signals: ok"},
      {"exit", "RUNTIME exit: ok"},
      {"seccomp", "RUNTIME seccomp: ok"},
      {"devices", "RUNTIME devices: ok"},
      {"refused", "RUNTIME refused: ok"},
      {"cleanup", "RUNTIME OK"}}},
    {"machine.overlay.tmpfs",
     "overlay: fail: ",
     {{"lookup", "overlay: merged lookup and listing"},
      {"listing", "overlay: names removed while their directory is listed"},
      {"copy-up", "overlay: copy-up, metadata and shared mapping"},
      {"mapping", "overlay: mappings and a program of the lower layers"},
      {"failed-copy", "overlay: failed copy leaves the lower file visible"},
      {"whiteouts", "overlay: whiteouts across a remount"},
      {"climbs", "overlay: climbs beside a rename stay below their directory"},
      {"unmount", "OVERLAY OK"}}},
    {"machine.overlay.ext2",
     "overlay: fail: ",
     {{"lookup", "overlay: merged lookup and listing"},
      {"listing", "overlay: names removed while their directory is listed"},
      {"copy-up", "overlay: copy-up, metadata and shared mapping"},
      {"mapping", "overlay: mappings and a program of the lower layers"},
      {"failed-copy", "overlay: failed copy leaves the lower file visible"},
      {"whiteouts", "overlay: whiteouts across a remount"},
      {"climbs", "overlay: climbs beside a rename stay below their directory"},
      {"recovery", "overlay: pending whiteout recovered on ext2"},
      {"unmount", "OVERLAY OK"}}},
    {"machine.overlay.ext3",
     "overlay: fail: ",
     {{"lookup", "overlay: merged lookup and listing"},
      {"listing", "overlay: names removed while their directory is listed"},
      {"copy-up", "overlay: copy-up, metadata and shared mapping"},
      {"mapping", "overlay: mappings and a program of the lower layers"},
      {"failed-copy", "overlay: failed copy leaves the lower file visible"},
      {"whiteouts", "overlay: whiteouts across a remount"},
      {"climbs", "overlay: climbs beside a rename stay below their directory"},
      {"recovery", "overlay: pending whiteout recovered on ext3"},
      {"unmount", "OVERLAY OK"}}},
    {"machine.uring.rings",
     "uring: fail: ",
     {{"queues", "uring: queues passed"},
      {"inherited", "uring: inherited ring passed"},
      {"files", "uring: files and registration passed"},
      {"probe", "uring: probe passed"},
      {"asynchronous", "uring: poll, cancel and timeout passed"},
      {"signals", "uring: polls of signals and a timer passed"},
      {"exit", "uring: submitter's exit passed"},
      {"wait-timeout", "uring: wait with a timeout passed"},
      {"memory", "uring: result: pass"}}},
    {"machine.maprace.races",
     "MAPRACE FAIL: ",
     {{"write", "maprace: write passed"},
      {"store", "maprace: store passed"},
      {"truncate", "maprace: truncate passed"},
      {"cut", "maprace: cut passed"},
      {"punch", "maprace: punch passed"},
      {"copy", "maprace: copy passed"},
      {"disk", "maprace: disk passed"},
      {"unlink", "MAPRACE OK"}}},
};

/** Wait for part `i` of `s` in the console past `*at` and report its
 * assertion, whose detail is the check's own line when it failed. */
static void part(struct lc *l, struct etude_case_machine *m, const struct sole *s, size_t i,
                 uint64_t *at)
{
    char why[160] = "";
    int held;

    if (!lc_ok(l))
        return;
    held = lc_wait(l, m, s->parts[i].line, at, NULL);
    if (!held)
        lc_text(l, "guest.1.console", s->failed, 0, why, sizeof(why));
    lc_assert(l, s->parts[i].id, held,
              why[0] != '\0' ? why : "the machine ended before this part did");
}

/** Keep the guest's FUSE transport measurements in the scenario log. */
static void fuse_ring_figures(struct lc *l)
{
    static const char *const keys[] = {
        "fuse ring: device 4096 bytes: ", "fuse ring: device 131072 bytes: ",
        "fuse ring: device daemon: ",     "fuse ring: ring 4096 bytes: ",
        "fuse ring: ring 131072 bytes: ", "fuse ring: ring daemon: "};
    char values[256];
    size_t i;

    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (lc_text(l, "guest.1.console", keys[i], 0, values, sizeof(values)))
            fprintf(stderr, "%s%s\n", keys[i], values);
    }
}

/** Run the case's check in QEMU. libetude-case stops the machine on every
 * exit. */
int etude_scenario(struct etude_case *c)
{
    const char *ids[MAX_PARTS + 2] = {NULL};
    const struct sole *s = soles;
    struct etude_termination end;
    struct etude_case_machine *guest;
    struct lc l;
    uint64_t at = 0;
    size_t i, n = 0;

    while (strcmp(s->id, etude_case_id(c)) != 0)
        if (++s == soles + sizeof(soles) / sizeof(soles[0])) {
            fprintf(stderr, "soleinit_scenario: %s: no such case\n", etude_case_id(c));
            return 2;
        }
    while (n < MAX_PARTS && s->parts[n].id != NULL) {
        ids[n] = s->parts[n].id;
        n++;
    }
    ids[n] = "power-off";
    lc_begin(&l, c, ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL && lc_step(&l, "check")) {
        for (i = 0; i < n; i++)
            part(&l, guest, s, i, &at);
        if (lc_ok(&l) && lc_end(&l, guest, &end))
            lc_assert(&l, "power-off", end.end == ETUDE_END_SHUTDOWN,
                      "the machine did not power off");
        if (strcmp(s->id, "machine.fuse.uring") == 0)
            fuse_ring_figures(&l);
    }
    return lc_finish(&l);
}
