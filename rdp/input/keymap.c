/*
 * keymap.c: scan codes to Linux key codes, Windows input locales to xkb
 * layouts, and the characters of the US, Russian and Kyrgyz layouts, which
 * follow xkb's `us`, `ru` and `kg` symbols.
 */

#include <string.h>

#include "keymap.h"

/** A scan code with the E0 prefix and the Linux key it is. */
struct extended_key {
    uint8_t scancode;
    uint8_t key;
};

static const struct extended_key extended_keys[] = {
    {0x1c, 96},  /* keypad Enter */
    {0x1d, 97},  /* right Ctrl */
    {0x35, 98},  /* keypad / */
    {0x37, 99},  /* Print Screen */
    {0x38, 100}, /* right Alt, AltGr */
    {0x46, 119}, /* Ctrl+Break, as Pause */
    {0x47, 102}, /* Home */
    {0x48, 103}, /* Up */
    {0x49, 104}, /* Page Up */
    {0x4b, 105}, /* Left */
    {0x4d, 106}, /* Right */
    {0x4f, 107}, /* End */
    {0x50, 108}, /* Down */
    {0x51, 109}, /* Page Down */
    {0x52, 110}, /* Insert */
    {0x53, 111}, /* Delete */
    {0x5b, 125}, /* left Windows */
    {0x5c, 126}, /* right Windows */
    {0x5d, 127}, /* Menu */
    {0x5e, 116}, /* Power */
    {0x5f, 142}, /* Sleep */
    {0x20, 113}, /* Mute */
    {0x2e, 114}, /* Volume Down */
    {0x30, 115}, /* Volume Up */
};

/** Set 1 without a prefix: the same number in Linux up to F12, then the
 * keys of Japanese and Korean keyboards. */
unsigned rdp_scancode_to_key(uint32_t scancode, int extended, int extended1)
{
    size_t i;

    if (extended1)
        return scancode == 0x1d ? 119 : 0; /* Pause */
    if (extended) {
        for (i = 0; i < sizeof(extended_keys) / sizeof(extended_keys[0]); i++)
            if (extended_keys[i].scancode == scancode)
                return extended_keys[i].key;
        return 0;
    }
    if (scancode >= 1 && scancode <= 0x58)
        return scancode == 0x54 ? 99 : scancode; /* Alt+Print Screen */
    switch (scancode) {
    case 0x70:
        return 93; /* Katakana/Hiragana */
    case 0x73:
        return 89; /* Ro */
    case 0x79:
        return 92; /* Henkan */
    case 0x7b:
        return 94; /* Muhenkan */
    case 0x7d:
        return 124; /* Yen */
    case 0x71:
        return 122; /* Hangeul */
    case 0x72:
        return 123; /* Hanja */
    default:
        return 0;
    }
}

/** A Windows language and its xkb layout. */
struct locale_layout {
    uint16_t langid;
    const char *layout;
};

static const struct locale_layout locales[] = {
    {0x0409, "us"},  {0x0809, "gb"}, {0x0419, "ru"}, {0x0440, "kg"}, {0x0422, "ua"}, {0x0423, "by"},
    {0x043f, "kz"},  {0x0443, "uz"}, {0x0428, "tj"}, {0x0442, "tm"}, {0x0450, "mn"}, {0x0407, "de"},
    {0x040c, "fr"},  {0x0410, "it"}, {0x0c0a, "es"}, {0x040a, "es"}, {0x0415, "pl"}, {0x041f, "tr"},
    {0x0405, "cz"},  {0x041b, "sk"}, {0x040e, "hu"}, {0x0416, "br"}, {0x0816, "pt"}, {0x0413, "nl"},
    {0x041d, "se"},  {0x0414, "no"}, {0x0406, "dk"}, {0x040b, "fi"}, {0x0408, "gr"}, {0x040d, "il"},
    {0x0401, "ara"}, {0x0411, "jp"}, {0x0412, "kr"}, {0x0804, "cn"}, {0x0404, "tw"}, {0x0418, "ro"},
    {0x0402, "bg"},  {0x041a, "hr"}, {0x0424, "si"}, {0x0c1a, "rs"}, {0x0425, "ee"}, {0x0426, "lv"},
    {0x0427, "lt"},  {0x0437, "ge"}, {0x042b, "am"}, {0x042c, "az"}, {0x0807, "ch"}, {0x080c, "be"},
    {0x0c0c, "ca"},  {0x1009, "ca"},
};

/** The layout of the locale's language. */
const char *rdp_layout_name(uint32_t locale)
{
    uint16_t lang = (uint16_t)(locale & 0xffff);
    size_t i;

    for (i = 0; i < sizeof(locales) / sizeof(locales[0]); i++)
        if (locales[i].langid == lang)
            return locales[i].layout;
    return "us";
}

