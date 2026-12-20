/* lib64 by Zac Walker
 *
 * lib64::sid: a tune rendered as a player reads it - its header's texts and details, its samples, the same however
 * often they are read, and each frame's registers kept beside them; it ends where it is told - read through the host's
 * reader under the host's locks; and the lengths found for tunes, scanned once and kept in the caller's cache.
 */

#include "c64_test.h"

#include "lib64/sid_render.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

enum
{
	RATE = C64_SID_SAMPLE_RATE,
	QUIET_TUNE_SIZE = 0x7C + 0x40
};

/* A file that fails: the size it claims, and the status every read answers. */
typedef struct failing_file
{
	uint64_t size;
	dd_status status;
} failing_file;

static uint64_t failing_size(void* ctx)
{
	return ((const failing_file*)ctx)->size;
}

static dd_status failing_read(void* ctx, uint64_t offset, dd_slice_u8 out, size_t* got)
{
	(void)offset;
	(void)out;
	*got = 0;
	return ((const failing_file*)ctx)->status;
}

/* A lock that counts, and notes a use a real lock would deadlock on or refuse: one taken while it is held exclusively,
   taken exclusively while it is held, or let go of when it is not held. */
typedef struct fake_lock
{
	int32_t exclusive;
	int32_t shared;
	uint32_t taken;
	bool misused;
} fake_lock;

static void fake_lock_take(void* ctx, bool exclusive)
{
	fake_lock* l = (fake_lock*)ctx;
	if (l->exclusive != 0 || (exclusive && l->shared != 0))
	{
		l->misused = true;
	}
	if (exclusive)
	{
		++l->exclusive;
	}
	else
	{
		++l->shared;
	}
	++l->taken;
}

static void fake_lock_give(void* ctx, bool exclusive)
{
	fake_lock* l = (fake_lock*)ctx;
	int32_t* held = exclusive ? &l->exclusive : &l->shared;
	if (*held == 0)
	{
		l->misused = true;
		return;
	}
	--*held;
}

static c64_sid_lock lock_of(fake_lock* l)
{
	c64_sid_lock lock;
	lock.lock = fake_lock_take;
	lock.unlock = fake_lock_give;
	lock.ctx = l;
	return lock;
}

static bool lock_settled(const fake_lock* l)
{
	return !l->misused && l->exclusive == 0 && l->shared == 0 && l->taken != 0;
}

static c64_sid_render_config render_config(dd_test* t, const char* path, double seconds)
{
	c64_sid_render_config config;
	memset(&config, 0, sizeof config);
	config.roms = c64_roms_builtin();
	config.path = dd_string_cstr(path);
	config.song = 0;
	config.seconds = seconds;
	config.alloc = t->alloc;
	return config;
}

static c64_sid_render* open_render(dd_test* t, const char* path, double seconds)
{
	const c64_sid_render_config config = render_config(t, path, seconds);
	c64_sid_render* render = NULL;
	if (!DD_EXPECT_OK(t, c64_sid_render_create(&config, t->alloc, &render)))
	{
		return NULL;
	}
	return render;
}

static dd_status load_bytes(c64_sid_render* render, dd_view_u8 bytes)
{
	dd_view_file file;
	dd_file_reader reader;
	file.bytes = bytes;
	reader = dd_view_file_reader(&file);
	return c64_sid_render_load(render, &reader);
}

/* count samples from the test's allocator; empty, with the test failed, when it refuses. */
static dd_slice_i16 samples(dd_test* t, size_t count)
{
	int16_t* p = (int16_t*)dd_alloc(t->alloc, count * sizeof(int16_t));
	(void)DD_EXPECT(t, p != NULL);
	return dd_slice_i16_make(p, count);
}

static void free_samples(dd_test* t, dd_slice_i16 s)
{
	dd_free(t->alloc, s.p, s.len * sizeof(int16_t));
}

