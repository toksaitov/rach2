/*
 * desktops_scenario.c: the scenarios of tests/cases/machine.desktops.json, a
 * session of each desktop of vendor/gnu/desktops, the switch between them
 * and their inventory, each case a boot of its own. Until they are written,
 * each case fails as not yet run.
 */
#include "netcase.h"

/**
 * Run the case of `c`, which fails: its scenario is not yet written.
 */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;

    net_case(&u, c);
    net_fail(&u, "desktops: %s: not yet", etude_case_id(c));
    return net_end(&u);
}
