/* encfail.c: a shim for LD_PRELOAD in rdpd's environment, which makes the
 * GPU's encoder fail while /run/encfail/now is there. The call goes to the
 * driver all the same; a letter in /run/encfail/count tells each apart: F
 * refused by the shim, e by the driver, a dot for a picture coded. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

/** vaEndPicture of libva, with a status of 1, VA_STATUS_ERROR_OPERATION_FAILED,
 * in place of the driver's own while the file is there. */
int vaEndPicture(void *display, unsigned context)
{
    static int (*next)(void *, unsigned);
    int fails, rc, fd;

    if (!next)
        next = (int (*)(void *, unsigned))dlsym(RTLD_NEXT, "vaEndPicture");
    fails = access("/run/encfail/now", F_OK) == 0;
    rc = next(display, context);
    fd = open("/run/encfail/count", O_WRONLY | O_APPEND);
    if (fd >= 0) {
        if (write(fd, fails ? "F" : rc ? "e" : ".", 1) != 1)
            rc = rc ? rc : 1;
        close(fd);
    }
    return fails ? 1 : rc;
}