static bool all_zero(dd_view_i16 v)
{
	for (size_t i = 0; i < v.len; ++i)
	{
		if (v.p[i] != 0)
		{
			return false;
		}
	}
	return true;
}

/* Several pages of sound and chip state, read and read again, ended where a scan says. */
static void test_render_reads_sound(dd_test* t)
{
	const size_t first_len = 6 * (size_t)RATE;
	const size_t straddle = 32400;
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_sid_render* render = open_render(t, "cybernoid.sid", 7.0);
	const dd_slice_i16 first = samples(t, first_len);
	int16_t again[1000];
	int16_t after[100];
	c64_sid_frame_state frame;
	c64_sid_length silent_end;
	size_t count = 0;
	if (render == NULL || first.p == NULL)
	{
		c64_sid_render_destroy(render, t->alloc);
		free_samples(t, first);
		return;
	}
	(void)dd_test_expect(t, load_bytes(render, tune) == DD_OK, "a tune loads", __FILE__, __LINE__);
	{
		const c64_sid_details details = c64_sid_render_details(render);
		(void)dd_test_expect(t, details.title[0] != '\0' && details.author[0] != '\0',
		                     "its header names it and its author", __FILE__, __LINE__);
		(void)dd_test_expect(t, details.songs >= 1 && details.song >= 1 && details.song <= details.songs,
		                     "it plays one of its tunes", __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     details.clock_hz ==
		                         (details.ntsc ? (uint32_t)C64_NTSC_CLOCK_HZ : (uint32_t)C64_PAL_CLOCK_HZ),
		                     "at the clock it asks for", __FILE__, __LINE__);
	}
	(void)dd_test_expect(t, c64_sid_render_sample_count(render) == 7u * RATE, "it is as long as it is declared",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_sid_render_read(render, 0, first, &count) == DD_OK && count == first_len,
	                     "several pages of sound and chip state render", __FILE__, __LINE__);
	(void)dd_test_expect(t, !all_zero(dd_slice_i16_view(first)), "and it sounds", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_sid_render_read(render, straddle, (dd_slice_i16){again, 1000}, &count) == DD_OK &&
	                         count == 1000 && memcmp(again, first.p + straddle, sizeof again) == 0,
	                     "going back across a page boundary reads what was rendered", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_sid_render_frame_at(render, 0.5, &frame), "the chip's state is kept for each frame",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_sid_render_frame_at(render, 5.5, &frame), "chip state spans more than one page",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, !c64_sid_render_frame_at(render, 6.5, &frame), "but not for one not yet rendered", __FILE__,
	                     __LINE__);

	silent_end.how = C64_SID_END_SILENT;
	silent_end.seconds = 0.5;
	c64_sid_render_set_length(render, silent_end);
	(void)dd_test_expect(t, c64_sid_render_end_found(render) && fabs(c64_sid_render_end_seconds(render) - 0.5) < 0.001,
	                     "a scan ends the tune", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_sid_render_read(render, (uint64_t)(0.6 * RATE), (dd_slice_i16){after, 100}, &count) ==
	                             DD_OK &&
	                         count == 100 && all_zero(dd_view_i16_make(after, 100)),
	                     "and it is silent after its end", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_sid_render_read(render, UINT64_MAX, (dd_slice_i16){after, 100}, &count) == DD_OK &&
	                         count == 0,
	                     "a position outside the stream cannot wrap around", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_test_string_is(c64_sid_render_path(render), "cybernoid.sid") &&
	                         c64_sid_render_requested_song(render) == 0,
	                     "a render keeps its path and the song asked for", __FILE__, __LINE__);
	c64_sid_render_destroy(render, t->alloc);
	free_samples(t, first);
}

