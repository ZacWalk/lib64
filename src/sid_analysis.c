/* lib64 by Zac Walker */

#include "lib64/sid_analysis.h"

#include "c64_base.h"
#include "lib64/machine.h"
#include "lib64/sid.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum
{
	SILENT_FRAMES = 1000,
	WINDOW_FRAMES = 64,
	MIN_PERIOD = 100,
	JUDGE_FRAMES = 250,
	ALLOWED_MISSES = JUDGE_FRAMES * 3 / 10,
	CONFIRM_FRAMES = 3000,
	WINDOW_OCCURRENCES = 32,
	BRIDGE_PERCENT = 80,
	SILENCE_BEFORE_REPEAT = 50,
	WHOLE_PASS_PERCENT = 85
};

typedef enum sid_phase
{
	SID_RELEASE,
	SID_ATTACK,
	SID_DECAY
} sid_phase;

typedef struct sid_envelope
{
	sid_phase phase;
	int32_t level;
	int64_t cycles;
	bool gate;
} sid_envelope;

typedef struct sid_scan_frame
{
	uint64_t hash;
	uint32_t voice[3];
	int32_t previous;
	bool audible;
} sid_scan_frame;

typedef struct sid_scan_window
{
	uint64_t hash;
	int32_t head; /* newest matching frame plus one; zero is unused */
} sid_scan_window;

typedef struct sid_repeat
{
	int32_t next;  /* next active period, in ascending order */
	int32_t start; /* where the repeat began */
	int32_t since; /* when it was found; zero means inactive */
	int32_t missed;
} sid_repeat;

typedef struct sid_scan
{
	sid_scan_frame* frames;
	sid_scan_window* windows;
	sid_repeat* periods;
	int32_t* found; /* the latest period found in each four-frame bucket */
	size_t window_mask;
	int32_t limit;
	int32_t active;
	double seconds_per_frame;
} sid_scan;

static int32_t sid_max(int32_t a, int32_t b)
{
	return a > b ? a : b;
}

static int32_t sid_envelope_slowing(int32_t level)
{
	return level > 93 ? 1 : level > 54 ? 2 : level > 26 ? 4 : level > 14 ? 8 : level > 6 ? 16 : 30;
}

/* The silent scan follows the envelope from register writes, including a gate retrigger within a frame. */
static void sid_envelope_advance(sid_envelope* e, uint8_t control, uint8_t ad, uint8_t sr, uint32_t writes)
{
	static const int32_t rates[] = {9, 32, 63, 95, 149, 220, 267, 313, 392, 977, 1954, 3126, 3907, 11720, 19532, 31251};
	const bool gate = (control & 1u) != 0;
	if (gate != e->gate || (gate && writes > 1))
	{
		e->phase = gate ? SID_ATTACK : SID_RELEASE;
		e->cycles = 0;
		e->gate = gate;
	}
	e->cycles += C64_PAL_CYCLES_PER_FRAME;
	if (e->phase == SID_ATTACK)
	{
		const int32_t period = rates[ad >> 4];
		const int64_t possible = e->cycles / period;
		const int32_t remaining = 255 - e->level;
		const int32_t steps = possible < remaining ? (int32_t)possible : remaining;
		e->level += steps;
		e->cycles -= (int64_t)steps * period;
		if (e->level < 255)
		{
			return;
		}
		e->phase = SID_DECAY;
	}
	const int32_t target = e->phase == SID_DECAY ? (sr >> 4) * 17 : 0;
	const int32_t rate = e->phase == SID_DECAY ? ad & 15 : sr & 15;
	while (e->level > target)
	{
		const int64_t period = (int64_t)rates[rate] * sid_envelope_slowing(e->level);
		if (e->cycles < period)
		{
			return;
		}
		e->cycles -= period;
		--e->level;
	}
	e->cycles = 0;
}

static int32_t sid_note(uint16_t frequency, uint32_t clock_hz)
{
	const double hertz = (double)frequency * (double)clock_hz / 16777216.0;
	return (int32_t)round(12.0 * log2(hertz / 440.0) + 69.0);
}

