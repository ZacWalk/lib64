#include "sid.h"

#include "c64_base.h"

#include <math.h>
#include <string.h>

/* ===========================================================================
 * Shared waveform + combined-waveform pulldown tables
 * =========================================================================== */

static const double pi = 3.14159265358979323846;

/* What the chip's code loads its counters with, by model, and the most each holds. */
enum
{
	/* Cycles from TEST set to the noise shift register's fading to ones. */
	SHIFT_RESET_6581 = 50000,
	SHIFT_RESET_8580 = 986000,
	/* Cycles from TEST cleared to a voice's output, its waveform off, fading. */
	FLOATING_TTL_6581 = 54000,
	FLOATING_TTL_8580 = 800000,
	/* Cycles the bus holds the value last on it. */
	BUS_TTL_6581 = 0x01D00,
	BUS_TTL_8580 = 0xA2000,
	/* The wait for the next hard sync where none is due. */
	SYNC_NONE_DUE = 0x7FFFFFFF
};

typedef struct wave_config
{
	int32_t dist_func; /* 0 exponential, 1 linear, 2 quadratic */
	double threshold;
	double topbit;
	double pulsestrength;
	double distance1;
	double distance2;
} wave_config;

/* Monte-Carlo derived combined-waveform parameters (AVERAGE), [model][waveform],
   waveform order: TS ($3), PT ($5), PS ($6), PTS ($7), NP ($C). */
static const wave_config config_average[2][5] = {
	{
		{0, 0.877322257, 1.11349654, 0, 2.14537621, 9.08618164},
		{1, 0.941692829, 1, 1.80072665, 0.033124879, 0.232303441},
		{1, 1.66494179, 1.03760982, 5.62705326, 0.291590303, 0.283631504},
		{1, 1.09762526, 0.975265801, 1.52196741, 0.151528224, 0.841949463},
		{0, 0.96, 1, 2.5, 1.1, 1.2},
	},
	{
		{0, 0.853578329, 1.09615636, 0, 1.8819375, 6.80794907},
		{0, 0.929835618, 1, 1.12836814, 1.10453653, 1.48065746},
		{2, 0.911938608, 0.996440411, 1.2278074, 0.000117214302, 0.18948476},
		{0, 0.938004673, 1.04827631, 1.21178246, 0.915959001, 1.42698038},
		{0, 0.95, 1, 1.15, 1, 1.45},
	},
};

static double dist_func(int32_t func, double distance, int32_t i)
{
	switch (func)
	{
	case 0: return pow(distance, -i);                 /* exponential */
	case 1: return 1.0 / (1.0 + i * distance);        /* linear */
	default: return 1.0 / (1.0 + (i * i) * distance); /* quadratic */
	}
}

static int32_t tri_xor(int32_t val)
{
	return (((val & 0x800) == 0) ? val : (val ^ 0xFFF)) << 1;
}

static int32_t calculate_pulldown(const double* distance_table, double topbit, double pulsestrength, double threshold,
                                  int32_t accumulator)
{
	double bit[12];
	for (int i = 0; i < 12; i++)
	{
		bit[i] = (accumulator & (1 << i)) != 0 ? 1.0 : 0.0;
	}
	bit[11] *= topbit;

	double pulldown[12];
	for (int sb = 0; sb < 12; sb++)
	{
		double avg = 0, n = 0;
		for (int cb = 0; cb < 12; cb++)
		{
			if (cb == sb)
			{
				continue;
			}
			const double weight = distance_table[sb - cb + 12];
			avg += (1 - bit[cb]) * weight;
			n += weight;
		}
		avg -= pulsestrength;
		pulldown[sb] = avg / n;
	}

	int32_t value = 0;
	for (int i = 0; i < 12; i++)
	{
		const double bit_value = bit[i] > 0 ? 1 - pulldown[i] : 0;
		if (bit_value > threshold)
		{
			value |= 1 << i;
		}
	}
	return value;
}

/* Builds both models' tables into t: the waveforms are the same for both models. */
static void sid_build_tables(c64_sid_tables* t)
{
	for (int idx = 0; idx < 4096; idx++)
	{
		const int32_t saw = idx;
		t->wftable[0][idx] = (int16_t)0xFFF;
		t->wftable[1][idx] = (int16_t)tri_xor(idx);
		t->wftable[2][idx] = (int16_t)saw;
		t->wftable[3][idx] = (int16_t)(saw & (saw << 1));
	}

	for (int model = 0; model < 2; model++)
	{
		for (int wf = 0; wf < 5; wf++)
		{
			const wave_config* cfg = &config_average[model][wf];
			double distance_table[25];
			for (int i = 0; i < 25; i++)
			{
				const double dist = i < 12 ? cfg->distance1 : cfg->distance2;
				distance_table[i] = dist_func(cfg->dist_func, dist, (i < 12 ? 12 - i : i - 12));
			}
			for (int idx = 0; idx < 4096; idx++)
			{
				t->pulldown[model][wf][idx] = (int16_t)calculate_pulldown(distance_table, cfg->topbit,
				                                                          cfg->pulsestrength, cfg->threshold, idx);
			}
		}
	}
}

/* ===========================================================================
 * Waveform generator
 * =========================================================================== */

/* The five pulldown sets cover the combined waveforms TS, PT, PS, PTS and NP: the one for this waveform, or null. */
static const int16_t* pulldown_for(const c64_sid_tables* t, int32_t model, int32_t waveform)
{
	if (model < 0)
	{
		return NULL;
	}
	switch (waveform)
	{
	case 0x3: return t->pulldown[model][0];
	case 0x5: return t->pulldown[model][1];
	case 0x6: return t->pulldown[model][2];
	case 0x7: return t->pulldown[model][3];
	case 0xC: return t->pulldown[model][4];
	default: return NULL;
	}
}

static void wave_set_no_noise_or_noise_output(c64_wave* w)
{
	w->no_noise_or_noise_output = (uint16_t)(w->no_noise | w->noise_output);
}

static void wave_set_noise_output(c64_wave* w)
{
	/* clang-format off */
	w->noise_output = (uint16_t)(
		((w->shift_register & (1u << 2)) << 9) |
		((w->shift_register & (1u << 4)) << 6) |
		((w->shift_register & (1u << 8)) << 1) |
		((w->shift_register & (1u << 11)) >> 3) |
		((w->shift_register & (1u << 13)) >> 6) |
		((w->shift_register & (1u << 17)) >> 12) |
		((w->shift_register & (1u << 20)) >> 16) |
		((w->shift_register & (1u << 22)) >> 22));
	/* clang-format on */
	wave_set_no_noise_or_noise_output(w);
}

static void wave_shiftreg_bitfade(c64_wave* w)
{
	w->shift_register = (w->shift_register | 0x400000) & 0x7FFFFF;
}

static void wave_bitfade(c64_wave* w)
{
	w->waveform_output &= (uint16_t)(w->waveform_output >> 1);
}

