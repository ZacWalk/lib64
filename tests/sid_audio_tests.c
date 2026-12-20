/* lib64 by Zac Walker
 *
 * The SID's sound: what the resampler lets through, the filter's resonance and cutoff curves, a voice's level, and a
 * tune's clock and frame rate, PAL or NTSC. A voice is programmed straight into the chip while the CPU idles, so nothing
 * but the chip shapes what is heard.
 */

#include "c64_test.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum
{
	SPECTRUM_SAMPLES = 16384,
	SETTLE_SAMPLES = 11025, /* a quarter of a second */
	FRAME_SAMPLES = 4096,
	TEST_PSID_SIZE = 0x7C + 0x20 + 4
};

static const double test_pi = 3.14159265358979323846;

/* out.len samples at 44.1 kHz of voice 1, after a quarter of a second to settle, into out. */
static bool render_voice(dd_test* t, c64_sid_model model, uint16_t frequency, uint8_t control, uint8_t res_filt,
                         uint8_t mode_vol, uint16_t cutoff, dd_slice_f64 out)
{
	int16_t buffer[FRAME_SAMPLES];
	c64_machine* m = c64_test_machine(t);
	c64_sid_chip* sid;
	size_t have = 0;
	size_t skipped = 0;
	bool ok = true;
	if (m == NULL)
	{
		return false;
	}
	m->st.raw_ram = true;
	m->st.RAM[0x0200] = 0x4C; /* JMP $0200 */
	m->st.RAM[0x0201] = 0x00;
	m->st.RAM[0x0202] = 0x02;
	m->st.cpu.pc = 0x0200;
	c64_machine_set_sid_model(m, model);
	c64_machine_set_audio_enabled(m, true);

	sid = &m->st.sid;
	c64_sid_chip_write_now(sid, 0x15, (uint8_t)(cutoff & 0x07));
	c64_sid_chip_write_now(sid, 0x16, (uint8_t)(cutoff >> 3));
	c64_sid_chip_write_now(sid, 0x17, res_filt);
	c64_sid_chip_write_now(sid, 0x18, mode_vol);
	c64_sid_chip_write_now(sid, 0x00, (uint8_t)(frequency & 0xFF));
	c64_sid_chip_write_now(sid, 0x01, (uint8_t)(frequency >> 8));
	c64_sid_chip_write_now(sid, 0x02, 0x00);
	c64_sid_chip_write_now(sid, 0x03, 0x08); /* 50% pulse width */
	c64_sid_chip_write_now(sid, 0x05, 0x00);
	c64_sid_chip_write_now(sid, 0x06, 0xF0);
	c64_sid_chip_write_now(sid, 0x04, control);

	while (have < out.len && ok)
	{
		size_t n = 0;
		c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
		ok = DD_EXPECT_OK(t, c64_machine_generate_audio(m, (dd_slice_i16){buffer, FRAME_SAMPLES}, &n));
		for (size_t i = 0; i < n && have < out.len; ++i)
		{
			if (skipped < SETTLE_SAMPLES)
			{
				++skipped;
			}
			else
			{
				out.p[have++] = buffer[i];
			}
		}
	}
	c64_test_free(t, m);
	return ok;
}

/* count doubles from the test's allocator; empty, with the test failed, when it refuses. */
static dd_slice_f64 doubles(dd_test* t, size_t count)
{
	double* p = (double*)dd_alloc(t->alloc, count * sizeof(double));
	(void)DD_EXPECT(t, p != NULL);
	return dd_slice_f64_make(p, count);
}

static void free_doubles(dd_test* t, dd_slice_f64 d)
{
	dd_free(t->alloc, d.p, d.len * sizeof(double));
}

/* The power at each of the n / 2 bins of a Blackman-Harris windowed signal of n samples, by an in-place radix-2 FFT,
   into power, which holds n / 2. The window's side lobes are 92 dB down, below anything the checks measure. n is a power
   of two. */