/* A voice's note, gate and waveform identify a phrase even when its pulse or filter keeps sweeping. */
static uint32_t sid_signature(const c64_sid_snapshot* snap, size_t voice, uint32_t clock_hz)
{
	const size_t at = voice * 7;
	const uint16_t frequency = (uint16_t)((uint16_t)snap->regs[at] | ((uint16_t)snap->regs[at + 1] << 8));
	const int32_t note = frequency == 0 ? 0 : sid_note(frequency, clock_hz) + 1;
	return (((uint32_t)snap->regs[at + 4] & 0xF1u) << 16) | ((uint32_t)note & 0xFFFFu);
}

static int32_t sid_misses(const sid_scan* scan, int32_t frame, int32_t period)
{
	int32_t missed = 0;
	for (size_t voice = 0; voice < 3; ++voice)
	{
		const uint32_t value = scan->frames[frame].voice[voice];
		const int32_t prev = frame - period;
		if (value != scan->frames[prev].voice[voice] && value != scan->frames[prev - 1].voice[voice] &&
		    value != scan->frames[prev + 1].voice[voice])
		{
			++missed;
		}
	}
	return missed;
}

static c64_sid_length sid_ends_at(const sid_scan* scan, int32_t from, int32_t period)
{
	int32_t start = from;
	int32_t total = 0;
	int32_t missed = 0;
	for (int32_t frame = from - 1; frame > period; --frame)
	{
		const int32_t miss = sid_misses(scan, frame, period);
		missed += miss;
		total += 3;
		if (miss == 0 && (total - missed) * 100 >= total * BRIDGE_PERCENT)
		{
			start = frame;
		}
	}

	start = sid_max(period, start);
	int32_t last = start - 1;
	while (last >= 0 && !scan->frames[last].audible)
	{
		--last;
	}
	if (start - 1 - last >= SILENCE_BEFORE_REPEAT)
	{
		return (c64_sid_length){C64_SID_END_SILENT, (double)(last + 1) * scan->seconds_per_frame};
	}
	return (c64_sid_length){C64_SID_END_REPEAT, (double)start * scan->seconds_per_frame};
}

static void sid_update_repeats(sid_scan* scan, int32_t frame)
{
	int32_t* at = &scan->active;
	while (*at != 0)
	{
		const int32_t period = *at;
		sid_repeat* repeat = &scan->periods[period];
		repeat->missed += sid_misses(scan, frame, period);
		if (frame - repeat->since > JUDGE_FRAMES)
		{
			repeat->missed -= sid_misses(scan, frame - JUDGE_FRAMES, period);
		}
		if (repeat->missed > ALLOWED_MISSES)
		{
			*at = repeat->next;
			repeat->since = 0;
		}
		else
		{
			at = &repeat->next;
		}
	}
}

static void sid_track_repeat(sid_scan* scan, int32_t frame, int32_t older)
{
	const int32_t period = frame - older;
	if (period < MIN_PERIOD || scan->periods[period].since != 0 || scan->periods[period - 1].since != 0 ||
	    scan->periods[period + 1].since != 0)
	{
		return;
	}
	for (int32_t i = 0; i < WINDOW_FRAMES; ++i)
	{
		if (scan->frames[frame - i].hash != scan->frames[older - i].hash)
		{
			return;
		}
	}

	int32_t start = frame - WINDOW_FRAMES + 1;
	int32_t missed = 0;
	int32_t previous = start - 1;
	for (; previous > period; --previous)
	{
		missed += sid_misses(scan, previous, period);
		if (start - previous > JUDGE_FRAMES)
		{
			missed -= sid_misses(scan, previous + JUDGE_FRAMES, period);
		}
		if (missed > ALLOWED_MISSES)
		{
			break;
		}
	}
	if (previous > period)
	{
		start = previous + 1;
		while (start < frame && sid_misses(scan, start, period) > 0)
		{
			++start;
		}
	}
	else
	{
		start = sid_max(period, previous + 1);
	}

	int32_t* at = &scan->active;
	while (*at != 0 && *at < period)
	{
		at = &scan->periods[*at].next;
	}
	scan->periods[period] = (sid_repeat){*at, start, frame, 0};
	*at = period;
	scan->found[period / 4] = period;
}