static void wave_shift_phase2(c64_wave* w, int32_t waveform_new)
{
	const uint32_t bit0 = ((w->shift_latch >> 22) ^ (w->shift_latch >> 17)) & 1;
	w->shift_register = ((w->shift_latch << 1) | (w->test_or_reset ? 0 : bit0)) & 0x7FFFFF;
	if (waveform_new >= 8)
	{
		wave_set_noise_output(w);
	}
}

static void wave_write_shift_register(c64_wave* w)
{
	if ((w->waveform & 8) != 0 && (w->waveform_output & 0x800) == 0)
	{
		if ((w->waveform_output & (1 << 11)) == 0)
		{
			w->shift_register &= ~(1u << 2);
		}
		if ((w->waveform_output & (1 << 10)) == 0)
		{
			w->shift_register &= ~(1u << 4);
		}
		if ((w->waveform_output & (1 << 9)) == 0)
		{
			w->shift_register &= ~(1u << 8);
		}
		if ((w->waveform_output & (1 << 8)) == 0)
		{
			w->shift_register &= ~(1u << 11);
		}
		if ((w->waveform_output & (1 << 7)) == 0)
		{
			w->shift_register &= ~(1u << 13);
		}
		if ((w->waveform_output & (1 << 5)) == 0)
		{
			w->shift_register &= ~(1u << 17);
		}
		if ((w->waveform_output & (1 << 4)) == 0)
		{
			w->shift_register &= ~(1u << 20);
		}
		if ((w->waveform_output & 1) == 0)
		{
			w->shift_register &= ~(1u << 22);
		}
	}
}

static void wave_reset(c64_wave* w)
{
	w->accumulator = 0x555555;
	w->freq = 0;
	w->pw = 0;
	w->waveform = 0;
	w->test = false;
	w->sync = false;
	w->msb_rising = false;
	w->shift_register = 0x7FFFFF;
	w->shift_latch = 0;
	w->shift_pipeline = 0;
	w->pulse_output = 0xFFF;
	w->waveform_output = 0;
	w->osc3 = 0;
	w->floating_output_ttl = 0;
	w->shift_register_reset = 0;
	w->no_noise = 0xFFF;
	w->no_pulse = 0xFFF;
	w->ring_msb_mask = 0;
	w->test_or_reset = false;
	w->tri_saw_pipeline = 0x555;
	w->noise_output = 0;
	w->no_noise_or_noise_output = w->no_noise;
}

static void wave_clock(c64_wave* w)
{
	if (w->test)
	{
		if (w->shift_register_reset != 0 && --w->shift_register_reset == 0)
		{
			wave_shiftreg_bitfade(w);
			w->shift_latch = w->shift_register;
			wave_set_noise_output(w);
		}
		w->test_or_reset = true;
		w->pulse_output = 0xFFF;
	}
	else
	{
		const uint32_t acc_old = w->accumulator;
		w->accumulator = (w->accumulator + w->freq) & 0xFFFFFF;
		const uint32_t acc_bits_set = ~acc_old & w->accumulator;
		w->msb_rising = (acc_bits_set & 0x800000) != 0;

		if ((acc_bits_set & 0x080000) != 0)
		{
			w->shift_pipeline = 2;
		}
		else if (w->shift_pipeline != 0)
		{
			if (--w->shift_pipeline == 0)
			{
				wave_shift_phase2(w, w->waveform);
			}
			else
			{
				w->test_or_reset = false;
				w->shift_latch = w->shift_register;
			}
		}
	}
}

/* The waveform's output. prev_accumulator is the accumulator of the voice before this one. */
static uint16_t wave_output(c64_wave* w, const c64_sid_tables* t, uint32_t prev_accumulator)
{
	if (w->waveform != 0)
	{
		const uint32_t ix = (w->accumulator ^ (~prev_accumulator & w->ring_msb_mask)) >> 12;
		const int16_t* wave = t->wftable[w->waveform & 3];
		const int16_t* pulldown = pulldown_for(t, w->pulldown_model, w->waveform);

		w->waveform_output = (uint16_t)((int32_t)wave[ix] & (w->no_pulse | w->pulse_output) &
		                                w->no_noise_or_noise_output);

		if (pulldown != NULL)
		{
			w->waveform_output = (uint16_t)pulldown[w->waveform_output];
		}

		if ((w->waveform & 3) != 0 && !w->is6581)
		{
			w->osc3 = (uint16_t)(w->tri_saw_pipeline & (w->no_pulse | w->pulse_output) & w->no_noise_or_noise_output);
			if (pulldown != NULL)
			{
				w->osc3 = (uint16_t)pulldown[w->osc3];
			}
			w->tri_saw_pipeline = (uint16_t)wave[ix];
		}
		else
		{
			w->osc3 = w->waveform_output;
		}

		if (w->is6581 && (w->waveform & 0x2) != 0 && (w->waveform_output & 0x800) == 0)
		{
			w->msb_rising = false;
			w->accumulator &= 0x7FFFFF;
		}
		wave_write_shift_register(w);
	}
	else
	{
		if (w->floating_output_ttl != 0 && --w->floating_output_ttl == 0)
		{
			wave_bitfade(w);
		}
	}

	w->pulse_output = ((w->accumulator >> 12) >= w->pw) ? 0xFFF : 0x000;
	return w->waveform_output;
}

static void wave_write_control(c64_wave* w, uint8_t control)
{
	const int32_t waveform_new = (control >> 4) & 0x0F;
	w->waveform = waveform_new;

	w->ring_msb_mask = (control & 0x04) != 0 ? 0x800000 : 0;
	w->sync = (control & 0x02) != 0;
	const bool test_old = w->test;
	w->test = (control & 0x08) != 0;

	if (waveform_new >= 8)
	{
		w->no_noise = 0;
		wave_set_noise_output(w);
	}
	else
	{
		w->no_noise = 0xFFF;
		wave_set_no_noise_or_noise_output(w);
	}

	w->no_pulse = (waveform_new >= 4 && waveform_new < 8) ? 0 : 0xFFF;

	if (!test_old && w->test)
	{
		w->accumulator = 0;
		w->shift_register_reset = w->is6581 ? SHIFT_RESET_6581 : SHIFT_RESET_8580;
		w->shift_pipeline = 0;
		w->pulse_output = 0xFFF;
	}
	else if (test_old && !w->test)
	{
		w->shift_latch = w->shift_register;
		w->shift_pipeline = 1;
		w->floating_output_ttl = w->is6581 ? FLOATING_TTL_6581 : FLOATING_TTL_8580;
	}
}

/* ===========================================================================
 * Envelope generator
 * =========================================================================== */

enum
{
	ENV_ATTACK = 0,
	ENV_DECAY_SUSTAIN = 1,
	ENV_RELEASE = 2
};

