/*
 * kernel/drivers/keyboard_decode.c — pure PS/2 scancode-set-1 translation.
 *
 * Deliberately free of ANY hardware dependency (no io.h, no port access): this
 * translation unit is compiled into BOTH the kernel and the host test suite
 * (tests/kernel/test_keyboard.c), so the exact table the kernel uses is the
 * table the host suite verifies — no second copy to drift (rule 3). The
 * privileged mechanism (reading port 0x60, EOI, the IRQ gate) lives in
 * keyboard.c and is proven only in QEMU.
 *
 * US QWERTY, scancode set 1 (the set the 8042 controller delivers by default,
 * and what QEMU's PS/2 model emits). Indexed by MAKE code 0x00-0x7F. Entries
 * that produce no character (modifiers, function keys, Esc, unmapped) are 0.
 */

#include "keyboard.h"

/* Unshifted make-code -> ASCII. */
static const char kbd_map_unshifted[128] = {
    /* 0x00 */ 0,    0,    '1',  '2',  '3',  '4',  '5',  '6',
    /* 0x08 */ '7',  '8',  '9',  '0',  '-',  '=',  '\b', '\t',
    /* 0x10 */ 'q',  'w',  'e',  'r',  't',  'y',  'u',  'i',
    /* 0x18 */ 'o',  'p',  '[',  ']',  '\n', 0,    'a',  's',
    /* 0x20 */ 'd',  'f',  'g',  'h',  'j',  'k',  'l',  ';',
    /* 0x28 */ '\'', '`',  0,    '\\', 'z',  'x',  'c',  'v',
    /* 0x30 */ 'b',  'n',  'm',  ',',  '.',  '/',  0,    '*',
    /* 0x38 */ 0,    ' ',  0,    0,    0,    0,    0,    0,
    /* 0x40..0x7F: function/keypad/navigation keys — no ASCII here */
};

/* Shifted make-code -> ASCII (shift held). */
static const char kbd_map_shifted[128] = {
    /* 0x00 */ 0,    0,    '!',  '@',  '#',  '$',  '%',  '^',
    /* 0x08 */ '&',  '*',  '(',  ')',  '_',  '+',  '\b', '\t',
    /* 0x10 */ 'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',
    /* 0x18 */ 'O',  'P',  '{',  '}',  '\n', 0,    'A',  'S',
    /* 0x20 */ 'D',  'F',  'G',  'H',  'J',  'K',  'L',  ':',
    /* 0x28 */ '"',  '~',  0,    '|',  'Z',  'X',  'C',  'V',
    /* 0x30 */ 'B',  'N',  'M',  '<',  '>',  '?',  0,    '*',
    /* 0x38 */ 0,    ' ',  0,    0,    0,    0,    0,    0,
};

char keyboard_decode_scancode(uint8_t make, uint32_t modifiers)
{
    if (make >= 128) {
        return 0; /* break codes / out of range never translate here */
    }
    return (modifiers & 1) ? kbd_map_shifted[make] : kbd_map_unshifted[make];
}

uint32_t keyboard_update_shift(uint32_t modifiers, uint8_t scancode)
{
    switch (scancode) {
        case 0x2A: /* left shift, make */
        case 0x36: /* right shift, make */
            return modifiers | 1;
        case 0xAA: /* left shift, break (0x2A | 0x80) */
        case 0xB6: /* right shift, break (0x36 | 0x80) */
            return modifiers & ~1;
        case 0x1D: /* left ctrl, make */
            return modifiers | 2;
        case 0x9D: /* left ctrl, break */
            return modifiers & ~2;
        case 0x38: /* left alt, make */
            return modifiers | 4;
        case 0xB8: /* left alt, break */
            return modifiers & ~4;
        case 0x5B: /* left GUI (Windows key), make */
            return modifiers | 8;
        case 0xDB: /* left GUI, break */
            return modifiers & ~8;
        default:
            return modifiers;
    }
}