static void sid_record_window(sid_scan* scan, int32_t frame, uint64_t hash)
{
	size_t slot = (size_t)(hash ^ (hash >> 32)) & scan->window_mask;
	while (scan->windows[slot].head != 0 && scan->windows[slot].hash != hash)
	{
		slot = (slot + 1) & scan->window_mask;
	}
	sid_scan_window* window = &scan->windows[slot];
	int32_t occurrences[WINDOW_OCCURRENCES];
	size_t count = 0;
	for (int32_t previous = window->head - 1; previous >= 0 && count < WINDOW_OCCURRENCES;
	     previous = scan->frames[previous].previous)
	{
		occurrences[count++] = previous;
	}
	while (count != 0)
	{
		sid_track_repeat(scan, frame, occurrences[--count]);
	}
	scan->frames[frame].previous = window->head - 1;
	*window = (sid_scan_window){hash, frame + 1};
}

static bool sid_whole_pass_matches(const sid_scan* scan, int32_t begin, int32_t end, int32_t period)
{
	int32_t missed = 0;
	for (int32_t i = begin; i < end; ++i)
	{
		missed += sid_misses(scan, i, period);
	}
	return (3 * (end - begin) - missed) * 100 >= 3 * (end - begin) * WHOLE_PASS_PERCENT;
}

/* Runs the scan's frames, answering the end it finds; *cancelled says the caller asked it to stop. */
static c64_sid_length sid_find_end(sid_scan* scan, c64_machine* machine, uint32_t clock_hz, const dd_progress* progress,
                                   bool* cancelled)
{
	static const uint64_t multiplier = UINT64_C(1099511628211);
	uint64_t scale = 1;
	for (int32_t i = 0; i < WINDOW_FRAMES; ++i)
	{
		scale *= multiplier;
	}
	uint64_t window = 0;
	int32_t changed = 0;
	int32_t last_sound = -1;
	sid_envelope envelopes[3] = {0};
	c64_sid_snapshot before;
	c64_machine_capture_sid(machine, &before);
	int64_t boundary = c64_machine_cycles(machine);

	for (int32_t i = 0; i < scan->limit; ++i)
	{
		if ((i & 255) == 0 && !dd_progress_report(progress, (uint64_t)i, (uint64_t)scan->limit))
		{
			*cancelled = true;
			return (c64_sid_length){C64_SID_END_UNKNOWN, 0.0};
		}
		boundary += C64_PAL_CYCLES_PER_FRAME;
		c64_machine_exec(machine, (int32_t)(boundary - c64_machine_cycles(machine)));
		c64_sid_snapshot snap;
		c64_machine_capture_sid(machine, &snap);
		const bool samples = snap.writes[24] - before.writes[24] > 2;
		const bool volume_up = (snap.regs[24] & 0x0Fu) != 0;
		const bool voice3_off = (snap.regs[24] & 0x80u) != 0 && (snap.regs[23] & 4u) == 0;
		sid_scan_frame* frame = &scan->frames[i];
		frame->audible = samples;
		frame->hash = 0;
		for (size_t voice = 0; voice < 3; ++voice)
		{
			const size_t reg = voice * 7 + 4;
			const uint8_t control = snap.regs[reg];
			sid_envelope* e = &envelopes[voice];
			sid_envelope_advance(e, control, snap.regs[reg + 1], snap.regs[reg + 2],
			                     snap.writes[reg] - before.writes[reg]);
			if (volume_up && e->level > 0 && (control & 0xF0u) != 0 && (control & 8u) == 0 &&
			    !(voice == 2 && voice3_off))
			{
				frame->audible = true;
			}
			frame->voice[voice] = sid_signature(&snap, voice, clock_hz);
			const uint64_t h = frame->hash;
			frame->hash = h ^ (frame->voice[voice] + UINT64_C(0x9E3779B97F4A7C15) + (h << 6) + (h >> 2));
		}
		before = snap;

		if (frame->audible)
		{
			last_sound = i;
		}
		else if (last_sound >= 0 && i - last_sound >= SILENT_FRAMES)
		{
			return (c64_sid_length){C64_SID_END_SILENT, (double)(last_sound + 1) * scan->seconds_per_frame};
		}

		sid_update_repeats(scan, i);
		window = window * multiplier + frame->hash;
		if (i >= WINDOW_FRAMES)
		{
			window -= scan->frames[i - WINDOW_FRAMES].hash * scale;
		}
		if (samples || (i > 0 && frame->hash != scan->frames[i - 1].hash))
		{
			changed = i;
		}
		if (frame->audible && i - changed >= CONFIRM_FRAMES)
		{
			return (c64_sid_length){C64_SID_END_REPEAT, (double)(changed + MIN_PERIOD) * scan->seconds_per_frame};
		}
		if (i >= WINDOW_FRAMES && i - changed < WINDOW_FRAMES)
		{
			sid_record_window(scan, i, window);
		}

		for (int32_t period = scan->active; period != 0; period = scan->periods[period].next)
		{
			const int32_t start = scan->periods[period].start;
			if (i - start + 1 >= period + CONFIRM_FRAMES)
			{
				return sid_ends_at(scan, start, period);
			}
		}
	}

	/* If no repeat held continuously, check the last two complete passes of each period found. */
	int32_t best = 0;
	for (int32_t bucket = MIN_PERIOD / 4; bucket <= scan->limit / 4; ++bucket)
	{
		const int32_t found = scan->found[bucket];
		if (found == 0)
		{
			continue;
		}
		for (int32_t period = found - 2; period <= found + 2; ++period)
		{
			if (period < MIN_PERIOD || scan->limit < 3 * period + 2 || (best != 0 && period >= best))
			{
				continue;
			}
			if (sid_whole_pass_matches(scan, scan->limit - period, scan->limit, period) &&
			    sid_whole_pass_matches(scan, scan->limit - 2 * period, scan->limit - period, period))
			{
				best = period;
			}
		}
	}
	if (best != 0)
	{
		return sid_ends_at(scan, scan->limit - best, best);
	}
	return (c64_sid_length){0};
}

