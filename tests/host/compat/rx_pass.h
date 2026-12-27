/* The bracket a driver's receive gives its frames in (`ethernet_rx_begin`), as
 * the host tests of the drivers check it: each frame inside a pass, and each
 * pass ended. The test's `ethernet_rx` calls `rx_pass_frame`. */
#ifndef RACH2_HOST_RX_PASS_H
#define RACH2_HOST_RX_PASS_H

static int rx_pass_open;                      /* inside a pass */
static unsigned rx_pass_ended, rx_pass_stray; /* passes ended, frames outside one */

/** Begin a pass, or go on with the one begun. */
void ethernet_rx_begin(void)
{
    rx_pass_open = 1;
}

/** End the pass, if one is open. */
void ethernet_rx_end(void)
{
    rx_pass_ended += rx_pass_open != 0;
    rx_pass_open = 0;
}

/** Count a frame given outside a pass. */
static void rx_pass_frame(void)
{
    rx_pass_stray += !rx_pass_open;
}

/** Whether every frame so far came inside a pass, and each pass has ended. */
static int rx_pass_kept(void)
{
    return rx_pass_ended > 0 && !rx_pass_open && rx_pass_stray == 0;
}

#endif