static void test_heard_seconds(dd_test* t)
{
	c64_sid_length repeat;
	c64_sid_length unknown;
	repeat.how = C64_SID_END_REPEAT;
	repeat.seconds = 60.0;
	memset(&unknown, 0, sizeof unknown);
	(void)dd_test_expect(t, fabs(c64_sid_heard_seconds(repeat) - (60.0 + C64_SID_FADE_SECONDS)) < 1e-9,
	                     "a tune that repeats is heard through once and faded", __FILE__, __LINE__);
	(void)dd_test_expect(t, fabs(c64_sid_heard_seconds(unknown) - C64_SID_TUNE_SECONDS) < 1e-9,
	                     "and one the scan cannot tell for the usual span", __FILE__, __LINE__);
}

/* A C consumer loads a tune and reads its sound and monitor state, as Diffractor and ImageWalker do. */
static void test_c_consumer(dd_test* t)
{
	int16_t pcm[1024];
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_sid_render* render = open_render(t, "cybernoid.sid", 1.0);
	c64_sid_frame_state frame;
	size_t count = 0;
	bool ok;
	if (render == NULL)
	{
		return;
	}
	ok = load_bytes(render, tune) == DD_OK &&
	     c64_sid_render_read(render, 0, (dd_slice_i16){pcm, 1024}, &count) == DD_OK && count == 1024 &&
	     c64_sid_render_frame_at(render, 0.0, &frame);
	(void)dd_test_expect(t, ok, "C-only consumer loaded a SID and read its sound and monitor state", __FILE__,
	                     __LINE__);
	c64_sid_render_destroy(render, t->alloc);
}

/* What a render will not load, and that the first answer is kept. */
static void test_load_refusals(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	failing_file broken = {4734, DD_IO};
	failing_file huge = {(uint64_t)C64_SID_FILE_MAX + 1, DD_OK};
	dd_file_reader broken_reader;
	dd_file_reader huge_reader;
	c64_sid_render* render;
	int16_t pcm[16];
	size_t count = 99;
	broken_reader.size = failing_size;
	broken_reader.read_at = failing_read;
	broken_reader.ctx = &broken;
	huge_reader = broken_reader;
	huge_reader.ctx = &huge;

	render = open_render(t, "unreadable.sid", 2.0);
	if (render != NULL)
	{
		(void)dd_test_expect(t, c64_sid_render_load(render, &broken_reader) == DD_IO,
		                     "a file the host cannot read is no tune", __FILE__, __LINE__);
		(void)dd_test_expect(t, load_bytes(render, tune) == DD_IO, "and the render keeps that answer", __FILE__,
		                     __LINE__);
		(void)dd_test_expect(t,
		                     c64_sid_render_read(render, 0, (dd_slice_i16){pcm, 16}, &count) == DD_NOT_FOUND &&
		                         count == 0 && c64_sid_render_sample_count(render) == 0,
		                     "a render with no tune has no sound", __FILE__, __LINE__);
		c64_sid_render_destroy(render, t->alloc);
	}
	render = open_render(t, "example.prg", 2.0);
	if (render != NULL)
	{
		(void)dd_test_expect(t, load_bytes(render, prg) == DD_UNSUPPORTED, "nor is a program", __FILE__, __LINE__);
		c64_sid_render_destroy(render, t->alloc);
	}
	render = open_render(t, "empty.sid", 2.0);
	if (render != NULL)
	{
		DD_EXPECT_STATUS(t, DD_TRUNCATED, load_bytes(render, dd_view_u8_make(NULL, 0)));
		c64_sid_render_destroy(render, t->alloc);
	}
	render = open_render(t, "huge.sid", 2.0);
	if (render != NULL)
	{
		DD_EXPECT_STATUS(t, DD_TOO_LARGE, c64_sid_render_load(render, &huge_reader));
		c64_sid_render_destroy(render, t->alloc);
	}
	render = open_render(t, "later.sid", 2.0);
	if (render != NULL)
	{
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_sid_render_load(render, NULL));
		DD_EXPECT_OK(t, load_bytes(render, tune));
		DD_EXPECT_OK(t, c64_sid_render_load(render, NULL));
		c64_sid_render_destroy(render, t->alloc);
	}
}