static dd_status sid_scan_machine(c64_machine* machine, uint32_t clock_hz, double seconds, const dd_progress* progress,
                                  dd_arena* arena, c64_sid_length* out)
{
	sid_scan scan;
	bool cancelled = false;
	size_t count;
	size_t slots = 1;
	c64_sid_length found;

	memset(&scan, 0, sizeof scan);
	scan.seconds_per_frame = (double)C64_PAL_CYCLES_PER_FRAME / (double)clock_hz;
	scan.limit = (int32_t)(seconds / scan.seconds_per_frame);
	if (scan.limit == 0)
	{
		*out = (c64_sid_length){C64_SID_END_UNKNOWN, 0.0};
		return DD_OK;
	}
	count = (size_t)scan.limit;
	while (slots < count * 2)
	{
		slots *= 2;
	}
	scan.window_mask = slots - 1;
	scan.frames = (sid_scan_frame*)dd_arena_array(arena, count, sizeof *scan.frames, _Alignof(sid_scan_frame));
	scan.windows = (sid_scan_window*)dd_arena_array(arena, slots, sizeof *scan.windows, _Alignof(sid_scan_window));
	scan.periods = (sid_repeat*)dd_arena_array(arena, count + 1, sizeof *scan.periods, _Alignof(sid_repeat));
	scan.found = (int32_t*)dd_arena_array(arena, count / 4 + 1, sizeof *scan.found, _Alignof(int32_t));
	if (scan.frames == NULL || scan.windows == NULL || scan.periods == NULL || scan.found == NULL)
	{
		return DD_NO_MEMORY;
	}
	found = sid_find_end(&scan, machine, clock_hz, progress, &cancelled);
	if (cancelled)
	{
		return DD_CANCELLED;
	}
	*out = found;
	return DD_OK;
}

