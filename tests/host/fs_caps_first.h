/* Filesystem capabilities and ID maps in initial-namespace tests. */
#ifndef FS_CAPS_FIRST_H
#define FS_CAPS_FIRST_H

#include "proc/ns.h"

/** Word `i` of the permitted set of `p` in the first user namespace, as
 * `cap_word` gives it: the stored set once a call changed it
 * (`caps_own`), and before that every capability for effective uid 0 and
 * none for another. */
uint32_t cap_word(const process_t *p, uint32_t i)
{
    if (i > 1) {
        return 0;
    }
    if (p->caps_own) {
        return p->cap_prm[i];
    }
    return p->euid == 0 ? CAP_FULL_WORD(i) : 0u;
}

/** A word of the effective set, as `cap_eff_word` gives it in the first
 * user namespace (`proc_cap_eff`). */
uint32_t cap_eff_word(const process_t *p, uint32_t i)
{
    return i < 2 ? proc_cap_eff(p, i) : 0u;
}

/** Test one effective capability in the initial namespace. */
int cap_holds(const process_t *p, uint32_t cap)
{
    return cap <= CAP_LAST_CAP && (cap_eff_word(p, cap >> 5) & (1u << (cap & 31u)));
}

/** Whether the first user namespace maps the ids; it maps every one. */
int ns_ids_mapped(const struct userns *ns, uint32_t uid, uint32_t gid)
{
    (void)ns;
    (void)uid;
    (void)gid;
    return 1;
}

/** The kernel id `kid` itself, which the first user namespace maps. */
uint32_t ns_uid_from_kernel(const struct userns *ns, uint32_t kid)
{
    (void)ns;
    return kid;
}

/** The first user namespace maps every kernel user ID. */
int ns_uid_mapped(const struct userns *ns, uint32_t uid)
{
    (void)ns;
    (void)uid;
    return 1;
}

#endif
