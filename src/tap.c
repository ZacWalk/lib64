/* lib64 by Zac Walker
 *
 * TAP files and the tape deck (tap.h). A tape is a run of pulses, and all a C64 sees of one is the time between them: the
 * deck pulls CIA1's FLAG line at each, and the KERNAL or a turbo loader times them.
 */

#include "tap.h"

#include <string.h>

enum
{
	/* What a zero length byte stands for where the version does not say. */
	TAP_LONG_GAP = 20000,
	TAP_MAX_GAP = 0xFFFFFF,
	/* The pulses the KERNAL writes are 0x30, 0x42 and 0x56 long, in eights of cycles; these part them. */
	TAP_MEDIUM_FROM = 0x3A * 8,
	TAP_LONG_FROM = 0x4C * 8,
	TAP_LONG_TO = 0x70 * 8,
	/* A header's leader is 27,136 pulses, and a tape may start with silence or a second try. */
	TAP_HEADER_SEARCH = 120000,
	TAP_HEADER_BYTES = 1 + 4 + C64_TAP_NAME_SIZE,
	TAP_SYNC_FIRST = 0x89, /* counts down to 0x81 before a block, and from 0x09 before its repeat */
	/* A program reads the tape until more than half its pulses, over about this many, have passed unread. */
	TAP_UNREAD_LIMIT = 1000,
	CIA_FLAG = 0x10
};

/* How long typed text waits on a tape: the KERNAL shows what it found, its motor off, until the third turn of its
   jiffy clock's middle byte, up to 12.8 seconds, before it loads it. */
static const int64_t tape_typing_cycles = 15 * (int64_t)C64_PAL_CLOCK_HZ;

/* ---- The file --------------------------------------------------------------------------------------------------- */

dd_status c64_check_tap(dd_view_u8 tap)
{
	if (tap.len <= (size_t)C64_TAP_HEADER_SIZE)
	{
		return DD_TRUNCATED;
	}
	return tap.p[12] <= 1 ? DD_OK : DD_UNSUPPORTED;
}

bool c64_tap_pulse(dd_view_u8 tap, uint64_t* pos, int32_t* cycles)
{
	uint8_t length;
	if (*pos >= tap.len)
	{
		return false;
	}
	length = tap.p[(size_t)(*pos)++];
	if (length != 0)
	{
		*cycles = (int32_t)length * 8;
		return true;
	}
	if (tap.p[12] == 0)
	{
		*cycles = TAP_LONG_GAP;
		return true;
	}
	if (tap.len - *pos < 3)
	{
		*pos = tap.len;
		return false;
	}
	{
		const uint8_t* p = tap.p + (size_t)*pos;
		const int32_t gap = (int32_t)(p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16);
		*cycles = gap > 0 ? gap : 1;
		*pos += 3;
	}
	return true;
}

/* A byte is a long and a medium pulse, then eight bits from the lowest and one that makes their number odd: a short and a
   medium pulse for 0, and a medium and a short for 1. */
static bool tap_byte(dd_view_u8 tap, uint64_t* pos, uint8_t* out)
{
	uint32_t bits = 0;
	uint32_t ones = 0;
	for (uint32_t i = 0; i < 9; ++i)
	{
		int32_t first = 0;
		int32_t second = 0;
		if (!c64_tap_pulse(tap, pos, &first) || !c64_tap_pulse(tap, pos, &second) || first >= TAP_LONG_FROM ||
		    second >= TAP_LONG_FROM || (first < TAP_MEDIUM_FROM) == (second < TAP_MEDIUM_FROM))
		{
			return false;
		}
		if (first >= TAP_MEDIUM_FROM)
		{
			bits |= 1u << i;
			++ones;
		}
	}
	*out = (uint8_t)bits;
	return (ones & 1u) != 0;
}

/* The next pulses are a byte's marker. */
static bool tap_marker(dd_view_u8 tap, uint64_t* pos)
{
	int32_t first = 0;
	int32_t second = 0;
	return c64_tap_pulse(tap, pos, &first) && first >= TAP_LONG_FROM && first < TAP_LONG_TO &&
	       c64_tap_pulse(tap, pos, &second) && second >= TAP_MEDIUM_FROM && second < TAP_LONG_FROM;
}

