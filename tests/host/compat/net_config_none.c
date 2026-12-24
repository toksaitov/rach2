/* The lock of the network's configuration (network/net.h) for a host test of
 * one thread: a take of the held lock, which in one thread could never end,
 * stops the test with a trap, as does the release of a free one. */
#include "../../../rach2/sys/network/net.h"

static int held;

/** Take the lock, which must be free. */
void net_config_lock(void)
{
    if (held) {
        __builtin_trap();
    }
    held = 1;
}

/** Take the lock if it is free. */
int net_config_trylock(void)
{
    if (held) {
        return 0;
    }
    held = 1;
    return 1;
}

/** Give the lock back; it must be held. */
void net_config_unlock(void)
{
    if (!held) {
        __builtin_trap();
    }
    held = 0;
}
