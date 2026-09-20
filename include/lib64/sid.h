#ifndef LIB64_SID_H
#define LIB64_SID_H

/* lib64 by Zac Walker
 *
 * SID tunes and the SID chip as a host sees them: the clocks the machine runs at, a PSID or RSID tune's header, and what
 * a SID monitor shows. A tune is played by c64_machine_load_sid (machine.h).
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* The CPU clock a PAL C64 runs at, and an NTSC one's. The machine is PAL; a tune whose header asks for NTSC has its
	   SID clocked at the NTSC rate, so it keeps its pitch. */
	C64_PAL_CLOCK_HZ = 985248,
	C64_NTSC_CLOCK_HZ = 1022727,
	/* A tune header's text field: 32 bytes and a terminator. */
	C64_SID_TUNE_TEXT_CAP = 33
};

/* The two SID models. They differ in their filters and their output level. */
typedef enum c64_sid_model
{
	C64_SID_MOS6581,
	C64_SID_MOS8580
} c64_sid_model;

/* A PSID or RSID tune's header, as c64_read_sid_tune reads it: enough to list or index a tune without playing it. Its
   texts are trimmed, with anything unprintable as a space, NUL-terminated and read with the accessors below. */
typedef struct c64_sid_tune
{
	uint32_t songs;      /* 1-256 */
	uint32_t start_song; /* 1-based, within 1..songs */
	uint32_t version;
	uint16_t load_address; /* where the tune's image lands, after an address embedded in it */
	uint16_t init_address;
	uint16_t play_address; /* 0 when the tune installs its own interrupt */
	bool rsid;             /* an RSID; otherwise a PSID */
	bool chip_8580;        /* the header asks for an 8580; otherwise a 6581 */
	bool ntsc;             /* the header asks for NTSC's clock; otherwise PAL's */
	uint8_t title_len;
	uint8_t author_len;
	uint8_t released_len;
	char title[C64_SID_TUNE_TEXT_CAP];
	char author[C64_SID_TUNE_TEXT_CAP];
	char released[C64_SID_TUNE_TEXT_CAP];
} c64_sid_tune;

/* The texts, which live in the tune. */
dd_string c64_sid_tune_title(const c64_sid_tune* tune);
dd_string c64_sid_tune_author(const c64_sid_tune* tune);
dd_string c64_sid_tune_released(const c64_sid_tune* tune);

/* Reads a tune's header into *out. Accepts exactly the files c64_machine_load_sid plays: DD_UNSUPPORTED without a PSID or
   RSID signature, DD_TRUNCATED when cut short of its header or of the program it holds, DD_MALFORMED when the program
   would not fit in memory. */
dd_status c64_read_sid_tune(dd_view_u8 file, c64_sid_tune* out);

/* What a SID monitor shows. The chip's registers are write-only, so regs holds the last value the CPU wrote to each;
   envelope is each voice's live level, which advances only while sound is generated; writes counts the CPU's writes to
   each register over the machine's life, so the difference between two snapshots is the activity between them. */
typedef struct c64_sid_snapshot
{
	uint8_t regs[32];
	uint8_t envelope[3];
	uint32_t writes[32];
} c64_sid_snapshot;

#ifdef __cplusplus
}
#endif

#endif
