/* lib64 by Zac Walker
 *
 * SID tunes on the machine: the chip's sound once programmed, a real tune played through the installed driver, the
 * player's front end on the screen, a tune's header read without playing it, the monitor's hooks - register writes
 * counted, live envelopes, muted voices - and a reset that stops a tune.
 */

#include "c64_test.h"

#include <string.h>

enum
{
	FRAME_SAMPLES = 4096,
	TUNE_FRAMES = 100
};

static bool any_sound(dd_view_i16 samples)
{
	for (size_t i = 0; i < samples.len; ++i)
	{
		if (samples.p[i] != 0)
		{
			return true;
		}
	}
	return false;
}

/* Boot, program voice 1 with a gated sawtooth at full volume, and the pipeline renders 16-bit sound that is not silent. */
static void test_renders_audio(dd_test* t)
{
	int16_t buffer[2048];
	c64_machine* m = c64_test_machine(t);
	c64_sid_chip* sid;
	size_t samples = 0;
	if (m == NULL)
	{
		return;
	}
	(void)c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT);
	c64_machine_set_audio_enabled(m, true); /* the audio clock synchronised to the cycle after the boot */
	sid = &m->st.sid;
	c64_sid_chip_write_now(sid, 0x18, 0x0F); /* full volume, no filter */
	c64_sid_chip_write_now(sid, 0x00, 0x00); /* voice 1's frequency */
	c64_sid_chip_write_now(sid, 0x01, 0x20);
	c64_sid_chip_write_now(sid, 0x05, 0x00); /* attack 0, decay 0 */
	c64_sid_chip_write_now(sid, 0x06, 0xF0); /* sustain 15, release 0 */
	c64_sid_chip_write_now(sid, 0x04, 0x21); /* sawtooth, gate on */
	c64_machine_exec(m, 20000);              /* about a frame */
	DD_EXPECT_OK(t, c64_machine_generate_audio(m, (dd_slice_i16){buffer, 2048}, &samples));
	(void)dd_test_expect(t, samples > 0, "SID renders audio samples", __FILE__, __LINE__);
	(void)dd_test_expect(t, any_sound(dd_view_i16_make(buffer, samples)), "SID output is non-silent", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

/* Fewer samples than the next generate writes is refused, taking nothing. */
static void test_audio_buffer_too_small(dd_test* t)
{
	int16_t buffer[2048];
	c64_machine* m = c64_test_machine(t);
	size_t written = 99;
	size_t due;
	if (m == NULL)
	{
		return;
	}
	c64_machine_set_audio_enabled(m, true);
	c64_machine_exec(m, 20000);
	due = c64_machine_audio_samples(m);
	(void)DD_EXPECT(t, due > 0 && due <= 2048);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_machine_generate_audio(m, (dd_slice_i16){buffer, due - 1}, &written));
	DD_EXPECT_EQ_U64(t, 0, written);
	DD_EXPECT_EQ_U64(t, due, c64_machine_audio_samples(m));
	DD_EXPECT_OK(t, c64_machine_generate_audio(m, (dd_slice_i16){buffer, due}, &written));
	(void)DD_EXPECT(t, written > 0 && written <= due);
	DD_EXPECT_EQ_U64(t, 0, c64_machine_audio_samples(m));
	c64_test_free(t, m);
}