static bool power_spectrum(dd_test* t, dd_view_f64 samples, dd_slice_f64 power)
{
	const size_t n = samples.len;
	const dd_slice_f64 real = doubles(t, n);
	const dd_slice_f64 imaginary = doubles(t, n);
	double* const re = real.p;
	double* const im = imaginary.p;
	if (re == NULL || im == NULL || !DD_EXPECT(t, power.len >= n / 2))
	{
		free_doubles(t, real);
		free_doubles(t, imaginary);
		return false;
	}
	for (size_t i = 0; i < n; ++i)
	{
		const double x = 2.0 * test_pi * (double)i / (double)(n - 1);
		const double w = 0.35875 - 0.48829 * cos(x) + 0.14128 * cos(2 * x) - 0.01168 * cos(3 * x);
		re[i] = samples.p[i] * w;
		im[i] = 0.0;
	}
	for (size_t i = 1, j = 0; i < n; ++i)
	{
		size_t bit = n >> 1;
		for (; (j & bit) != 0; bit >>= 1)
		{
			j ^= bit;
		}
		j ^= bit;
		if (i < j)
		{
			const double swap = re[i];
			re[i] = re[j];
			re[j] = swap;
		}
	}
	for (size_t len = 2; len <= n; len <<= 1)
	{
		for (size_t i = 0; i < n; i += len)
		{
			for (size_t k = 0; k < len / 2; ++k)
			{
				const double angle = -2.0 * test_pi * (double)k / (double)len;
				const double c = cos(angle);
				const double s = sin(angle);
				const size_t a = i + k;
				const size_t b = a + len / 2;
				const double vr = re[b] * c - im[b] * s;
				const double vi = re[b] * s + im[b] * c;
				re[b] = re[a] - vr;
				im[b] = im[a] - vi;
				re[a] += vr;
				im[a] += vi;
			}
		}
	}
	for (size_t i = 0; i < n / 2; ++i)
	{
		power.p[i] = re[i] * re[i] + im[i] * im[i];
	}
	free_doubles(t, real);
	free_doubles(t, imaginary);
	return true;
}

/* A sawtooth's harmonics run far past 22 kHz, and any the resampler lets through fold back between the real ones as
   inharmonic grit. The chip computes its waveforms once a cycle, so it has aliases of its own clock; a period of exactly
   512 cycles puts those on the harmonics, leaving only what the resampler adds between them. */
static void test_sawtooth_aliases(dd_test* t)
{
	const size_t n = SPECTRUM_SAMPLES;
	const double bin_hz = 44100.0 / (double)n;
	const uint16_t frequency = 0x8000; /* 512 cycles: 1924 Hz */
	const double f0 = frequency * (double)C64_PAL_CLOCK_HZ / 16777216.0;
	const dd_slice_f64 samples = doubles(t, n);
	const dd_slice_f64 power = doubles(t, n / 2);
	double harmonic = 0.0;
	double other = 0.0;
	if (samples.p != NULL && power.p != NULL &&
	    render_voice(t, C64_SID_MOS8580, frequency, 0x21, 0x00, 0x0F, 0, samples) &&
	    power_spectrum(t, dd_slice_f64_view(samples), power))
	{
		char note[96];
		double aliases_db;
		for (size_t bin = (size_t)(100 / bin_hz); bin < (size_t)(19000 / bin_hz); ++bin)
		{
			const double hz = (double)bin * bin_hz;
			const double nearest = round(hz / f0) * f0;
			if (nearest > 0 && fabs(hz - nearest) <= 8 * bin_hz)
			{
				harmonic += power.p[bin];
			}
			else
			{
				other += power.p[bin];
			}
		}
		aliases_db = 10.0 * log10(other / harmonic);
		(void)snprintf(note, sizeof note, "sawtooth aliases: %.1f dB", aliases_db);
		dd_test_note(t, note);
		(void)dd_test_expect(t, aliases_db < -60.0, "SID: a high sawtooth's aliases stay 60 dB below its harmonics",
		                     __FILE__, __LINE__);
	}
	free_doubles(t, samples);
	free_doubles(t, power);
}

/* The filter's resonance shapes the peak; it must not turn the pass band down. */
static void test_resonance_keeps_pass_band(dd_test* t)
{
	const size_t n = SPECTRUM_SAMPLES;
	const uint16_t frequency = 3746; /* 220 Hz */
	const dd_slice_f64 flat = doubles(t, n);
	const dd_slice_f64 resonant = doubles(t, n);
	if (flat.p != NULL && resonant.p != NULL &&
	    render_voice(t, C64_SID_MOS8580, frequency, 0x21, 0x01, 0x1F, 2047, flat) &&
	    render_voice(t, C64_SID_MOS8580, frequency, 0x21, 0xF1, 0x1F, 2047, resonant))
	{
		char note[96];
		const double change_db = 20.0 * log10(c64_test_rms(dd_slice_f64_view(resonant)) /
		                                      c64_test_rms(dd_slice_f64_view(flat)));
		(void)snprintf(note, sizeof note, "resonance 15 vs 0 in the pass band: %.2f dB", change_db);
		dd_test_note(t, note);
		(void)dd_test_expect(t, fabs(change_db) < 1.5, "SID: full resonance leaves the filter's pass band level",
		                     __FILE__, __LINE__);
	}
	free_doubles(t, flat);
	free_doubles(t, resonant);
}

