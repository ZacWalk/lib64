#ifndef LIB64_KEYBOARD_H
#define LIB64_KEYBOARD_H

/* lib64 by Zac Walker
 *
 * The C64's keyboard: its keys by name, where each one sits in the keyboard matrix c64_machine_set_key and
 * c64_machine_queue_key press (machine.h), and the key that types a character. Which host key stands for which C64 key
 * is the host's choice; this is the C64's half of that mapping.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* A place in the keyboard matrix: row 0-7 CIA1's port A line, column 0-7 its port B line. */
typedef struct c64_key_position
{
	uint8_t row;
	uint8_t col;
} c64_key_position;

/* The C64's keys, by their legends. The 64 keys of the matrix come a row at a time, so each one's value is its row * 8
   plus its column. Then come the keys a host keyboard has that the C64 types with its left shift held: cursor up and
   left, F2, F4, F6, F8 and INST. RESTORE is no key of the matrix but a line of its own, which c64_machine_press_restore
   pulses. */
typedef enum c64_key
{
	/* clang-format off */
	C64_KEY_INST_DEL,  C64_KEY_RETURN,    C64_KEY_CURSOR_RIGHT, C64_KEY_F7,       C64_KEY_F1,          C64_KEY_F3,
	C64_KEY_F5,        C64_KEY_CURSOR_DOWN,
	C64_KEY_DIGIT_3,   C64_KEY_W,         C64_KEY_A,            C64_KEY_DIGIT_4,  C64_KEY_Z,           C64_KEY_S,
	C64_KEY_E,         C64_KEY_LEFT_SHIFT,
	C64_KEY_DIGIT_5,   C64_KEY_R,         C64_KEY_D,            C64_KEY_DIGIT_6,  C64_KEY_C,           C64_KEY_F,
	C64_KEY_T,         C64_KEY_X,
	C64_KEY_DIGIT_7,   C64_KEY_Y,         C64_KEY_G,            C64_KEY_DIGIT_8,  C64_KEY_B,           C64_KEY_H,
	C64_KEY_U,         C64_KEY_V,
	C64_KEY_DIGIT_9,   C64_KEY_I,         C64_KEY_J,            C64_KEY_DIGIT_0,  C64_KEY_M,           C64_KEY_K,
	C64_KEY_O,         C64_KEY_N,
	C64_KEY_PLUS,      C64_KEY_P,         C64_KEY_L,            C64_KEY_MINUS,    C64_KEY_PERIOD,      C64_KEY_COLON,
	C64_KEY_AT,        C64_KEY_COMMA,
	C64_KEY_POUND,     C64_KEY_ASTERISK,  C64_KEY_SEMICOLON,    C64_KEY_CLR_HOME, C64_KEY_RIGHT_SHIFT, C64_KEY_EQUALS,
	C64_KEY_UP_ARROW,  C64_KEY_SLASH,
	C64_KEY_DIGIT_1,   C64_KEY_LEFT_ARROW, C64_KEY_CTRL,         C64_KEY_DIGIT_2,  C64_KEY_SPACE,
		C64_KEY_COMMODORE, C64_KEY_Q,         C64_KEY_RUN_STOP,
	/* Typed with the left shift held. */
	C64_KEY_CURSOR_UP, C64_KEY_CURSOR_LEFT, C64_KEY_F2, C64_KEY_F4, C64_KEY_F6, C64_KEY_F8, C64_KEY_INSERT
	/* clang-format on */
} c64_key;

enum
{
	C64_KEY_COUNT = 71,  /* the keys c64_key names */
	C64_MATRIX_KEYS = 64 /* those of them that are positions in the matrix */
};

/* The positions pressing a key holds down: one, or for a key the C64 types with shift held, the left shift's and then its
   own key's. count is 0 for a value that names no key. */
typedef struct c64_key_chord
{
	c64_key_position positions[2];
	uint32_t count;
} c64_key_chord;

/* Where a key is in the matrix. */
c64_key_chord c64_key_positions(c64_key key);

/* The key that types a character with no shift held: a letter in either case - the C64 starts in upper case - a digit,
   space, return ('\r' or '\n'), or one of + - * / = @ : ; , . and the C64's own pound sign (U+00A3), up arrow (U+2191)
   and left arrow (U+2190). False for any other character, a shifted one such as ! or ? among them. A character, not a
   host's key code. */
bool c64_key_for_character(uint32_t c, c64_key* out);

#ifdef __cplusplus
}
#endif

#endif