/* A render placed in a block of the caller's, and the configs it cannot take. */
static void test_render_instance(dd_test* t)
{
	static uint64_t block[8192]; /* 64 KiB, aligned to 8 */
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	c64_sid_render_config config = render_config(t, "cybernoid.sid", 1.0);
	c64_sid_render_config bad;
	dd_allocator no_free = *t->alloc;
	fake_lock half;
	c64_sid_render* render = NULL;
	const size_t size = c64_sid_render_size(&config);
	int16_t pcm[256];
	size_t count = 0;
	memset(&half, 0, sizeof half);
	no_free.free = NULL;

	(void)DD_EXPECT(t, size > 0 && size <= sizeof block);
	bad = config;
	bad.path = dd_string_make(NULL, 0);
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	bad = config;
	bad.seconds = -1.0;
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	bad = config;
	bad.seconds = HUGE_VAL;
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	bad = config;
	bad.alloc = NULL;
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	bad = config;
	bad.alloc = &no_free;
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	bad = config;
	bad.rendering = lock_of(&half);
	bad.rendering.unlock = NULL;
	DD_EXPECT_EQ_U64(t, 0, c64_sid_render_size(&bad));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 c64_sid_render_init(dd_slice_u8_make((uint8_t*)block, sizeof block), &bad, &render));

	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 c64_sid_render_init(dd_slice_u8_make((uint8_t*)block, size - 1), &config, &render));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 c64_sid_render_init(dd_slice_u8_make((uint8_t*)block + 1, sizeof block - 8), &config, &render));
	if (DD_EXPECT_OK(t, c64_sid_render_init(dd_slice_u8_make((uint8_t*)block, sizeof block), &config, &render)))
	{
		(void)dd_test_expect(t,
		                     load_bytes(render, tune) == DD_OK &&
		                         c64_sid_render_read(render, 0, (dd_slice_i16){pcm, 256}, &count) == DD_OK &&
		                         count == 256,
		                     "a render placed in the caller's block loads and reads", __FILE__, __LINE__);
		c64_sid_render_close(render);
		(void)dd_test_expect(t, t->tally.live_count == 0,
		                     "closing it gives back what it took from the config's allocator", __FILE__, __LINE__);
	}
}

typedef struct render_run
{
	dd_view_u8 tune;
} render_run;

static dd_status render_through(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const render_run* run = (const render_run*)ctx;
	c64_sid_render_config config;
	c64_sid_render* render = NULL;
	int16_t pcm[4096];
	size_t count = 0;
	dd_status status;
	(void)t;
	memset(&config, 0, sizeof config);
	config.roms = c64_roms_builtin();
	config.path = dd_string_cstr("cybernoid.sid");
	config.seconds = 2.0;
	config.alloc = alloc;
	status = c64_sid_render_create(&config, alloc, &render);
	if (status == DD_OK)
	{
		status = load_bytes(render, run->tune);
	}
	if (status == DD_OK)
	{
		status = c64_sid_render_read(render, 0, (dd_slice_i16){pcm, 4096}, &count);
	}
	if (status == DD_OK)
	{
		/* Far enough on to take another page. */
		status = c64_sid_render_read(render, 40000, (dd_slice_i16){pcm, 4096}, &count);
	}
	c64_sid_render_destroy(render, alloc);
	return status;
}

/* Every allocation a render makes may be refused, and then the call says so and the render gives everything back. */
static void test_render_refused(dd_test* t)
{
	render_run run;
	run.tune = dd_test_fixture(t, "cybernoid.sid");
	dd_test_refuse_each(t, render_through, &run);
}