/* The cutoff curves cover the ranges the chips are measured at. */
static void test_cutoff_curves(dd_test* t)
{
	bool rising = true;
	for (int32_t fc = 1; fc < 2048; ++fc)
	{
		rising = rising && c64_sid_filter_cutoff_hz(true, fc) > c64_sid_filter_cutoff_hz(true, fc - 1) &&
		         c64_sid_filter_cutoff_hz(false, fc) > c64_sid_filter_cutoff_hz(false, fc - 1);
	}
	(void)dd_test_expect(t, rising, "SID: both cutoff curves rise with FC", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_sid_filter_cutoff_hz(true, 0) > 180 && c64_sid_filter_cutoff_hz(true, 0) < 300 &&
	                         c64_sid_filter_cutoff_hz(true, 2047) > 15000 &&
	                         c64_sid_filter_cutoff_hz(true, 1024) > 4000 && c64_sid_filter_cutoff_hz(true, 1024) < 8000,
	                     "SID: the 6581 filter never closes below 200 Hz and opens past 15 kHz", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_sid_filter_cutoff_hz(false, 0) < 50 && c64_sid_filter_cutoff_hz(false, 2047) > 12000 &&
	                         c64_sid_filter_cutoff_hz(false, 2047) < 13000,
	                     "SID: the 8580 filter runs from near 0 Hz to 12.5 kHz", __FILE__, __LINE__);
}

/* A full-scale voice sits well inside 16 bits, leaving room for three. */
static void test_voice_level(dd_test* t)
{
	const size_t n = SPECTRUM_SAMPLES;
	const dd_slice_f64 saw = doubles(t, n);
	if (saw.p != NULL && render_voice(t, C64_SID_MOS8580, 3746, 0x21, 0x00, 0x0F, 0, saw))
	{
		char note[96];
		double peak = 0.0;
		for (size_t i = 0; i < saw.len; ++i)
		{
			peak = fabs(saw.p[i]) > peak ? fabs(saw.p[i]) : peak;
		}
		(void)snprintf(note, sizeof note, "full-scale sawtooth peak: %.0f", peak);
		dd_test_note(t, note);
		(void)dd_test_expect(t, peak > 5000 && peak < 9000,
		                     "SID: a full-scale voice peaks near a quarter of full scale", __FILE__, __LINE__);
	}
	free_doubles(t, saw);
}

static void put_be16(dd_slice_u8 file, size_t at, uint16_t v)
{
	const dd_slice_u8 field = c64_slice_u8_sub(file, at, 2);
	field.p[0] = (uint8_t)(v >> 8);
	field.p[1] = (uint8_t)(v & 0xFF);
}

/* A PSID image with one tune: init plays a 1 kHz triangle - at the tune's clock - on voice 1, and play counts its calls
   at $C000. */
static void make_test_psid(bool ntsc, bool cia_timed, dd_slice_u8 file)
{
	const double clock = ntsc ? (double)C64_NTSC_CLOCK_HZ : (double)C64_PAL_CLOCK_HZ;
	const uint16_t freq = (uint16_t)round(1000.0 * 16777216.0 / clock);
	const uint8_t code[] = {
		0xA9, 0x0F,
		0x8D, 0x18,
		0xD4, /* volume 15 */
		0xA9, (uint8_t)(freq & 0xFF),
		0x8D, 0x00,
		0xD4, /* frequency */
		0xA9, (uint8_t)(freq >> 8),
		0x8D, 0x01,
		0xD4, 0xA9,
		0x00, 0x8D,
		0x05, 0xD4, /* attack and decay */
		0xA9, 0xF0,
		0x8D, 0x06,
		0xD4, /* sustain and release */
		0xA9, 0x11,
		0x8D, 0x04,
		0xD4, /* triangle, gate */
		0x60, /* RTS */
	};
	static const uint8_t play[] = {0xEE, 0x00, 0xC0, 0x60}; /* INC $C000: RTS */
	C64_CHECK(file.len == (size_t)TEST_PSID_SIZE);
	memset(file.p, 0, file.len);
	memcpy(file.p, "PSID", 4);
	put_be16(file, 0x04, 2);      /* version */
	put_be16(file, 0x06, 0x7C);   /* data offset */
	put_be16(file, 0x08, 0x1000); /* load */
	put_be16(file, 0x0A, 0x1000); /* init */
	put_be16(file, 0x0C, 0x1020); /* play */
	put_be16(file, 0x0E, 1);      /* songs */
	put_be16(file, 0x10, 1);      /* start song */
	file.p[0x15] = cia_timed ? 1 : 0;
	memcpy(file.p + 0x16, "CLOCK TEST", 10);
	put_be16(file, 0x76, (uint16_t)((ntsc ? 0x08 : 0x04) | 0x10)); /* the clock; a 6581 */
	memcpy(file.p + 0x7C, code, sizeof code);
	memset(file.p + 0x7C + sizeof code, 0xEA, 0x20 - sizeof code);
	memcpy(file.p + 0x7C + 0x20, play, sizeof play);
}