/* clang-format off */
static const uint16_t adsr_table[16] = {
	0x007F, 0x3000, 0x1E00, 0x0660, 0x0182, 0x5573, 0x000E, 0x3805,
	0x2424, 0x2220, 0x090C, 0x0ECD, 0x010E, 0x23F7, 0x5237, 0x64A8
};
/* clang-format on */

static void env_set_exponential_counter(c64_env* e)
{
	switch (e->envelope_counter)
	{
	case 0xFF:
	case 0x00: e->new_exponential_counter_period = 1; break;
	case 0x5D: e->new_exponential_counter_period = 2; break;
	case 0x36: e->new_exponential_counter_period = 4; break;
	case 0x1A: e->new_exponential_counter_period = 8; break;
	case 0x0E: e->new_exponential_counter_period = 16; break;
	case 0x06: e->new_exponential_counter_period = 30; break;
	default: break;
	}
}

static void env_state_change(c64_env* e)
{
	e->state_pipeline--;
	switch (e->next_state)
	{
	case ENV_ATTACK:
		if (e->state_pipeline == 1)
		{
			e->rate = adsr_table[e->decay];
		}
		else if (e->state_pipeline == 0)
		{
			e->state = ENV_ATTACK;
			e->rate = adsr_table[e->attack];
			e->counter_enabled = true;
		}
		break;
	case ENV_DECAY_SUSTAIN:
		if (e->state_pipeline == 0)
		{
			e->state = ENV_DECAY_SUSTAIN;
			e->rate = adsr_table[e->decay];
		}
		break;
	case ENV_RELEASE:
		if ((e->state == ENV_ATTACK && e->state_pipeline == 0) ||
		    (e->state == ENV_DECAY_SUSTAIN && e->state_pipeline == 1))
		{
			e->state = ENV_RELEASE;
			e->rate = adsr_table[e->release];
		}
		break;
	default: break;
	}
}

static void env_reset(c64_env* e)
{
	e->envelope_pipeline = 0;
	e->state_pipeline = 0;
	e->attack = e->decay = e->sustain = e->release = 0;
	e->gate = false;
	e->reset_lfsr = true;
	e->exponential_counter = 0;
	e->exponential_counter_period = 1;
	e->new_exponential_counter_period = 0;
	e->state = ENV_RELEASE;
	e->counter_enabled = false;
	e->rate = adsr_table[e->release];
	e->envelope_counter = 0;
	e->lfsr = 0x7FFF;
	e->exponential_pipeline = 0;
	e->env3 = 0;
	e->next_state = ENV_RELEASE;
}

/* Steps the exponential counter, which the period resets long before it fills a byte; kept to one so that no state
   can run it past its type. */
static bool env_count_exponential(c64_env* e)
{
	e->exponential_counter = (e->exponential_counter + 1) & 0xFF;
	return e->exponential_counter == e->exponential_counter_period;
}

static void env_clock(c64_env* e)
{
	e->env3 = e->envelope_counter;

	if (e->new_exponential_counter_period > 0)
	{
		e->exponential_counter_period = e->new_exponential_counter_period;
		e->new_exponential_counter_period = 0;
	}

	if (e->state_pipeline != 0)
	{
		env_state_change(e);
	}

	if (e->envelope_pipeline != 0 && (--e->envelope_pipeline == 0))
	{
		if (e->counter_enabled)
		{
			if (e->state == ENV_ATTACK)
			{
				if (++e->envelope_counter == 0xFF)
				{
					e->next_state = ENV_DECAY_SUSTAIN;
					e->state_pipeline = 3;
				}
			}
			else if (e->state == ENV_DECAY_SUSTAIN || e->state == ENV_RELEASE)
			{
				if (--e->envelope_counter == 0x00)
				{
					e->counter_enabled = false;
				}
			}
			env_set_exponential_counter(e);
		}
	}
	else if (e->exponential_pipeline != 0 && (--e->exponential_pipeline == 0))
	{
		e->exponential_counter = 0;
		if ((e->state == ENV_DECAY_SUSTAIN && e->envelope_counter != e->sustain) || e->state == ENV_RELEASE)
		{
			e->envelope_pipeline = 1;
		}
	}
	else if (e->reset_lfsr)
	{
		e->lfsr = 0x7FFF;
		e->reset_lfsr = false;
		if (e->state == ENV_ATTACK)
		{
			e->exponential_counter = 0;
			e->envelope_pipeline = 2;
		}
		else if (e->counter_enabled && env_count_exponential(e))
		{
			e->exponential_pipeline = e->exponential_counter_period != 1 ? 2 : 1;
		}
	}

	if (e->lfsr != e->rate)
	{
		const uint16_t feedback = (uint16_t)(((e->lfsr << 14) ^ (e->lfsr << 13)) & 0x4000);
		e->lfsr = (uint16_t)(((e->lfsr >> 1) | feedback) & 0x7FFF);
	}
	else
	{
		e->reset_lfsr = true;
	}
}

static void env_write_control(c64_env* e, uint8_t control)
{
	const bool gate_next = (control & 0x01) != 0;
	if (gate_next == e->gate)
	{
		return;
	}
	e->gate = gate_next;

	if (gate_next)
	{
		e->next_state = ENV_ATTACK;
		e->state_pipeline = 2;
		if (e->reset_lfsr || e->exponential_pipeline == 2)
		{
			e->envelope_pipeline = (e->exponential_counter_period == 1 || e->exponential_pipeline == 2) ? 2 : 4;
		}
		else if (e->exponential_pipeline == 1)
		{
			e->state_pipeline = 3;
		}
	}
	else
	{
		e->next_state = ENV_RELEASE;
		e->state_pipeline = e->envelope_pipeline > 0 ? 3 : 2;
	}
}

static void env_write_attack_decay(c64_env* e, uint8_t v)
{
	e->attack = (v >> 4) & 0x0F;
	e->decay = v & 0x0F;
	if (e->state == ENV_ATTACK)
	{
		e->rate = adsr_table[e->attack];
	}
	else if (e->state == ENV_DECAY_SUSTAIN)
	{
		e->rate = adsr_table[e->decay];
	}
}

static void env_write_sustain_release(c64_env* e, uint8_t v)
{
	e->sustain = (uint8_t)((v & 0xF0) | ((v >> 4) & 0x0F));
	e->release = v & 0x0F;
	if (e->state == ENV_RELEASE)
	{
		e->rate = adsr_table[e->release];
	}
}

/* ===========================================================================
 * Mixer and filter
 * =========================================================================== */

double c64_sid_filter_cutoff_hz(bool is6581, int32_t fc)
{
	if (!is6581)
	{
		return 30.0 + 6.1 * fc;
	}

	/* A logistic in log frequency, steeper below its midpoint than above it, follows the measured curve's flat bottom,
	   steep middle and slow top. */
	const double mid = 810.0;
	const double spread = fc < mid ? 190.0 : 260.0;
	const double rise = 1.0 / (1.0 + exp((mid - fc) / spread));
	return 220.0 * exp(4.404 * rise);
}