/* The host's locks are taken and let go of in pairs, never one inside itself. */
static void test_render_locks(dd_test* t)
{
	const dd_view_u8 tune = dd_test_fixture(t, "cybernoid.sid");
	fake_lock rendering;
	fake_lock data;
	c64_sid_render_config config = render_config(t, "cybernoid.sid", 2.0);
	c64_sid_render* render = NULL;
	c64_sid_frame_state frames[4];
	c64_sid_voice_mix mix;
	c64_sid_length end;
	int16_t pcm[512];
	size_t count = 0;
	memset(&rendering, 0, sizeof rendering);
	memset(&data, 0, sizeof data);
	config.rendering = lock_of(&rendering);
	config.data = lock_of(&data);
	if (!DD_EXPECT_OK(t, c64_sid_render_create(&config, t->alloc, &render)))
	{
		return;
	}
	DD_EXPECT_OK(t, load_bytes(render, tune));
	DD_EXPECT_OK(t, c64_sid_render_read(render, 0, (dd_slice_i16){pcm, 512}, &count));
	(void)c64_sid_render_details(render);
	(void)c64_sid_render_sample_count(render);
	(void)c64_sid_render_frames_before(render, 0.01, (c64_sid_frame_slice){frames, 4});
	(void)c64_sid_render_samples_before(render, 0.01, (dd_slice_i16){pcm, 512});
	memset(&mix, 0, sizeof mix);
	mix.solo = 1;
	c64_sid_render_mix(render, mix);
	end.how = C64_SID_END_REPEAT;
	end.seconds = 1.0;
	c64_sid_render_set_length(render, end);
	(void)c64_sid_render_end_seconds(render);
	(void)c64_sid_render_end_found(render);
	(void)dd_test_expect(t, lock_settled(&rendering) && lock_settled(&data),
	                     "a render takes the host's locks in pairs, never inside themselves", __FILE__, __LINE__);
	c64_sid_render_destroy(render, t->alloc);
}

static void test_voice_mix(dd_test* t)
{
	c64_sid_voice_mix mix;
	memset(&mix, 0, sizeof mix);
	mix.solo = -1;
	mix.muted[1] = true;
	(void)DD_EXPECT(t, !c64_sid_voice_is_silent(mix, 0) && c64_sid_voice_is_silent(mix, 1) &&
	                       !c64_sid_voice_is_silent(mix, 2) && !c64_sid_voice_is_silent(mix, 3));
	mix.solo = 2;
	(void)DD_EXPECT(t, c64_sid_voice_is_silent(mix, 0) && c64_sid_voice_is_silent(mix, 1) &&
	                       !c64_sid_voice_is_silent(mix, 2));
}

/* A header's texts are ISO-8859-1, which a composer's name needs for its accents. */
static void test_texts(dd_test* t)
{
	uint8_t header[0x7C];
	c64_sid_header_texts texts;
	memset(header, 0, sizeof header);
	c64_test_put_text(dd_slice_u8_make(header, sizeof header), 0x16, "Tune");
	header[0x36] = 'J';
	header[0x37] = 0xF8; /* ø */
	header[0x38] = 'r';
	texts = c64_sid_read_header_texts(dd_view_u8_make(header, sizeof header));
	(void)dd_test_expect(t, strcmp(texts.title, "Tune") == 0, "the title", __FILE__, __LINE__);
	(void)dd_test_expect(t, strcmp(texts.author, "J\xC3\xB8r") == 0, "an accented author in UTF-8", __FILE__, __LINE__);
	(void)dd_test_expect(t, strcmp(c64_sid_note_name(0x1D45, C64_PAL_CLOCK_HZ).text, "A4") == 0, "a voice's note",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, strcmp(c64_sid_waveform_name(0x41).text, "PULSE") == 0, "and its waveform", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, c64_test_string_is(c64_sid_chip_name(true), "MOS 8580"), "the chip", __FILE__, __LINE__);
}

static bool stop_at_once(void* ctx, uint64_t done, uint64_t total)
{
	(void)done;
	(void)total;
	*(bool*)ctx = true;
	return false;
}