/* An NTSC tune runs at the NTSC clock, its pitch, and frame rate, its tempo. */
static void tune_clock(dd_test* t, bool ntsc)
{
	const size_t cap = 50000;
	uint8_t image[TEST_PSID_SIZE];
	int16_t buffer[FRAME_SAMPLES];
	const double clock = ntsc ? (double)C64_NTSC_CLOCK_HZ : (double)C64_PAL_CLOCK_HZ;
	const int32_t rate = ntsc ? 60 : 50;
	c64_machine* m;
	dd_slice_i16 pcm;
	size_t len = 0;
	int64_t cycles = 0;
	int32_t calls;
	int32_t crossings = 0;
	uint8_t calls_before;
	bool loaded;
	double hz;
	char note[96];

	make_test_psid(ntsc, false, dd_slice_u8_make(image, sizeof image));
	m = c64_test_machine(t);
	pcm = dd_slice_i16_make((int16_t*)dd_alloc(t->alloc, cap * sizeof(int16_t)), cap);
	if (m == NULL || !DD_EXPECT(t, pcm.p != NULL))
	{
		c64_test_free(t, m);
		dd_free(t->alloc, pcm.p, pcm.len * sizeof(int16_t));
		return;
	}
	loaded = c64_machine_load_sid(m, dd_view_u8_make(image, sizeof image), 0) == DD_OK;
	calls_before = m->st.RAM[0xC000];
	while (cycles < (int64_t)clock)
	{
		size_t got = 0;
		c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
		cycles += C64_PAL_CYCLES_PER_FRAME;
		if (c64_machine_generate_audio(m, (dd_slice_i16){buffer, FRAME_SAMPLES}, &got) != DD_OK)
		{
			break;
		}
		for (size_t i = 0; i < got && len < pcm.len; ++i)
		{
			pcm.p[len++] = buffer[i];
		}
	}
	calls = (uint8_t)(m->st.RAM[0xC000] - calls_before);

	/* Zero crossings over the second half: twice the tone's frequency. */
	for (size_t i = len / 2 + 1; i < len; ++i)
	{
		if ((pcm.p[i - 1] < 0) != (pcm.p[i] < 0))
		{
			++crossings;
		}
	}
	hz = (double)crossings / 2.0 / ((double)(len / 2) / 44100.0);
	(void)snprintf(note, sizeof note, "%s tune: %" PRId32 " play calls, %.1f Hz", ntsc ? "NTSC" : "PAL", calls, hz);
	dd_test_note(t, note);
	(void)dd_test_expect(t, loaded && calls >= rate - 1 && calls <= rate + 1,
	                     ntsc ? "SID: an NTSC tune's play routine runs 60 times a second"
	                          : "SID: a PAL tune's play routine runs 50 times a second",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, hz > 990 && hz < 1010,
	                     ntsc ? "SID: an NTSC tune sounds at its own pitch" : "SID: a PAL tune sounds at its own pitch",
	                     __FILE__, __LINE__);
	dd_free(t->alloc, pcm.p, pcm.len * sizeof(int16_t));
	c64_test_free(t, m);
}

static void test_pal_tune_clock(dd_test* t)
{
	tune_clock(t, false);
}

static void test_ntsc_tune_clock(dd_test* t)
{
	tune_clock(t, true);
}

static const dd_test_case cases[] = {
	{"sawtooth_aliases", test_sawtooth_aliases}, {"resonance_keeps_pass_band", test_resonance_keeps_pass_band},
	{"cutoff_curves", test_cutoff_curves},       {"voice_level", test_voice_level},
	{"pal_tune_clock", test_pal_tune_clock},     {"ntsc_tune_clock", test_ntsc_tune_clock},
};

const dd_test_suite c64_sid_audio_suite = {"sid_audio", cases, sizeof cases / sizeof cases[0]};