static double filter_resonance_q(bool is6581, int32_t res)
{
	const double top = is6581 ? 1.707 : 2.2;
	return 0.707 + (top - 0.707) * (res & 0x0F) / 15.0;
}

static void filter_update_w0(c64_filter* f)
{
	f->w0 = 2.0 * pi * c64_sid_filter_cutoff_hz(f->is6581, f->fc) / f->clock_hz;
}

static void filter_set_model(c64_filter* f, bool is6581)
{
	f->is6581 = is6581;
	/* The 6581's waveform DAC is zero at about $380 and each voice adds a DC level, less a smaller one in the mixer,
	   all scaled by the volume register. The 8580 is centred and has neither, so its $D418 digis are near silent. */
	f->wave_zero = is6581 ? 896.0f : 2048.0f;
	f->voice_dc = is6581 ? 1.0f : 0.0f;
	f->mixer_dc = is6581 ? -0.111f : 0.0f;
	f->q_inv = 1.0 / filter_resonance_q(f->is6581, f->res);
	filter_update_w0(f);
}

static void filter_write_res_filt(c64_filter* f, uint8_t v)
{
	f->filt = v;
	f->res = (v >> 4) & 0x0F;
	f->q_inv = 1.0 / filter_resonance_q(f->is6581, f->res);
	if (f->enabled)
	{
		f->filt1 = (f->filt & 0x01) != 0;
		f->filt2 = (f->filt & 0x02) != 0;
		f->filt3 = (f->filt & 0x04) != 0;
		f->filtE = (f->filt & 0x08) != 0;
	}
}

static void filter_write_mode_vol(c64_filter* f, uint8_t v)
{
	f->vol = v & 0x0F;
	f->lp = (v & 0x10) != 0;
	f->bp = (v & 0x20) != 0;
	f->hp = (v & 0x40) != 0;
	f->voice3off = (v & 0x80) != 0;
}

static void filter_reset(c64_filter* f)
{
	f->fc = 0;
	filter_update_w0(f);
	filter_write_mode_vol(f, 0);
	filter_write_res_filt(f, 0);
	f->vhp = f->vbp = f->vlp = 0;
}

static void filter_write_fc_lo(c64_filter* f, uint8_t v)
{
	f->fc = (f->fc & 0x7F8) | (v & 0x007);
	filter_update_w0(f);
}

static void filter_write_fc_hi(c64_filter* f, uint8_t v)
{
	f->fc = ((v << 3) & 0x7F8) | (f->fc & 0x007);
	filter_update_w0(f);
}

static void filter_set_clock_frequency(c64_filter* f, double hz)
{
	f->clock_hz = hz > 0 ? hz : 985248;
	filter_update_w0(f);
}

static void filter_init(c64_filter* f, bool is6581)
{
	f->clock_hz = 985248;
	f->q_inv = 1.0;
	f->enabled = true;
	f->wave_zero = 896.0f;
	f->voice_dc = 1.0f;
	f->mixer_dc = 0.0f;
	filter_set_model(f, is6581);
	filter_reset(f);
}

/* One voice's output into the mix: clocked whatever the mute, since the waveform generator's state depends on output(). */
static float voice_output(c64_filter* f, c64_voice* v, bool muted, const c64_sid_tables* t, uint32_t prev_accumulator)
{
	const int32_t wav = wave_output(&v->wave, t, prev_accumulator);
	if (muted)
	{
		return f->voice_dc;
	}
	const int32_t env = v->envelope.envelope_counter;
	return ((float)wav - f->wave_zero) * (float)env * (1.0f / (2048.0f * 255.0f)) + f->voice_dc;
}

/* One cycle: the voices mixed, filtered and scaled by the volume register. voices holds the three voices in order. */
static float filter_clock(c64_filter* f, c64_voice* voices, const c64_sid_tables* t)
{
	const float a = voice_output(f, &voices[0], (f->mute_mask & 0x01) != 0, t, voices[2].wave.accumulator);
	const float b = voice_output(f, &voices[1], (f->mute_mask & 0x02) != 0, t, voices[0].wave.accumulator);
	const float c = voice_output(f, &voices[2], (f->mute_mask & 0x04) != 0, t, voices[1].wave.accumulator);

	/* 3OFF takes voice 3 off the direct path only: routed through the filter it is still heard. */
	double vi = 0, vnf = 0;
	/* clang-format off */
	if (f->filt1)
	{
		vi += (double)a;
	}
	else
	{
		vnf += (double)a;
	}
	if (f->filt2)
	{
		vi += (double)b;
	}
	else
	{
		vnf += (double)b;
	}
	if (f->filt3)
	{
		vi += (double)c;
	}
	else if (!f->voice3off)
	{
		vnf += (double)c;
	}
	if (f->filtE)
	{
		vi += (double)f->ve;
	}
	else
	{
		vnf += (double)f->ve;
	}
	/* clang-format on */

	/* The two integrators, whose outputs are inverted as the chip's are: the low pass settles at -vi. Q only shapes
	   the peak; the pass band stays at unity gain whatever the resonance. */
	f->vbp -= f->w0 * f->vhp;
	f->vlp -= f->w0 * f->vbp;
	f->vhp = f->vbp * f->q_inv - f->vlp - vi;

	double vf = 0;
	if (f->lp)
	{
		vf += f->vlp;
	}
	if (f->bp)
	{
		vf += f->vbp;
	}
	if (f->hp)
	{
		vf += f->vhp;
	}

	return (float)((vnf + vf + (double)f->mixer_dc) * f->vol * (1.0 / 15.0));
}

static void ext_filter_set_clock_frequency(c64_ext_filter* x, double frequency)
{
	x->w_lp = 2.0 * pi * 16000.0 / frequency;
	x->w_hp = 2.0 * pi * 16.0 / frequency;
}

static void ext_filter_reset(c64_ext_filter* x)
{
	x->vlp = 0;
	x->vhp = 0;
}

static double ext_filter_clock(c64_ext_filter* x, double input)
{
	x->vlp += x->w_lp * (input - x->vlp);
	x->vhp += x->w_hp * (x->vlp - x->vhp);
	return x->vlp - x->vhp;
}

/* ===========================================================================
 * Resampler
 * =========================================================================== */

static double bessel_i0(double x)
{
	const double quarter_square = x * x / 4.0;
	double sum = 1.0;
	double term = 1.0;
	for (int k = 1; k < 64; ++k)
	{
		term *= quarter_square / ((double)k * k);
		sum += term;
		if (term < sum * 1e-12)
		{
			break;
		}
	}
	return sum;
}

/* A Kaiser-windowed sinc low-pass tap: cutoff in cycles per sample, t in samples from the centre, half the window's
   half-width. */