/* A scan the caller stops says so, and publishes no length. */
static void test_cancelled_scan(dd_test* t)
{
	const dd_view_u8 file = dd_test_fixture(t, "cybernoid.sid");
	const c64_roms roms = c64_roms_builtin();
	bool called = false;
	dd_progress progress;
	c64_sid_length length;
	dd_arena scratch;
	dd_status status;
	progress.report = stop_at_once;
	progress.ctx = &called;
	length.how = C64_SID_END_REPEAT;
	length.seconds = 1.0;
	dd_arena_init_growable(&scratch, t->alloc, 0);
	status = c64_sid_scan_length(file, 0, 10.0, &roms, &progress, &scratch, &length);
	dd_arena_free(&scratch);
	(void)dd_test_expect(t, status == DD_CANCELLED && called && length.how == C64_SID_END_REPEAT,
	                     "a cancelled scan publishes no length", __FILE__, __LINE__);
}

/* A PSID that sounds a moment and then goes quiet: init sets the volume and gates a triangle with no sustain, which
   decays within a second; play does nothing. A scan finds its silence some twenty seconds of emulated time later. */
static void make_quiet_tune(dd_slice_u8 tune, uint8_t variant)
{
	static const uint8_t code[] = {
		0xA9, 0x0F, 0x8D, 0x18, 0xD4, /* volume 15 */
		0xA9, 0x20, 0x8D, 0x01, 0xD4, /* a frequency */
		0xA9, 0x09, 0x8D, 0x05, 0xD4, /* attack 0, decay 9: some 40 frames */
		0xA9, 0x00, 0x8D, 0x06, 0xD4, /* sustain 0, release 0 */
		0xA9, 0x11, 0x8D, 0x04, 0xD4, /* triangle, gate */
		0x60,                         /* RTS */
	};
	uint8_t* const file = tune.p;
	C64_CHECK(tune.len == (size_t)QUIET_TUNE_SIZE);
	memset(file, 0, tune.len);
	c64_test_put_text(tune, 0, "PSID");
	file[0x05] = 2;    /* version */
	file[0x07] = 0x7C; /* the data's offset */
	file[0x08] = 0x10; /* load $1000 */
	file[0x0A] = 0x10; /* init $1000 */
	file[0x0C] = 0x10;
	file[0x0D] = 0x30; /* play $1030 */
	file[0x0F] = 1;    /* one song */
	file[0x11] = 1;    /* starting on it */
	c64_test_put_text(tune, 0x16, "QUIET");
	file[0x77] = 0x14; /* PAL, a 6581 */
	memcpy(file + 0x7C, code, sizeof code);
	file[0x7C + 0x30] = 0x60; /* play: RTS */
	file[0x7C + 0x3F] = variant;
}

static bool count_reports(void* ctx, uint64_t done, uint64_t total)
{
	(void)done;
	(void)total;
	++*(uint32_t*)ctx;
	return true;
}

static dd_status find_length(dd_test* t, c64_sid_length_cache* cache, dd_view_u8 tune, const dd_progress* progress,
                             c64_sid_length* out)
{
	const c64_roms roms = c64_roms_builtin();
	dd_view_file file;
	dd_file_reader reader;
	dd_arena scratch;
	dd_status status;
	file.bytes = tune;
	reader = dd_view_file_reader(&file);
	dd_arena_init_growable(&scratch, t->alloc, 0);
	status = c64_sid_find_length(cache, &reader, 0, &roms, progress, &scratch, out);
	dd_arena_free(&scratch);
	return status;
}

/* A length is scanned once for a tune's bytes and song, and found again in the cache; other bytes are scanned again,
   and a cancelled scan is not kept. */