dd_status c64_sid_scan_length(dd_view_u8 file, uint32_t song, double max_seconds, const c64_roms* roms,
                              const dd_progress* progress, dd_arena* scratch, c64_sid_length* out)
{
	const dd_arena_mark mark = dd_arena_save(scratch);
	c64_sid_tune tune;
	c64_config config;
	c64_machine* machine = NULL;
	size_t size;
	uint8_t* block;
	uint32_t clock_hz;
	dd_status status;

	if (!isfinite(max_seconds) || max_seconds < 0.0)
	{
		return DD_INVALID_ARGUMENT;
	}
	status = c64_read_sid_tune(file, &tune);
	if (status != DD_OK)
	{
		return status;
	}
	clock_hz = tune.ntsc ? (uint32_t)C64_NTSC_CLOCK_HZ : (uint32_t)C64_PAL_CLOCK_HZ;

	/* The machine is scratch too: it lives for the scan alone. */
	memset(&config, 0, sizeof config);
	config.roms = *roms;
	size = c64_machine_size(&config);
	if (size == 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	block = (uint8_t*)dd_arena_alloc_uninit(scratch, size, C64_MACHINE_ALIGN);
	status = block != NULL ? c64_machine_init(dd_slice_u8_make(block, size), &config, &machine) : DD_NO_MEMORY;
	if (status == DD_OK)
	{
		status = c64_machine_load_sid(machine, file, song);
	}
	if (status == DD_OK)
	{
		const double seconds = max_seconds < (double)C64_SID_SCAN_SECONDS ? max_seconds : (double)C64_SID_SCAN_SECONDS;
		c64_machine_set_audio_enabled(machine, false);
		status = sid_scan_machine(machine, clock_hz, seconds, progress, scratch, out);
	}
	dd_arena_restore(scratch, mark);
	return status;
}

double c64_sid_heard_seconds(c64_sid_length length)
{
	switch (length.how)
	{
	case C64_SID_END_SILENT: return length.seconds;
	case C64_SID_END_REPEAT: return length.seconds + C64_SID_FADE_SECONDS;
	case C64_SID_END_UNKNOWN: return C64_SID_TUNE_SECONDS;
	}
	return C64_SID_TUNE_SECONDS;
}

/* A header's text field as UTF-8 into out: up to its NUL, each control a space but none before the text, Latin-1 from
   $A0 as two bytes, trailing spaces trimmed, NUL-terminated. out holds 2 * 32 + 1 bytes, which every field fits. */
static void sid_text(dd_view_u8 field, dd_slice_u8 out)
{
	c64_string_buf b = c64_string_buf_make(out);
	for (size_t i = 0; i < field.len; ++i)
	{
		const uint8_t c = field.p[i];
		if (c == 0)
		{
			break;
		}
		if (c <= 0x20u || (c >= 0x7Fu && c < 0xA0u))
		{
			if (b.len != 0)
			{
				c64_string_buf_add(&b, dd_string_cstr(" "));
			}
		}
		else if (c < 0x80u)
		{
			c64_string_buf_add(&b, dd_string_make(&c, 1));
		}
		else
		{
			const uint8_t utf8[2] = {(uint8_t)(0xC0u | (c >> 6)), (uint8_t)(0x80u | (c & 0x3Fu))};
			c64_string_buf_add(&b, dd_string_make(utf8, sizeof utf8));
		}
	}
	while (b.len != 0 && b.p[b.len - 1] == ' ')
	{
		b.p[--b.len] = 0;
	}
	C64_CHECK(!b.truncated);
}

c64_sid_header_texts c64_sid_read_header_texts(dd_view_u8 file)
{
	c64_sid_header_texts texts = {0};
	if (file.len >= 0x76)
	{
		sid_text(c64_view_u8_sub(file, 0x16, 32), dd_slice_of(texts.title, sizeof texts.title));
		sid_text(c64_view_u8_sub(file, 0x36, 32), dd_slice_of(texts.author, sizeof texts.author));
		sid_text(c64_view_u8_sub(file, 0x56, 32), dd_slice_of(texts.released, sizeof texts.released));
	}
	return texts;
}

c64_sid_label c64_sid_note_name(uint16_t frequency, uint32_t clock_hz)
{
	static const char* const names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
	c64_sid_label label = {0};
	if (frequency != 0 && clock_hz != 0)
	{
		const int32_t note = sid_note(frequency, clock_hz);
		if (note >= 0)
		{
			(void)snprintf(label.text, sizeof label.text, "%s%" PRId32, names[note % 12], note / 12 - 1);
		}
	}
	return label;
}

c64_sid_label c64_sid_waveform_name(uint8_t control)
{
	static const char* const names[] = {"TRI", "SAW", "PULSE", "NOISE"};
	c64_sid_label label = {0};
	size_t n = 0;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
	{
		if ((control & (0x10u << i)) == 0)
		{
			continue;
		}
		if (n != 0)
		{
			label.text[n++] = '+';
		}
		const size_t len = strlen(names[i]);
		memcpy(label.text + n, names[i], len);
		n += len;
	}
	if (n == 0)
	{
		memcpy(label.text, "OFF", 3);
	}
	return label;
}

dd_string c64_sid_chip_name(bool chip_8580)
{
	return dd_string_cstr(chip_8580 ? "MOS 8580" : "MOS 6581");
}