static double windowed_sinc(double cutoff, double t, double half, double beta)
{
	if (fabs(t) >= half)
	{
		return 0.0;
	}
	const double x = 2.0 * cutoff * t;
	const double sinc = fabs(x) < 1e-12 ? 1.0 : sin(pi * x) / (pi * x);
	const double r = t / half;
	return 2.0 * cutoff * sinc * bessel_i0(beta * sqrt(1.0 - r * r)) / bessel_i0(beta);
}

static void resampler_reset(c64_resampler* r)
{
	memset(r->a_ring, 0, sizeof r->a_ring);
	memset(r->b_ring, 0, sizeof r->b_ring);
	r->a_pos = 0;
	r->a_count = 0;
	r->b_pos = 0;
	r->b_acc = 0;
}

static void resampler_configure(c64_resampler* r, double clock_hz, double output_hz)
{
	/* The first stage is flat to 20 kHz and 80 dB down from the lowest frequency that taking every eighth cycle folds
	   back below 24 kHz. */
	const double a_cutoff = 59200.0 / clock_hz;
	double a_sum = 0;
	for (int k = 0; k < C64_SID_A_TAPS; ++k)
	{
		const double tap = windowed_sinc(a_cutoff, k - (C64_SID_A_TAPS - 1) / 2.0, C64_SID_A_TAPS / 2.0, 7.86);
		r->a_coeff[k] = (float)tap;
		a_sum += tap;
	}
	for (int k = 0; k < C64_SID_A_TAPS; ++k)
	{
		r->a_coeff[k] = (float)((double)r->a_coeff[k] / a_sum);
	}

	/* The second cuts at the output's Nyquist frequency, 70 dB down 2 kHz past it, so anything that still folds back
	   lands above 20 kHz. Each phase's row is normalised, so no phase adds a DC ripple of its own. */
	const double mid_hz = clock_hz / C64_SID_DECIMATION;
	r->b_step = mid_hz / output_hz;
	const double nyquist = 0.5 * output_hz;
	const double limit = 0.45 * mid_hz;
	const double b_cutoff = (nyquist < limit ? nyquist : limit) / mid_hz;
	memset(r->b_table, 0, sizeof r->b_table);
	for (int p = 0; p <= C64_SID_B_PHASES; ++p)
	{
		float* row = r->b_table + (size_t)p * C64_SID_B_TAPS;
		const double offset = (double)p / C64_SID_B_PHASES - C64_SID_B_TAPS / 2.0;
		double row_sum = 0;
		for (int j = 0; j < C64_SID_B_TAPS; ++j)
		{
			const double tap = windowed_sinc(b_cutoff, j + offset, C64_SID_B_TAPS / 2.0, 6.76);
			row[j] = (float)tap;
			row_sum += tap;
		}
		for (int j = 0; j < C64_SID_B_TAPS; ++j)
		{
			row[j] = (float)((double)row[j] / row_sum);
		}
	}

	resampler_reset(r);
}

static bool resampler_decimated(c64_resampler* r, float* out)
{
	/* a_ring and b_ring hold each sample twice, so the window from the oldest sample on is always contiguous. Four
	   running sums rather than one let the additions overlap instead of waiting on each other. */
	const float* a = r->a_ring + r->a_pos;
	float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	for (int k = 0; k < C64_SID_A_TAPS; k += 4)
	{
		s0 += r->a_coeff[k] * a[k];
		s1 += r->a_coeff[k + 1] * a[k + 1];
		s2 += r->a_coeff[k + 2] * a[k + 2];
		s3 += r->a_coeff[k + 3] * a[k + 3];
	}
	const float y = (s0 + s1) + (s2 + s3);

	r->b_ring[r->b_pos] = y;
	r->b_ring[r->b_pos + C64_SID_B_TAPS] = y;
	if (++r->b_pos == C64_SID_B_TAPS)
	{
		r->b_pos = 0;
	}

	r->b_acc += 1.0;
	if (r->b_acc < r->b_step)
	{
		return false;
	}
	r->b_acc -= r->b_step;

	/* The output is due b_acc decimated samples before the newest one: blend the two tabulated phases either side of it. */
	const double phase = r->b_acc * C64_SID_B_PHASES;
	int32_t p = (int32_t)phase;
	if (p >= C64_SID_B_PHASES)
	{
		p = C64_SID_B_PHASES - 1;
	}
	const float frac = (float)(phase - p);
	const float* row0 = r->b_table + (size_t)p * C64_SID_B_TAPS;
	const float* row1 = row0 + C64_SID_B_TAPS;
	const float* x = r->b_ring + r->b_pos;
	float p0 = 0, p1 = 0, q0 = 0, q1 = 0;
	for (int j = 0; j < C64_SID_B_TAPS; j += 2)
	{
		p0 += row0[j] * x[j];
		p1 += row0[j + 1] * x[j + 1];
		q0 += row1[j] * x[j];
		q1 += row1[j + 1] * x[j + 1];
	}
	const float y0 = p0 + p1;
	const float y1 = q0 + q1;
	*out = y0 + (y1 - y0) * frac;
	return true;
}

static bool resampler_input(c64_resampler* r, float x, float* out)
{
	r->a_ring[r->a_pos] = x;
	r->a_ring[r->a_pos + C64_SID_A_TAPS] = x;
	if (++r->a_pos == C64_SID_A_TAPS)
	{
		r->a_pos = 0;
	}
	if (++r->a_count < C64_SID_DECIMATION)
	{
		return false;
	}
	r->a_count = 0;
	return resampler_decimated(r, out);
}

/* ===========================================================================
 * SID chip
 * =========================================================================== */

/* The chip's voices refer to each other by position: the next voice is (v + 1) % 3. */
static void voice_sync(c64_sid_chip* c, bool sync);

static void chip_age_bus_value(c64_sid_chip* c, int32_t n)
{
	if (c->bus_value_ttl != 0)
	{
		c->bus_value_ttl -= n;
		if (c->bus_value_ttl <= 0)
		{
			c->bus_value = 0;
			c->bus_value_ttl = 0;
		}
	}
}

static void voice_sync(c64_sid_chip* c, bool sync)
{
	if (sync)
	{
		for (int i = 0; i < 3; ++i)
		{
			const c64_wave* w = &c->voices[i].wave;
			c64_wave* next = &c->voices[(i + 1) % 3].wave;
			if (w->msb_rising && next->sync)
			{
				next->accumulator = 0;
			}
		}
	}

	c->next_voice_sync = SYNC_NONE_DUE;
	for (int i = 0; i < 3; ++i)
	{
		const c64_wave* w = &c->voices[i].wave;
		const uint16_t freq = w->freq;
		if (w->test || freq == 0 || !c->voices[(i + 1) % 3].wave.sync)
		{
			continue;
		}
		const uint32_t acc = w->accumulator;
		const int64_t this_sync = ((0x7FFFFF - acc) & 0xFFFFFF) / freq + 1;
		if (this_sync < c->next_voice_sync)
		{
			c->next_voice_sync = this_sync;
		}
	}
}

