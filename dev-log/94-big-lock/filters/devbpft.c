/* devbpft.c: tests/cases/machine/devbpf_guest.c as init, which powers off by
 * itself; its lines begin with `devbpf`. */
#define main devbpf_main
#include "tests/cases/machine/devbpf_guest.c"
#undef main
#include "setup.h"

int main(int argc, char **argv)
{
    if (argc == 1) {
        setup();
        dprintf(1, "devbpft: begun\n");
    }
    return devbpf_main(argc, argv);
}