static void test_length_cache(dd_test* t)
{
	uint8_t quiet[QUIET_TUNE_SIZE];
	uint8_t other[QUIET_TUNE_SIZE];
	c64_sid_length_cache* cache = (c64_sid_length_cache*)dd_alloc(t->alloc, sizeof(c64_sid_length_cache));
	fake_lock lock;
	uint32_t reports = 0;
	bool called = false;
	dd_progress counting;
	dd_progress stopping;
	c64_sid_length first;
	c64_sid_length again;
	if (!DD_EXPECT(t, cache != NULL))
	{
		return;
	}
	memset(&lock, 0, sizeof lock);
	c64_sid_length_cache_init(cache, lock_of(&lock));
	make_quiet_tune(dd_slice_u8_make(quiet, sizeof quiet), 0);
	make_quiet_tune(dd_slice_u8_make(other, sizeof other), 1);
	counting.report = count_reports;
	counting.ctx = &reports;
	stopping.report = stop_at_once;
	stopping.ctx = &called;

	(void)dd_test_expect(t,
	                     find_length(t, cache, dd_view_u8_make(quiet, sizeof quiet), &counting, &first) == DD_OK &&
	                         first.how == C64_SID_END_SILENT && first.seconds > 0.0 && first.seconds < 5.0 &&
	                         reports != 0 && cache->count == 1,
	                     "a quiet tune's length is found in its silence, and kept", __FILE__, __LINE__);
	reports = 0;
	(void)dd_test_expect(t,
	                     find_length(t, cache, dd_view_u8_make(quiet, sizeof quiet), &counting, &again) == DD_OK &&
	                         reports == 0 && again.how == first.how && fabs(again.seconds - first.seconds) < 1e-12,
	                     "the same bytes are found in the cache, unscanned", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     find_length(t, cache, dd_view_u8_make(other, sizeof other), &stopping, &again) ==
	                             DD_CANCELLED &&
	                         called && cache->count == 1,
	                     "a changed file is scanned again, and a cancelled scan is not kept", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     find_length(t, NULL, dd_view_u8_make(other, sizeof other), NULL, &again) == DD_OK &&
	                         again.how == C64_SID_END_SILENT,
	                     "a search with no cache scans", __FILE__, __LINE__);
	(void)dd_test_expect(t, lock_settled(&lock), "the cache's lock is taken and let go of in pairs", __FILE__,
	                     __LINE__);
	DD_EXPECT_STATUS(t, DD_TRUNCATED, find_length(t, cache, dd_view_u8_make(NULL, 0), NULL, &again));
	dd_free(t->alloc, cache, sizeof(c64_sid_length_cache));
}

typedef struct scan_run
{
	uint8_t tune[QUIET_TUNE_SIZE];
} scan_run;

static dd_status scan_through(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const scan_run* run = (const scan_run*)ctx;
	const c64_roms roms = c64_roms_builtin();
	dd_arena scratch;
	c64_sid_length length;
	dd_status status;
	(void)t;
	dd_arena_init_growable(&scratch, alloc, 0);
	status = c64_sid_scan_length(dd_view_u8_make(run->tune, sizeof run->tune), 0, 2.0, &roms, NULL, &scratch, &length);
	dd_arena_free(&scratch);
	return status;
}

/* Every allocation a scan's scratch makes may be refused, and then the scan says so. */
static void test_scan_refused(dd_test* t)
{
	scan_run run;
	make_quiet_tune(dd_slice_u8_make(run.tune, sizeof run.tune), 0);
	dd_test_refuse_each(t, scan_through, &run);
}

static const dd_test_case cases[] = {
	{"render_reads_sound", test_render_reads_sound},
	{"heard_seconds", test_heard_seconds},
	{"c_consumer", test_c_consumer},
	{"load_refusals", test_load_refusals},
	{"render_instance", test_render_instance},
	{"render_refused", test_render_refused},
	{"render_locks", test_render_locks},
	{"voice_mix", test_voice_mix},
	{"texts", test_texts},
	{"cancelled_scan", test_cancelled_scan},
	{"length_cache", test_length_cache},
	{"scan_refused", test_scan_refused},
};

const dd_test_suite c64_sid_render_suite = {"sid_render", cases, sizeof cases / sizeof cases[0]};