static void chip_apply_register_write(c64_sid_chip* c, uint8_t offset, uint8_t value)
{
	c->bus_value = value;
	c->bus_value_ttl = c->model_ttl;

	switch (offset)
	{
	case 0x00: c->voices[0].wave.freq = (uint16_t)((c->voices[0].wave.freq & 0xFF00) | value); break;
	case 0x01: c->voices[0].wave.freq = (uint16_t)(((value << 8) & 0xFF00) | (c->voices[0].wave.freq & 0xFF)); break;
	case 0x02: c->voices[0].wave.pw = (uint16_t)((c->voices[0].wave.pw & 0xF00) | value); break;
	case 0x03: c->voices[0].wave.pw = (uint16_t)(((value << 8) & 0xF00) | (c->voices[0].wave.pw & 0x0FF)); break;
	case 0x04:
		wave_write_control(&c->voices[0].wave, value);
		env_write_control(&c->voices[0].envelope, value);
		break;
	case 0x05: env_write_attack_decay(&c->voices[0].envelope, value); break;
	case 0x06: env_write_sustain_release(&c->voices[0].envelope, value); break;
	case 0x07: c->voices[1].wave.freq = (uint16_t)((c->voices[1].wave.freq & 0xFF00) | value); break;
	case 0x08: c->voices[1].wave.freq = (uint16_t)(((value << 8) & 0xFF00) | (c->voices[1].wave.freq & 0xFF)); break;
	case 0x09: c->voices[1].wave.pw = (uint16_t)((c->voices[1].wave.pw & 0xF00) | value); break;
	case 0x0A: c->voices[1].wave.pw = (uint16_t)(((value << 8) & 0xF00) | (c->voices[1].wave.pw & 0x0FF)); break;
	case 0x0B:
		wave_write_control(&c->voices[1].wave, value);
		env_write_control(&c->voices[1].envelope, value);
		break;
	case 0x0C: env_write_attack_decay(&c->voices[1].envelope, value); break;
	case 0x0D: env_write_sustain_release(&c->voices[1].envelope, value); break;
	case 0x0E: c->voices[2].wave.freq = (uint16_t)((c->voices[2].wave.freq & 0xFF00) | value); break;
	case 0x0F: c->voices[2].wave.freq = (uint16_t)(((value << 8) & 0xFF00) | (c->voices[2].wave.freq & 0xFF)); break;
	case 0x10: c->voices[2].wave.pw = (uint16_t)((c->voices[2].wave.pw & 0xF00) | value); break;
	case 0x11: c->voices[2].wave.pw = (uint16_t)(((value << 8) & 0xF00) | (c->voices[2].wave.pw & 0x0FF)); break;
	case 0x12:
		wave_write_control(&c->voices[2].wave, value);
		env_write_control(&c->voices[2].envelope, value);
		break;
	case 0x13: env_write_attack_decay(&c->voices[2].envelope, value); break;
	case 0x14: env_write_sustain_release(&c->voices[2].envelope, value); break;
	case 0x15: filter_write_fc_lo(&c->filter, value); break;
	case 0x16: filter_write_fc_hi(&c->filter, value); break;
	case 0x17: filter_write_res_filt(&c->filter, value); break;
	case 0x18: filter_write_mode_vol(&c->filter, value); break;
	default: break;
	}
	voice_sync(c, false);
}

static int16_t output_sample(float value)
{
	/* A voice at full envelope swings about 7000 either way. Past three quarters of full scale the output bends smoothly
	   towards it instead of clipping, so a resonant peak or the 6581's volume step never turns into a hard edge. */
	const float gain = 7000.0f;
	const float knee = 24576.0f;
	const float room = 32767.0f - knee;
	float x = value * gain;
	const float magnitude = fabsf(x);
	if (magnitude > knee)
	{
		x = copysignf(knee + room * tanhf((magnitude - knee) / room), x);
	}
	return (int16_t)lroundf(x);
}

static void chip_set_model_internal(c64_sid_chip* c, c64_sid_model m)
{
	const bool is6581 = m == C64_SID_MOS6581;
	c->model_ttl = is6581 ? BUS_TTL_6581 : BUS_TTL_8580;
	c->model = m;
	filter_set_model(&c->filter, is6581);

	const int32_t model_idx = is6581 ? 0 : 1;
	for (int i = 0; i < 3; ++i)
	{
		c->voices[i].wave.is6581 = is6581;
		c->voices[i].wave.pulldown_model = model_idx;
	}
}

void c64_sid_chip_init(c64_sid_chip* c)
{
	memset(c, 0, sizeof *c);
	sid_build_tables(&c->tables);
	for (int i = 0; i < 3; ++i)
	{
		c->voices[i].wave.is6581 = true;
		c->voices[i].wave.pulldown_model = -1;
		wave_reset(&c->voices[i].wave);
		env_reset(&c->voices[i].envelope);
	}
	filter_init(&c->filter, true);
	c->resampler.b_step = 1;
	chip_set_model_internal(c, C64_SID_MOS6581);
	c64_sid_chip_set_sampling_parameters(c, 985248, 44100);
	c64_sid_chip_reset(c);
}

void c64_sid_chip_reset(c64_sid_chip* c)
{
	for (int i = 0; i < 3; ++i)
	{
		wave_reset(&c->voices[i].wave);
		env_reset(&c->voices[i].envelope);
	}
	filter_reset(&c->filter);
	ext_filter_reset(&c->ext_filter);
	resampler_reset(&c->resampler);
	c->bus_value = 0;
	c->bus_value_ttl = 0;
	c->write_count = 0;
	voice_sync(c, false);
}

void c64_sid_chip_set_chip_model(c64_sid_chip* c, c64_sid_model model)
{
	chip_set_model_internal(c, model);
}

void c64_sid_chip_set_sampling_parameters(c64_sid_chip* c, double clk, double samp)
{
	if (clk <= 0 || samp <= 0)
	{
		return;
	}
	/* One output sample per decimated sample at most, which the chip's clock leaves room for up to 96 kHz. */
	if (samp < 8000.0)
	{
		samp = 8000.0;
	}
	else if (samp > 96000.0)
	{
		samp = 96000.0;
	}
	if (clk == c->clock_frequency && samp == c->sampling_frequency)
	{
		return;
	}

	c->clock_frequency = clk;
	c->sampling_frequency = samp;
	filter_set_clock_frequency(&c->filter, clk);
	ext_filter_set_clock_frequency(&c->ext_filter, clk);
	resampler_configure(&c->resampler, clk, samp);
}

void c64_sid_chip_set_voice_muted(c64_sid_chip* c, uint32_t v, bool muted)
{
	if (v > 2)
	{
		return;
	}
	const uint8_t bit = (uint8_t)(1u << v);
	const uint8_t mask = c->filter.mute_mask;
	c->filter.mute_mask = (uint8_t)((muted ? (mask | bit) : (mask & ~bit)) & 0x07);
}