/* The header block whose first marker is at pos. */
static bool tap_header_at(dd_view_u8 tap, uint64_t pos, c64_tap_file* out)
{
	uint8_t header[TAP_HEADER_BYTES];
	uint8_t byte = 0;
	uint32_t repeat = 0;
	for (uint32_t i = 0; i < 9; ++i)
	{
		if (!tap_marker(tap, &pos) || !tap_byte(tap, &pos, &byte))
		{
			return false;
		}
		if (i == 0)
		{
			repeat = (uint32_t)TAP_SYNC_FIRST - byte;
		}
		if ((repeat != 0 && repeat != 0x80) || byte != (uint32_t)TAP_SYNC_FIRST - repeat - i)
		{
			return false;
		}
	}
	for (size_t i = 0; i < sizeof header; ++i)
	{
		if (!tap_marker(tap, &pos) || !tap_byte(tap, &pos, &header[i]))
		{
			return false;
		}
	}
	/* A BASIC program or a machine code one; a data file's header is not what LOAD starts. */
	if (header[0] != 1 && header[0] != 3)
	{
		return false;
	}
	out->start = (uint16_t)(header[1] | (uint32_t)header[2] << 8);
	out->end = (uint16_t)(header[3] | (uint32_t)header[4] << 8);
	memcpy(out->name, header + 5, sizeof out->name);
	return true;
}

bool c64_tap_first_file(dd_view_u8 tap, c64_tap_file* out)
{
	uint64_t pos = C64_TAP_HEADER_SIZE;
	int32_t cycles = 0;
	if (c64_check_tap(tap) != DD_OK)
	{
		return false;
	}
	for (uint32_t i = 0; i < (uint32_t)TAP_HEADER_SEARCH; ++i)
	{
		const uint64_t at = pos;
		if (!c64_tap_pulse(tap, &pos, &cycles))
		{
			return false;
		}
		if (cycles >= TAP_LONG_FROM && cycles < TAP_LONG_TO && tap_header_at(tap, at, out))
		{
			return true;
		}
	}
	return false;
}

/* ---- The deck --------------------------------------------------------------------------------------------------- */

void c64_tape_play(c64_machine_state* s)
{
	memset(&s->deck, 0, sizeof s->deck);
	s->deck.pos = C64_TAP_HEADER_SIZE;
	s->deck.playing = c64_tap_pulse(c64_medium_bytes(s, C64_MEDIUM_TAPE), &s->deck.pos, &s->deck.wait);
}

/* The processor port's bit 5 stops the motor, and as an input lets it stop. */
static bool tape_motor_on(const c64_machine_state* s)
{
	return (s->RAM[0] & 0x20) != 0 && (s->RAM[1] & 0x20) == 0;
}

bool c64_tape_loading(const c64_machine_state* s)
{
	return s->deck.playing && tape_motor_on(s) && s->deck.unread < (uint32_t)TAP_UNREAD_LIMIT;
}

void c64_tape_step(c64_machine_state* s, int32_t cycles)
{
	c64_tape_deck* d = &s->deck;
	if (!d->playing || !tape_motor_on(s))
	{
		return;
	}
	if (s->typing_len != 0 && s->typing_deadline < s->clock_ticks + tape_typing_cycles)
	{
		s->typing_deadline = s->clock_ticks + tape_typing_cycles;
	}
	d->wait -= cycles;
	while (d->wait <= 0)
	{
		int32_t gap = 0;
		if ((s->cia1.icr_data & CIA_FLAG) == 0)
		{
			d->unread -= d->unread != 0 ? 1u : 0u;
		}
		else if (d->unread < (uint32_t)TAP_UNREAD_LIMIT)
		{
			++d->unread;
		}
		c64_state_cia1_flag(s);
		if (!c64_tap_pulse(c64_medium_bytes(s, C64_MEDIUM_TAPE), &d->pos, &gap))
		{
			d->playing = false; /* the deck stops itself at the tape's end, and PLAY comes up */
			d->wait = 0;
			return;
		}
		d->wait += gap;
	}
}

bool c64_tape_fits(const c64_tape_deck* deck, uint64_t tape_len)
{
	return deck->pos <= tape_len && deck->wait >= 0 && deck->wait <= TAP_MAX_GAP &&
	       deck->unread <= (uint32_t)TAP_UNREAD_LIMIT && (!deck->playing || tape_len > (uint64_t)C64_TAP_HEADER_SIZE);
}
