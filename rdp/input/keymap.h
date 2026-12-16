/*
 * keymap.h: the keyboard as the RDP server's desktops see it: a client's
 * scan codes as Linux key codes, its input locale as an xkb layout, and the
 * characters of the layouts the memory desktop types in.
 */

#ifndef RDP_INPUT_KEYMAP_H
#define RDP_INPUT_KEYMAP_H

#include <stdint.h>

/* Linux key codes the desktops act on themselves, from linux/input.h. */
#define RDP_KEY_ESC        1
#define RDP_KEY_BACKSPACE  14
#define RDP_KEY_TAB        15
#define RDP_KEY_ENTER      28
#define RDP_KEY_LEFTCTRL   29
#define RDP_KEY_LEFTSHIFT  42
#define RDP_KEY_RIGHTSHIFT 54
#define RDP_KEY_LEFTALT    56
#define RDP_KEY_CAPSLOCK   58
#define RDP_KEY_F5         63
#define RDP_KEY_KPENTER    96
#define RDP_KEY_RIGHTCTRL  97
#define RDP_KEY_RIGHTALT   100
#define RDP_KEY_LEFT       105
#define RDP_KEY_RIGHT      106
#define RDP_KEY_DELETE     111
#define RDP_KEY_LEFTMETA   125
#define RDP_KEY_RIGHTMETA  126
#define RDP_KEY_MAX        255

/**
 * The Linux key code of a scan code of set 1, with the E0 prefix when
 * `extended` and the E1 prefix when `extended1`, or 0 for a key Linux has no
 * code for.
 */
unsigned rdp_scancode_to_key(uint32_t scancode, int extended, int extended1);

/**
 * The xkb layout of a Windows input locale, as "us" or "ru", from its
 * language in the low 16 bits; "us" for one not in the table.
 */
const char *rdp_layout_name(uint32_t locale);

/** Whether the memory desktop has its own table for an xkb layout. */
int rdp_layout_known(const char *layout);

/**
 * The character key `key` types in `layout` with Shift held when `shift`, or
 * 0 for a key that types none. Caps Lock is the caller's: it swaps the case
 * of letters.
 */
uint32_t rdp_key_char(const char *layout, unsigned key, int shift);

#endif
