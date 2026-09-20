#ifndef LIB64_SID_ANALYSIS_H
#define LIB64_SID_ANALYSIS_H

/* lib64 by Zac Walker
 *
 * A tune's duration and the text a player or monitor shows, without a desktop or a sound device.
 */

#include "dd.h"
#include "lib64/machine.h"
#include "lib64/sid.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	C64_SID_SAMPLE_RATE = 44100,
	C64_SID_TUNE_SECONDS = 180,
	C64_SID_FADE_SECONDS = 3,
	C64_SID_SCAN_SECONDS = 1800,
	C64_SID_STREAM_SECONDS = C64_SID_SCAN_SECONDS + C64_SID_FADE_SECONDS,
	C64_SID_REGISTER_COUNT = 25,
	C64_SID_HEADER_TEXT_CAP = 65 /* 32 Latin-1 bytes as UTF-8, plus the terminator */
};

typedef enum c64_sid_ending
{
	C64_SID_END_UNKNOWN,
	C64_SID_END_SILENT,
	C64_SID_END_REPEAT
} c64_sid_ending;

typedef struct c64_sid_length
{
	c64_sid_ending how;
	double seconds;
} c64_sid_length;

/* Runs one tune of file - song 0 is its own start - on a machine with roms, without making sound, for at most
   max_seconds (capped at C64_SID_SCAN_SECONDS), to find where it ends: in silence, or where it starts to repeat. *out
   says how it ends, or is unknown when the scan found no end. scratch holds the machine and the scan's tables - about
   ten megabytes for the longest scan, so a growable arena suits it - and is restored before the call returns. progress,
   which may be null, hears the frames done of those the scan may run; when it asks to stop, the call answers
   DD_CANCELLED. Fails as c64_read_sid_tune does, DD_INVALID_ARGUMENT for a negative or infinite max_seconds, and
   DD_NO_MEMORY when scratch refuses. The bytes are borrowed for the call. */
dd_status c64_sid_scan_length(dd_view_u8 file, uint32_t song, double max_seconds, const c64_roms* roms,
                              const dd_progress* progress, dd_arena* scratch, c64_sid_length* out);

/* The span heard by a listener: one pass and a fade for a repeat, the detected end for silence, or the default span. */
double c64_sid_heard_seconds(c64_sid_length length);

typedef struct c64_sid_header_texts
{
	char title[C64_SID_HEADER_TEXT_CAP];
	char author[C64_SID_HEADER_TEXT_CAP];
	char released[C64_SID_HEADER_TEXT_CAP];
} c64_sid_header_texts;

/* Decodes the PSID/RSID header's three fixed Latin-1 fields to NUL-terminated UTF-8. Empty when the fields do not fit in
   the bytes given. This does not validate the rest of the tune. */
c64_sid_header_texts c64_sid_read_header_texts(dd_view_u8 file);

typedef struct c64_sid_label
{
	char text[20];
} c64_sid_label;

/* The nominal equal-tempered note (empty for zero or below the MIDI note range), and the selected waveforms. */
c64_sid_label c64_sid_note_name(uint16_t frequency, uint32_t clock_hz);
c64_sid_label c64_sid_waveform_name(uint8_t control);

/* The chip's name, static text. */
dd_string c64_sid_chip_name(bool chip_8580);

#ifdef __cplusplus
}
#endif

#endif