/* A real tune, its play routine run by the installed driver, drives the SID to audible output. */
static void test_tune_playback(dd_test* t)
{
	int16_t buffer[FRAME_SAMPLES];
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_machine* m = c64_test_machine(t);
	bool sounds = false;
	if (m == NULL)
	{
		return;
	}
	(void)dd_test_expect(t, c64_machine_load_sid(m, tune, 0) == DD_OK, "loads cybernoid.sid tune", __FILE__, __LINE__);
	for (int frame = 0; frame < TUNE_FRAMES && !sounds; ++frame)
	{
		size_t samples = 0;
		c64_machine_exec(m, 20000);
		if (c64_machine_generate_audio(m, (dd_slice_i16){buffer, FRAME_SAMPLES}, &samples) == DD_OK)
		{
			sounds = any_sound(dd_view_i16_make(buffer, samples));
		}
	}
	(void)dd_test_expect(t, sounds, "SID tune drives audible output", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A row of the player's screen as NUL-terminated ASCII. */
typedef struct player_row
{
	char text[41];
} player_row;

/* A row of the player's screen as ASCII: letters are screen codes 1-26, and space through '?' share their ASCII values.
   Bit 7 is reverse video. */
static player_row row_text(const c64_machine* m, int32_t y)
{
	player_row row;
	char* const out = row.text;
	const uint8_t* screen = m->st.RAM + m->st.sid_player.screen_base;
	for (int32_t x = 0; x < 40; ++x)
	{
		const uint8_t code = screen[y * 40 + x] & 0x7F;
		if (code >= 1 && code <= 26)
		{
			out[x] = (char)('A' + code - 1);
		}
		else if (code >= 0x20 && code <= 0x3F)
		{
			out[x] = (char)code;
		}
		else
		{
			out[x] = '.';
		}
	}
	out[40] = '\0';
	return row;
}

static bool row_contains(const c64_machine* m, int32_t y, const char* text)
{
	const player_row row = row_text(m, y);
	return strstr(row.text, text) != NULL;
}

static bool reversed(const c64_machine* m, int32_t x, int32_t y)
{
	return (m->st.RAM[m->st.sid_player.screen_base + y * 40 + x] & 0x80) != 0;
}

/* The tune's details and its sub-tunes are painted on the screen; the number keys switch sub-tune and X stops it. */
static void test_player_front_end(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	(void)c64_machine_load_sid(m, tune, 0);
	c64_machine_exec(m, 20000);
	(void)dd_test_expect(t, row_contains(m, 1, "SID PLAYER"), "SID player draws its title", __FILE__, __LINE__);
	(void)dd_test_expect(t, row_contains(m, 3, "CYBERNOID"), "SID player shows the tune name", __FILE__, __LINE__);
	(void)dd_test_expect(t, row_contains(m, 4, "JEROEN TEL"), "SID player shows the author", __FILE__, __LINE__);
	(void)dd_test_expect(t, m->st.sid_player.songs == 2, "SID player reads the sub-tune count", __FILE__, __LINE__);
	(void)dd_test_expect(t, reversed(m, 11, 10) && !reversed(m, 14, 10), "SID player highlights the playing track",
	                     __FILE__, __LINE__);

	/* 2, at matrix row 7, column 3, selects the second sub-tune. */
	c64_machine_set_key(m, 7, 3, true);
	c64_machine_exec(m, 20000);
	c64_machine_set_key(m, 7, 3, false);
	c64_machine_exec(m, 20000);
	(void)dd_test_expect(t, c64_machine_sid_song(m) == 2, "a number key selects a sub-tune", __FILE__, __LINE__);
	(void)dd_test_expect(t, reversed(m, 14, 10) && !reversed(m, 11, 10), "the highlight follows the selection",
	                     __FILE__, __LINE__);

	/* X, at row 2, column 7, stops the tune and leaves a bare machine. */
	c64_machine_set_key(m, 2, 7, true);
	c64_machine_exec(m, 20000);
	(void)dd_test_expect(t, !c64_machine_sid_player_active(m), "X stops the SID player", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A tune's header read without loading it - what a host lists or indexes a tune by - and the same validation load_sid
   applies. */
static void test_read_sid_tune(dd_test* t)
{
	const dd_view_u8 cybernoid = dd_test_fixture(t, "cybernoid.sid");
	const dd_view_u8 last_ninja = dd_test_fixture(t, "last_ninja.sid");
	const dd_view_u8 ggs = dd_test_fixture(t, "ggs.sid");
	c64_sid_tune info;
	c64_test_bytes broken;
	c64_machine* untouched;
	const dd_status status = c64_read_sid_tune(cybernoid, &info);
	(void)dd_test_expect(t, status == DD_OK, "read_sid_tune reads a PSID header", __FILE__, __LINE__);
	if (status != DD_OK)
	{
		return;
	}
	(void)dd_test_expect(t,
	                     c64_test_string_is(c64_sid_tune_title(&info), "Cybernoid") &&
	                         c64_test_string_is(c64_sid_tune_author(&info), "Jeroen Tel") &&
	                         c64_test_string_is(c64_sid_tune_released(&info), "1988 Hewson"),
	                     "read_sid_tune reads the title, author and release", __FILE__, __LINE__);
	(void)dd_test_expect(t, !info.rsid && info.version == 2 && info.songs == 2 && info.start_song == 1,
	                     "read_sid_tune reads the format, sub-tune count and start tune", __FILE__, __LINE__);
	(void)dd_test_expect(t, info.load_address == 0xAE00 && info.init_address == 0xAE00 && info.play_address == 0xAE06,
	                     "read_sid_tune resolves the embedded load address and a zero init address", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, !info.chip_8580 && !info.ntsc, "read_sid_tune reads the 6581 and PAL flags", __FILE__,
	                     __LINE__);

	(void)dd_test_expect(t,
	                     c64_read_sid_tune(last_ninja, &info) == DD_OK && info.songs == 11 && info.start_song == 3 &&
	                         info.load_address == 0x2000 && info.init_address == 0x2003 && info.play_address == 0x2000,
	                     "read_sid_tune reads a tune that starts on a later sub-tune", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_read_sid_tune(ggs, &info) == DD_OK && info.rsid && info.songs == 23,
	                     "read_sid_tune reads an RSID header", __FILE__, __LINE__);

	broken = c64_test_bytes_copy(t, cybernoid);
	untouched = c64_test_machine(t);
	if (broken.p != NULL && untouched != NULL)
	{
		broken.p[0] = 'X';
		(void)dd_test_expect(t,
		                     c64_read_sid_tune(c64_test_bytes_view(broken), &info) == DD_UNSUPPORTED &&
		                         c64_machine_load_sid(untouched, c64_test_bytes_view(broken), 0) == DD_UNSUPPORTED,
		                     "read_sid_tune and load_sid both refuse a bad magic number as unsupported", __FILE__,
		                     __LINE__);
	}
	(void)dd_test_expect(t, c64_read_sid_tune(dd_view_u8_make(cybernoid.p, 0x7B), &info) == DD_TRUNCATED,
	                     "read_sid_tune refuses a truncated header as truncated", __FILE__, __LINE__);
	c64_test_free(t, untouched);
	c64_test_bytes_free(t, &broken);
}

/* A tune's sound over frames, into memory from the test's allocator. */
typedef struct pcm
{
	int16_t* p;
	size_t len;
	size_t cap;
} pcm;

static pcm render(dd_test* t, c64_machine* m, int32_t frames)
{
	int16_t buffer[FRAME_SAMPLES];
	pcm out;
	out.cap = (size_t)frames * 1024;
	out.len = 0;
	out.p = (int16_t*)dd_alloc(t->alloc, out.cap * sizeof(int16_t));
	if (!DD_EXPECT(t, out.p != NULL))
	{
		out.cap = 0;
		return out;
	}
	for (int32_t frame = 0; frame < frames; ++frame)
	{
		size_t samples = 0;
		c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
		if (c64_machine_generate_audio(m, (dd_slice_i16){buffer, FRAME_SAMPLES}, &samples) != DD_OK)
		{
			break;
		}
		for (size_t i = 0; i < samples && out.len < out.cap; ++i)
		{
			out.p[out.len++] = buffer[i];
		}
	}
	return out;
}

static void pcm_free(dd_test* t, pcm* p)
{
	dd_free(t->alloc, p->p, p->cap * sizeof(int16_t));
	p->p = NULL;
	p->cap = 0;
	p->len = 0;
}

static int32_t peak_of_second_half(const pcm* p)
{
	int32_t peak = 0;
	for (size_t i = p->len / 2; i < p->len; ++i)
	{
		const int32_t v = p->p[i] < 0 ? -(int32_t)p->p[i] : p->p[i];
		peak = v > peak ? v : peak;
	}
	return peak;
}

/* The monitor's hooks: register writes are counted, envelopes are live while sound runs, and a muted voice leaves the
   mix but keeps running. */
static void test_monitor_hooks(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_machine* plain = c64_test_machine(t);
	c64_machine* muted = c64_test_machine(t);
	c64_machine* silent = c64_test_machine(t);
	c64_sid_snapshot before;
	c64_sid_snapshot after;
	pcm plain_pcm;
	pcm muted_pcm;
	pcm silent_pcm;
	uint32_t writes = 0;
	bool envelope_live = false;
	if (plain == NULL || muted == NULL || silent == NULL)
	{
		c64_test_free(t, plain);
		c64_test_free(t, muted);
		c64_test_free(t, silent);
		return;
	}
	(void)c64_machine_load_sid(plain, tune, 0);
	c64_machine_capture_sid(plain, &before);
	plain_pcm = render(t, plain, TUNE_FRAMES);
	c64_machine_capture_sid(plain, &after);
	for (size_t r = 0; r < 25; ++r)
	{
		writes += after.writes[r] - before.writes[r];
	}
	for (size_t v = 0; v < 3; ++v)
	{
		envelope_live = envelope_live || after.envelope[v] != 0;
	}
	(void)dd_test_expect(t, writes > 100, "capture_sid counts the play routine's register writes", __FILE__, __LINE__);
	(void)dd_test_expect(t, envelope_live, "capture_sid reports a sounding voice's envelope level", __FILE__, __LINE__);
	(void)dd_test_expect(t, memcmp(after.regs, plain->st.sid_regs, 32) == 0, "capture_sid copies the register file",
	                     __FILE__, __LINE__);

	(void)c64_machine_load_sid(muted, tune, 0);
	c64_machine_set_sid_voice_muted(muted, 0, true);
	(void)dd_test_expect(t, c64_machine_sid_voice_muted(muted, 0) && !c64_machine_sid_voice_muted(muted, 1),
	                     "a muted voice reports as muted", __FILE__, __LINE__);
	muted_pcm = render(t, muted, TUNE_FRAMES);
	(void)dd_test_expect(t,
	                     muted_pcm.len == plain_pcm.len &&
	                         memcmp(muted_pcm.p, plain_pcm.p, muted_pcm.len * sizeof(int16_t)) != 0,
	                     "muting a voice changes the output", __FILE__, __LINE__);

	(void)c64_machine_load_sid(silent, tune, 0);
	for (uint32_t v = 0; v < 3; ++v)
	{
		c64_machine_set_sid_voice_muted(silent, v, true);
	}
	silent_pcm = render(t, silent, TUNE_FRAMES);
	(void)dd_test_expect(t, peak_of_second_half(&silent_pcm) * 20 < peak_of_second_half(&plain_pcm),
	                     "muting every voice silences the tune", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_machine_sid_select_song(silent, 2) == DD_OK, "sid_select_song starts another sub-tune",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_machine_sid_voice_muted(silent, 2), "a mute survives a change of sub-tune", __FILE__,
	                     __LINE__);
	c64_machine_set_sid_voice_muted(silent, 2, false);
	(void)dd_test_expect(t, !c64_machine_sid_voice_muted(silent, 2), "a voice can be unmuted", __FILE__, __LINE__);

	pcm_free(t, &plain_pcm);
	pcm_free(t, &muted_pcm);
	pcm_free(t, &silent_pcm);
	c64_test_free(t, plain);
	c64_test_free(t, muted);
	c64_test_free(t, silent);
}

/* select_song answers for a machine with no tune and a song it does not have. */
static void test_select_song_refused(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, c64_machine_sid_select_song(m, 1));
	DD_EXPECT_OK(t, c64_machine_load_sid(m, tune, 0));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_machine_sid_select_song(m, 3));
	DD_EXPECT_EQ_U64(t, 2, c64_machine_sid_song_count(m));
	c64_test_free(t, m);
}

/* reset is a cold start: the KERNAL boots to READY. again and a tune stops. */
static void test_reset_stops_tune(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	(void)c64_machine_load_sid(m, tune, 0);
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	c64_machine_reset(m);
	(void)dd_test_expect(t, !c64_machine_sid_player_active(m), "reset leaves a playing tune", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT),
	                     "reset boots the KERNAL to READY.", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A tune that banks the ROMs out in its init runs with the port's lines outputs, as the KERNAL leaves them, so its writes
   to $01 take. */
static void test_tune_banks(dd_test* t)
{
	/* PSID v1, loaded at $1000: init LDA #$35, STA $01, RTS; play RTS. */
	uint8_t image[120 + 5] = {[0] = 'P',    [1] = 'S',    [2] = 'I',    [3] = 'D',    [5] = 1,     [7] = 118,
	                          [8] = 0x10,   [10] = 0x10,  [12] = 0x10,  [13] = 4,     [15] = 1,    [17] = 1,
	                          [118] = 0xA9, [119] = 0x35, [120] = 0x85, [121] = 0x01, [122] = 0x60};
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, c64_machine_load_sid(m, dd_view_u8_make(image, sizeof image), 0));
	DD_EXPECT_EQ_U64(t, 0x2F, m->st.RAM[0]);
	c64_test_free(t, m);
}

static void test_sid_header_versions(dd_test* t)
{
	uint8_t image[127] = {[0] = 'P',  [1] = 'S',   [2] = 'I', [3] = 'D', [5] = 1,     [7] = 118,
	                      [8] = 0x10, [10] = 0x10, [15] = 2,  [17] = 1,  [118] = 0x60};
	c64_sid_tune info;
	c64_machine* m = c64_test_machine(t);
	const dd_view_u8 v1 = dd_view_u8_make(image, 119);
	DD_EXPECT_OK(t, c64_read_sid_tune(v1, &info));
	if (m != NULL)
	{
		DD_EXPECT_OK(t, c64_machine_load_sid(m, v1, 0));
		DD_EXPECT(t, c64_machine_sid_model(m) == C64_SID_MOS6581);
		c64_machine_set_sid_model(m, C64_SID_MOS8580);
		DD_EXPECT_OK(t, c64_machine_sid_select_song(m, 2));
		DD_EXPECT(t, c64_machine_sid_model(m) == C64_SID_MOS8580);
		c64_test_free(t, m);
	}
	image[5] = 2;
	DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_read_sid_tune(v1, &info));
	DD_EXPECT_STATUS(t, DD_MALFORMED, c64_read_sid_tune(dd_view_u8_make(image, sizeof image), &info));
	image[7] = 124;
	image[8] = 0;
	image[125] = 0x10;
	image[126] = 0x60;
	DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_read_sid_tune(dd_view_u8_make(image, 126), &info));
	DD_EXPECT_OK(t, c64_read_sid_tune(dd_view_u8_make(image, sizeof image), &info));
}