bool c64_sid_chip_voice_muted(const c64_sid_chip* c, uint32_t v)
{
	return v <= 2 && (c->filter.mute_mask & (1u << v)) != 0;
}

uint8_t c64_sid_chip_envelope_level(const c64_sid_chip* c, uint32_t v)
{
	return v < 3 ? c->voices[v].envelope.envelope_counter : 0;
}

uint8_t c64_sid_chip_read(c64_sid_chip* c, uint16_t offset)
{
	switch (offset)
	{
	case 0x19:
	case 0x1A:
		c->bus_value = 0xFF;
		c->bus_value_ttl = c->model_ttl;
		break;
	case 0x1B:
		c->bus_value = (uint8_t)((c->voices[2].wave.osc3 >> 4) & 0xFF);
		c->bus_value_ttl = c->model_ttl;
		break;
	case 0x1C:
		c->bus_value = c->voices[2].envelope.env3;
		c->bus_value_ttl = c->model_ttl;
		break;
	default: c->bus_value_ttl /= 2; break;
	}
	return c->bus_value;
}

void c64_sid_chip_flush_writes(c64_sid_chip* c)
{
	for (uint32_t i = 0; i < c->write_count; ++i)
	{
		chip_apply_register_write(c, c->write_queue[i].offset, c->write_queue[i].value);
	}
	c->write_count = 0;
}

void c64_sid_chip_write(c64_sid_chip* c, uint16_t offset, uint8_t value, int64_t cycle)
{
	/* Bound the queue in case a host enables audio but never drains it. The older half takes effect at once, in
	   order, so that no later write is overtaken by an earlier one. */
	const uint32_t max_queued = C64_SID_WRITE_QUEUE;
	if (c->write_count >= max_queued)
	{
		const uint32_t half = max_queued / 2;
		for (uint32_t i = 0; i < half; ++i)
		{
			chip_apply_register_write(c, c->write_queue[i].offset, c->write_queue[i].value);
		}
		memmove(&c->write_queue[0], &c->write_queue[half], (max_queued - half) * sizeof c->write_queue[0]);
		c->write_count = max_queued - half;
	}

	c64_queued_write* w = &c->write_queue[c->write_count++];
	w->offset = (uint8_t)(offset & 0x1F);
	w->value = value;
	w->cycle = cycle;
}

void c64_sid_chip_write_now(c64_sid_chip* c, uint16_t offset, uint8_t value)
{
	/* A write that takes effect now must not be overtaken later by one queued before it. */
	c64_sid_chip_flush_writes(c);
	chip_apply_register_write(c, (uint8_t)(offset & 0x1F), value);
}

size_t c64_sid_chip_samples_for(const c64_sid_chip* c, int64_t cycles)
{
	/* Each eighth cycle makes a decimated sample, and each decimated sample moves the second stage on by one, making an
	   output sample where it passes b_step: the same steps c64_sid_chip_clock takes, which only a cycle it skips can
	   make fewer. */
	const c64_resampler* r = &c->resampler;
	const int64_t decimated = cycles > 0 ? ((int64_t)r->a_count + cycles) / C64_SID_DECIMATION : 0;
	double acc = r->b_acc;
	size_t count = 0;
	for (int64_t i = 0; i < decimated; ++i)
	{
		acc += 1.0;
		if (acc >= r->b_step)
		{
			acc -= r->b_step;
			++count;
		}
	}
	return count;
}

size_t c64_sid_chip_clock(c64_sid_chip* c, int32_t cycles, dd_slice_i16 out, int64_t start_cycle)
{
	chip_age_bus_value(c, cycles);
	size_t s = 0;
	const size_t max_samples = out.len;
	const int64_t end_cycle = start_cycle + cycles;
	int64_t current_cycle = start_cycle;
	size_t queue_index = 0;

	while (current_cycle < end_cycle)
	{
		while (queue_index < c->write_count && c->write_queue[queue_index].cycle <= current_cycle)
		{
			const c64_queued_write* cmd = &c->write_queue[queue_index++];
			chip_apply_register_write(c, cmd->offset, cmd->value);
		}

		int64_t next_event = end_cycle;
		if (queue_index < c->write_count && c->write_queue[queue_index].cycle < next_event)
		{
			next_event = c->write_queue[queue_index].cycle;
		}

		const int64_t to_run = (next_event - current_cycle) < c->next_voice_sync ? (next_event - current_cycle)
		                                                                         : c->next_voice_sync;
		if (to_run <= 0)
		{
			current_cycle++;
			continue;
		}

		for (int64_t i = 0; i < to_run; i++)
		{
			wave_clock(&c->voices[0].wave);
			wave_clock(&c->voices[1].wave);
			wave_clock(&c->voices[2].wave);
			env_clock(&c->voices[0].envelope);
			env_clock(&c->voices[1].envelope);
			env_clock(&c->voices[2].envelope);

			const float mixed = filter_clock(&c->filter, c->voices, &c->tables);
			const float heard = (float)ext_filter_clock(&c->ext_filter, (double)mixed);

			float sample;
			if (resampler_input(&c->resampler, heard, &sample) && s < max_samples)
			{
				out.p[s++] = output_sample(sample);
			}
		}

		current_cycle += to_run;
		c->next_voice_sync -= to_run;
		if (c->next_voice_sync <= 0)
		{
			voice_sync(c, true);
		}
	}

	if (queue_index != 0)
	{
		memmove(&c->write_queue[0], &c->write_queue[queue_index],
		        (c->write_count - queue_index) * sizeof c->write_queue[0]);
		c->write_count -= (uint32_t)queue_index;
	}

	return s;
}

/* ===========================================================================
 * A chip read back
 * =========================================================================== */

_Static_assert(sizeof(c64_sid_model) == sizeof(uint32_t), "a chip holds its model in four bytes");

static bool i32_within(int32_t v, int32_t lo, int32_t hi)
{
	return v >= lo && v <= hi;
}

/* The model a number names, as a chip's bytes hold it: false where it names neither. */
static bool sid_model_of(uint32_t n, c64_sid_model* out)
{
	switch (n)
	{
	case C64_SID_MOS6581: *out = C64_SID_MOS6581; return true;
	case C64_SID_MOS8580: *out = C64_SID_MOS8580; return true;
	default: return false;
	}
}

static const size_t wave_bools[] = {offsetof(c64_wave, sync), offsetof(c64_wave, msb_rising), offsetof(c64_wave, test),
                                    offsetof(c64_wave, test_or_reset), offsetof(c64_wave, is6581)};
/* The masks that, with the waveform tables, make an index into a pulldown table: each of 12 bits. */
static const size_t wave_masks[] = {offsetof(c64_wave, no_noise),
                                    offsetof(c64_wave, noise_output),
                                    offsetof(c64_wave, no_noise_or_noise_output),
                                    offsetof(c64_wave, no_pulse),
                                    offsetof(c64_wave, pulse_output),
                                    offsetof(c64_wave, tri_saw_pipeline)};
