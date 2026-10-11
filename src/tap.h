#ifndef C64_TAP_H
#define C64_TAP_H

/* lib64 by Zac Walker
 *
 * Internal: a TAP file, a tape as the pulses on it, read a pulse at a time; and the machine's tape deck, which plays one
 * to the KERNAL's own LOAD and to the turbo loaders it starts.
 */

#include "dd.h"
#include "machine_state.h"

enum
{
	/* "C64-TAPE-RAW", the version, three bytes of platform and video standard, and the data's length. */
	C64_TAP_HEADER_SIZE = 20,
	/* What the KERNAL's header block says of a file: its type, the addresses it loads between and its name. */
	C64_TAP_NAME_SIZE = 16
};

/* The file the KERNAL finds first on a tape. */
typedef struct c64_tap_file
{
	uint16_t start;
	uint16_t end;
	uint8_t name[C64_TAP_NAME_SIZE]; /* PETSCII, padded with spaces */
} c64_tap_file;

/* DD_OK for a TAP with a pulse to play, of the versions whose pulses are whole: DD_TRUNCATED for one with none, and
   DD_UNSUPPORTED for another version. The length in the header is often wrong, so the file's own end is the tape's. */
dd_status c64_check_tap(dd_view_u8 tap);
/* The cycles from the pulse before to the one at *pos, which moves past it; false at the tape's end. */
bool c64_tap_pulse(dd_view_u8 tap, uint64_t* pos, int32_t* cycles);
/* Reads the first header block the KERNAL would find. False for a tape that has none near its start. */
bool c64_tap_first_file(dd_view_u8 tap, c64_tap_file* out);

/* Puts the tape in the deck and presses PLAY; the motor is the program's to start. */
void c64_tape_play(c64_machine_state* s);
/* Whether a program has the tape running and reads its pulses. */
bool c64_tape_loading(const c64_machine_state* s);
/* Plays the tape on by cycles. */
void c64_tape_step(c64_machine_state* s, int32_t cycles);
/* Whether a deck's bytes, as a snapshot holds them, can play a tape of tape_len bytes. */
bool c64_tape_fits(const c64_tape_deck* deck, uint64_t tape_len);

#endif