/* The characters of the keys from 1 up to Space, unshifted and shifted. */
#define KEYS 58

static const uint16_t us_keys[KEYS][2] = {
    [2] = {'1', '!'},  [3] = {'2', '@'},   [4] = {'3', '#'},  [5] = {'4', '$'},  [6] = {'5', '%'},
    [7] = {'6', '^'},  [8] = {'7', '&'},   [9] = {'8', '*'},  [10] = {'9', '('}, [11] = {'0', ')'},
    [12] = {'-', '_'}, [13] = {'=', '+'},  [16] = {'q', 'Q'}, [17] = {'w', 'W'}, [18] = {'e', 'E'},
    [19] = {'r', 'R'}, [20] = {'t', 'T'},  [21] = {'y', 'Y'}, [22] = {'u', 'U'}, [23] = {'i', 'I'},
    [24] = {'o', 'O'}, [25] = {'p', 'P'},  [26] = {'[', '{'}, [27] = {']', '}'}, [30] = {'a', 'A'},
    [31] = {'s', 'S'}, [32] = {'d', 'D'},  [33] = {'f', 'F'}, [34] = {'g', 'G'}, [35] = {'h', 'H'},
    [36] = {'j', 'J'}, [37] = {'k', 'K'},  [38] = {'l', 'L'}, [39] = {';', ':'}, [40] = {'\'', '"'},
    [41] = {'`', '~'}, [43] = {'\\', '|'}, [44] = {'z', 'Z'}, [45] = {'x', 'X'}, [46] = {'c', 'C'},
    [47] = {'v', 'V'}, [48] = {'b', 'B'},  [49] = {'n', 'N'}, [50] = {'m', 'M'}, [51] = {',', '<'},
    [52] = {'.', '>'}, [53] = {'/', '?'},  [57] = {' ', ' '},
};

static const uint16_t ru_keys[KEYS][2] = {
    [2] = {'1', '!'},      [3] = {'2', '"'},      [4] = {'3', 0x2116},   [5] = {'4', ';'},
    [6] = {'5', '%'},      [7] = {'6', ':'},      [8] = {'7', '?'},      [9] = {'8', '*'},
    [10] = {'9', '('},     [11] = {'0', ')'},     [12] = {'-', '_'},     [13] = {'=', '+'},
    [16] = {0x439, 0x419}, [17] = {0x446, 0x426}, [18] = {0x443, 0x423}, [19] = {0x43a, 0x41a},
    [20] = {0x435, 0x415}, [21] = {0x43d, 0x41d}, [22] = {0x433, 0x413}, [23] = {0x448, 0x428},
    [24] = {0x449, 0x429}, [25] = {0x437, 0x417}, [26] = {0x445, 0x425}, [27] = {0x44a, 0x42a},
    [30] = {0x444, 0x424}, [31] = {0x44b, 0x42b}, [32] = {0x432, 0x412}, [33] = {0x430, 0x410},
    [34] = {0x43f, 0x41f}, [35] = {0x440, 0x420}, [36] = {0x43e, 0x41e}, [37] = {0x43b, 0x41b},
    [38] = {0x434, 0x414}, [39] = {0x436, 0x416}, [40] = {0x44d, 0x42d}, [41] = {0x451, 0x401},
    [43] = {'\\', '/'},    [44] = {0x44f, 0x42f}, [45] = {0x447, 0x427}, [46] = {0x441, 0x421},
    [47] = {0x43c, 0x41c}, [48] = {0x438, 0x418}, [49] = {0x442, 0x422}, [50] = {0x44c, 0x42c},
    [51] = {0x431, 0x411}, [52] = {0x44e, 0x42e}, [53] = {'.', ','},     [57] = {' ', ' '},
};

/** The character of a key in a layout's table. */
uint32_t rdp_key_char(const char *layout, unsigned key, int shift)
{
    const uint16_t (*table)[2] = us_keys;
    int kg = strcmp(layout, "kg") == 0;

    if (kg || strcmp(layout, "ru") == 0)
        table = ru_keys;
    if (key >= KEYS)
        return 0;
    if (kg) {
        /* Kyrgyz is Russian with these three keys. */
        if (key == 12)
            return shift ? 0x4e8 : 0x4e9; /* the minus key: O with a bar */
        if (key == 13)
            return shift ? 0x4a2 : 0x4a3; /* the equals key: En with a descender */
        if (key == 43)
            return shift ? 0x4ae : 0x4af; /* the backslash key: straight U */
    }
    return table[key][shift ? 1 : 0];
}

/** Whether rdp_key_char() has the layout's own table. */
int rdp_layout_known(const char *layout)
{
    return strcmp(layout, "us") == 0 || strcmp(layout, "ru") == 0 || strcmp(layout, "kg") == 0;
}
