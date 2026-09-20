/* lib64 by Zac Walker
 *
 * The C64's keyboard (lib64/keyboard.h): where each key sits in the matrix, and the key that types a character.
 */

#include "lib64/keyboard.h"

/* The keys past the matrix, in c64_key's order, each the matrix key the C64 types with the left shift held. */
static const c64_key shifted_keys[C64_KEY_COUNT - C64_MATRIX_KEYS] = {
	C64_KEY_CURSOR_DOWN,  /* C64_KEY_CURSOR_UP */
	C64_KEY_CURSOR_RIGHT, /* C64_KEY_CURSOR_LEFT */
	C64_KEY_F1,           /* C64_KEY_F2 */
	C64_KEY_F3,           /* C64_KEY_F4 */
	C64_KEY_F5,           /* C64_KEY_F6 */
	C64_KEY_F7,           /* C64_KEY_F8 */
	C64_KEY_INST_DEL,     /* C64_KEY_INSERT */
};

_Static_assert((uint32_t)C64_KEY_INSERT + 1 == (uint32_t)C64_KEY_COUNT, "C64_KEY_COUNT counts every key");
_Static_assert((uint32_t)C64_KEY_CURSOR_UP == (uint32_t)C64_MATRIX_KEYS, "the shifted keys follow the matrix");

/* A matrix key's place: its value is its row * 8 plus its column. */
static c64_key_position at(uint32_t matrix_key)
{
	c64_key_position p;
	p.row = (uint8_t)(matrix_key / 8);
	p.col = (uint8_t)(matrix_key % 8);
	return p;
}

c64_key_chord c64_key_positions(c64_key key)
{
	const uint32_t value = (uint32_t)key;
	c64_key_chord chord;
	chord.positions[0] = at(0);
	chord.positions[1] = at(0);
	chord.count = 0;
	if (value < (uint32_t)C64_MATRIX_KEYS)
	{
		chord.positions[0] = at(value);
		chord.count = 1;
	}
	else if (value < (uint32_t)C64_KEY_COUNT)
	{
		chord.positions[0] = at(C64_KEY_LEFT_SHIFT);
		chord.positions[1] = at((uint32_t)shifted_keys[value - (uint32_t)C64_MATRIX_KEYS]);
		chord.count = 2;
	}
	return chord;
}

bool c64_key_for_character(uint32_t c, c64_key* out)
{
	static const c64_key letters[26] = {
		C64_KEY_A, C64_KEY_B, C64_KEY_C, C64_KEY_D, C64_KEY_E, C64_KEY_F, C64_KEY_G, C64_KEY_H, C64_KEY_I,
		C64_KEY_J, C64_KEY_K, C64_KEY_L, C64_KEY_M, C64_KEY_N, C64_KEY_O, C64_KEY_P, C64_KEY_Q, C64_KEY_R,
		C64_KEY_S, C64_KEY_T, C64_KEY_U, C64_KEY_V, C64_KEY_W, C64_KEY_X, C64_KEY_Y, C64_KEY_Z,
	};
	static const c64_key digits[10] = {
		C64_KEY_DIGIT_0, C64_KEY_DIGIT_1, C64_KEY_DIGIT_2, C64_KEY_DIGIT_3, C64_KEY_DIGIT_4,
		C64_KEY_DIGIT_5, C64_KEY_DIGIT_6, C64_KEY_DIGIT_7, C64_KEY_DIGIT_8, C64_KEY_DIGIT_9,
	};

	c64_key key;
	if (c >= 'a' && c <= 'z')
	{
		key = letters[c - 'a'];
	}
	else if (c >= 'A' && c <= 'Z')
	{
		key = letters[c - 'A'];
	}
	else if (c >= '0' && c <= '9')
	{
		key = digits[c - '0'];
	}
	else
	{
		switch (c)
		{
		case ' ': key = C64_KEY_SPACE; break;
		case '\r':
		case '\n': key = C64_KEY_RETURN; break;
		case '+': key = C64_KEY_PLUS; break;
		case '-': key = C64_KEY_MINUS; break;
		case '*': key = C64_KEY_ASTERISK; break;
		case '/': key = C64_KEY_SLASH; break;
		case '=': key = C64_KEY_EQUALS; break;
		case '@': key = C64_KEY_AT; break;
		case ':': key = C64_KEY_COLON; break;
		case ';': key = C64_KEY_SEMICOLON; break;
		case ',': key = C64_KEY_COMMA; break;
		case '.': key = C64_KEY_PERIOD; break;
		case 0x00A3: key = C64_KEY_POUND; break;
		case 0x2191: key = C64_KEY_UP_ARROW; break;
		case 0x2190: key = C64_KEY_LEFT_ARROW; break;
		default: return false;
		}
	}

	*out = key;
	return true;
}