/* A write's place in time is the cycle the instruction writes on: STA abs writes in its fourth cycle. */
static void test_write_lands_on_its_cycle(dd_test* t)
{
	static const uint8_t program[] = {0x8D, 0x18, 0xD4}; /* STA $D418 */
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	int64_t before;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	memcpy(s->RAM + 0x0200, program, sizeof program);
	s->cpu.pc = 0x0200;
	s->cpu.status = C64_FLAG_CONSTANT | C64_FLAG_INTERRUPT;
	c64_machine_set_audio_enabled(m, true);
	before = s->clock_ticks;
	c64_machine_exec(m, 1);
	(void)dd_test_expect(t,
	                     s->sid.write_count == 1 && s->sid.write_queue[0].offset == 0x18 &&
	                         s->sid.write_queue[0].cycle == before + 3,
	                     "SID: a write is queued for the instruction's write cycle", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A write made while the sound is off takes effect at once, and no write queued before it can overtake it when the
   sound comes back on. */
static void test_queued_write_not_overtaking(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	c64_machine_set_audio_enabled(m, true);
	c64_state_sid_write(s, 0x18, 0x0F);
	c64_machine_set_audio_enabled(m, false);
	c64_state_sid_write(s, 0x18, 0x05);
	c64_machine_set_audio_enabled(m, true);
	(void)dd_test_expect(t, s->sid.write_count == 0 && s->sid.filter.vol == 0x05,
	                     "SID: the later write, made with the sound off, is the one the chip keeps", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static const dd_test_case cases[] = {
	{"renders_audio", test_renders_audio},
	{"audio_buffer_too_small", test_audio_buffer_too_small},
	{"tune_playback", test_tune_playback},
	{"player_front_end", test_player_front_end},
	{"read_sid_tune", test_read_sid_tune},
	{"tune_banks", test_tune_banks},
	{"header_versions", test_sid_header_versions},
	{"monitor_hooks", test_monitor_hooks},
	{"select_song_refused", test_select_song_refused},
	{"reset_stops_tune", test_reset_stops_tune},
	{"write_lands_on_its_cycle", test_write_lands_on_its_cycle},
	{"queued_write_not_overtaking", test_queued_write_not_overtaking},
};

const dd_test_suite c64_sid_suite = {"sid", cases, sizeof cases / sizeof cases[0]};