static const size_t env_bools[] = {offsetof(c64_env, counter_enabled), offsetof(c64_env, gate),
                                   offsetof(c64_env, reset_lfsr)};
static const size_t filter_bools[] = {offsetof(c64_filter, is6581), offsetof(c64_filter, filt1),
                                      offsetof(c64_filter, filt2),  offsetof(c64_filter, filt3),
                                      offsetof(c64_filter, filtE),  offsetof(c64_filter, voice3off),
                                      offsetof(c64_filter, hp),     offsetof(c64_filter, bp),
                                      offsetof(c64_filter, lp),     offsetof(c64_filter, enabled)};

/* A waveform generator at wave in a chip's bytes: its accumulator of 24 bits, its ring modulation that top bit or none,
   its masks of 12, its waveform one of the 16 and its pulldown set either model's or none, and its pipeline and fades
   no longer than wave_clock and wave_write_control load them. */
static bool wave_fits(dd_view_u8 chip, size_t wave)
{
	const uint32_t ring = c64_field_u32(chip, wave + offsetof(c64_wave, ring_msb_mask));
	for (size_t i = 0; i < sizeof wave_masks / sizeof wave_masks[0]; ++i)
	{
		if (c64_field_u16(chip, wave + wave_masks[i]) > 0xFFFu)
		{
			return false;
		}
	}
	return c64_fields_are_bools(chip, wave, (c64_offset_list){wave_bools, sizeof wave_bools / sizeof wave_bools[0]}) &&
	       c64_field_u32(chip, wave + offsetof(c64_wave, accumulator)) <= 0xFFFFFFu &&
	       (ring == 0 || ring == 0x800000u) &&
	       i32_within(c64_field_i32(chip, wave + offsetof(c64_wave, waveform)), 0, 15) &&
	       i32_within(c64_field_i32(chip, wave + offsetof(c64_wave, pulldown_model)), -1, 1) &&
	       i32_within(c64_field_i32(chip, wave + offsetof(c64_wave, shift_pipeline)), 0, 2) &&
	       i32_within(c64_field_i32(chip, wave + offsetof(c64_wave, shift_register_reset)), 0, SHIFT_RESET_8580) &&
	       i32_within(c64_field_i32(chip, wave + offsetof(c64_wave, floating_output_ttl)), 0, FLOATING_TTL_8580);
}

/* An envelope generator at env in a chip's bytes: its states each one of the three, the rates it indexes adsr_table by
   within it and the rate it counts to one of the table's, its LFSR within its 15 bits and its exponential counter
   within its byte, its exponential periods those env_set_exponential_counter gives, and its pipelines no longer than
   env_clock and env_write_control load them. */
static bool env_fits(dd_view_u8 chip, size_t env)
{
	const size_t rates = sizeof adsr_table / sizeof adsr_table[0];
	const uint16_t rate = c64_field_u16(chip, env + offsetof(c64_env, rate));
	bool rate_known = false;
	for (size_t i = 0; i < rates; ++i)
	{
		rate_known = rate_known || adsr_table[i] == rate;
	}
	return c64_fields_are_bools(chip, env, (c64_offset_list){env_bools, sizeof env_bools / sizeof env_bools[0]}) &&
	       rate_known && c64_field_u16(chip, env + offsetof(c64_env, lfsr)) <= 0x7FFF &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, exponential_counter)), 0, 0xFF) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, state)), ENV_ATTACK, ENV_RELEASE) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, next_state)), ENV_ATTACK, ENV_RELEASE) &&
	       (size_t)c64_field_u8(chip, env + offsetof(c64_env, attack)) < rates &&
	       (size_t)c64_field_u8(chip, env + offsetof(c64_env, decay)) < rates &&
	       (size_t)c64_field_u8(chip, env + offsetof(c64_env, release)) < rates &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, exponential_counter_period)), 1, 30) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, new_exponential_counter_period)), 0, 30) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, state_pipeline)), 0, 3) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, envelope_pipeline)), 0, 4) &&
	       i32_within(c64_field_i32(chip, env + offsetof(c64_env, exponential_pipeline)), 0, 2);
}

/* The resampler at r in a chip's bytes: its rings' positions within them, its count toward the next decimated sample
   short of it, and its phase short of its step, which is at least one decimated sample per output sample. */
static bool resampler_fits(dd_view_u8 chip, size_t r)
{
	const double b_step = c64_field_f64(chip, r + offsetof(c64_resampler, b_step));
	const double b_acc = c64_field_f64(chip, r + offsetof(c64_resampler, b_acc));
	return i32_within(c64_field_i32(chip, r + offsetof(c64_resampler, a_pos)), 0, C64_SID_A_TAPS - 1) &&
	       i32_within(c64_field_i32(chip, r + offsetof(c64_resampler, a_count)), 0, C64_SID_DECIMATION - 1) &&
	       i32_within(c64_field_i32(chip, r + offsetof(c64_resampler, b_pos)), 0, C64_SID_B_TAPS - 1) &&
	       isfinite(b_step) && b_step >= 1.0 && b_acc >= 0.0 && b_acc < b_step;
}

bool c64_sid_chip_fits(dd_view_u8 chip)
{
	c64_sid_model model = C64_SID_MOS6581;
	const int64_t next_sync = c64_field_i64(chip, offsetof(c64_sid_chip, next_voice_sync));
	if (!sid_model_of(c64_field_u32(chip, offsetof(c64_sid_chip, model)), &model) ||
	    c64_field_i32(chip, offsetof(c64_sid_chip, model_ttl)) !=
	        (model == C64_SID_MOS6581 ? BUS_TTL_6581 : BUS_TTL_8580) ||
	    !i32_within(c64_field_i32(chip, offsetof(c64_sid_chip, bus_value_ttl)), 0, BUS_TTL_8580) || next_sync < 1 ||
	    next_sync > SYNC_NONE_DUE ||
	    c64_field_u32(chip, offsetof(c64_sid_chip, write_count)) > (uint32_t)C64_SID_WRITE_QUEUE ||
	    !c64_fields_are_bools(chip, offsetof(c64_sid_chip, filter),
	                          (c64_offset_list){filter_bools, sizeof filter_bools / sizeof filter_bools[0]}) ||
	    !resampler_fits(chip, offsetof(c64_sid_chip, resampler)))
	{
		return false;
	}
	for (size_t v = 0; v < 3; ++v)
	{
		const size_t voice = offsetof(c64_sid_chip, voices) + v * sizeof(c64_voice);
		if (!wave_fits(chip, voice + offsetof(c64_voice, wave)) ||
		    !env_fits(chip, voice + offsetof(c64_voice, envelope)))
		{
			return false;
		}
	}
	return true;
}
