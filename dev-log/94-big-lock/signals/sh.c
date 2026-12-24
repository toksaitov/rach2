/* sh.c: `sh -c "exit N"` and `sh -c "read x; exit N"`, all the shell the test
 * programs ask for. */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *s = argc > 2 ? argv[2] : "";
    char c = 0;

    if (strncmp(s, "read x; ", 8) == 0) {
        while (c != '\n' && read(0, &c, 1) == 1) {
        }
        s += 8;
    }
    return strncmp(s, "exit ", 5) == 0 ? atoi(s + 5) : 126;
}
