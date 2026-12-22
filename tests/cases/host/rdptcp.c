/*
 * rdptcp.c: the RDP server's cases over TCP and UDP, as the case
 * host.rdp.tcp. Each assertion is a case of tests/system/rdp/tcp/cases.sh,
 * which starts rdpd on the loopback and drives it with a FreeRDP client; its
 * pass is that case's.
 *
 * The script's waits end with what they wait for or with the process they
 * wait on, RDP_PATIENT being set, so that the bounds of the case are etude's
 * alone. The four cases that only root can run are not among them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native.h"

#ifndef _WIN32
/* The cases, by their names in the script; an assertion has a dash where the
 * name has an underscore. */
static const char *const cases[] = {
    "login",
    "keyboard_pointer",
    "unicode",
    "layouts",
    "clipboard",
    "clipboard_ways",
    "sound",
    "microphone",
    "resize",
    "codecs",
    "encoder_return",
    "widths",
    "backlog",
    "slow_link",
    "skipped_frames",
    "round_trip_spikes",
    "suspended_acks",
    "reconnect_automatic",
    "reconnect_ordinary",
    "replaced",
    "logout",
    "connection_killed",
    "wrong_password",
    "unknown_user",
    "revoked",
    "account_made_again",
    "credentials_open",
    "certificate_refused",
    "certificate_trusted",
    "ntlm_clients",
    "screen_permission",
    "udp_transports",
    "udp_declined",
    "udp_refused",
    "udp_lost_before",
    "udp_lost_after",
    "udp_path_change",
    "udp_loss",
    "udp_avc_declined",
    "udp_idle",
    "udp_choice",
};

static struct native_case test;

/** Copy what the script said of the case it ran last, its first line of
 * output, into `why` of `size` bytes. */
static void verdict(char *why, size_t size)
{
    char name[40], path[4096];
    unsigned char *text;
    size_t n;

    snprintf(why, size, "the script said nothing");
    snprintf(name, sizeof(name), "command-%u.out", test.commands);
    if (native_path(path, test.work, name) || (text = native_read(path, &n)) == NULL)
        return;
    if (n != 0)
        snprintf(why, size, "%.*s", (int)strcspn((char *)text, "\r\n"), (char *)text);
    free(text);
}

/** Run the cases one after another, each with a directory of the case's work
 * directory as its scratch. */
int main(void)
{
    char script[4096], bin[4096], id[64], why[200], *p;
    size_t i;

    if (native_begin(&test, "host.rdp.tcp"))
        return 2;
    if (native_tool(&test, script, "tests/system/rdp/cases.sh") || native_tool(&test, bin, "rdp") ||
        setenv("RDP_BIN", bin, 1) != 0 || setenv("TMPDIR", test.work, 1) != 0 ||
        setenv("RDP_PATIENT", "1", 1) != 0)
        return 2;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *argv[] = {"/bin/sh", script, cases[i], NULL};
        int rc = native_run(&test, argv);

        verdict(why, sizeof(why));
        snprintf(id, sizeof(id), "%s", cases[i]);
        while ((p = strchr(id, '_')) != NULL)
            *p = '-';
        native_assert(&test, id, rc == 0 && strncmp(why, "rdp-tcp: pass: ", 15) == 0, why);
        printf("@etude 1 progress cases %u\n", (unsigned)i + 1);
    }
    return native_end(&test);
}
#else
/** Refuse a host that the server does not build on. */
int main(void)
{
    fprintf(stderr, "rdptcp: the RDP server's cases run on Linux\n");
    return 1;
}
#endif
