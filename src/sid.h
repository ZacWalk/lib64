#ifndef C64_SRC_SID_H
#define C64_SRC_SID_H

/* lib64 by Zac Walker
 *
 * MOS6581 / MOS8580 SID sound-chip emulation. Three voices (waveform + ADSR envelope) feed a two-integrator analog
 * filter model and the C64's output stage, clocked once per CPU cycle, then decimated to the host's sample rate by a
 * two-stage anti-aliasing resampler into 16-bit PCM.
 *
 * The waveform and envelope DACs are taken as linear; the 6581's kinked-DAC nonlinearity is not modelled.
 *
 * The chip holds its waveform tables itself and refers to neighbouring voices by position, so a chip is plain data: a
 * copy of the block copies it. Voice v's neighbours are voice (v + 1) % 3 (the next) and (v + 2) % 3 (the previous).
 */

#include "dd.h"
#include "lib64/sid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* The waveform and pulldown tables: one set per chip, built by c64_sid_chip_init. */
typedef struct c64_sid_tables
{
	int16_t wftable[4][4096];
	int16_t pulldown[2][5][4096]; /* per model (6581, 8580), per combined waveform (TS, PT, PS, PTS, NP) */
} c64_sid_tables;

/* The waveform generator of one voice. Its table selection is derived from the waveform register and pulldown_model,
   which names the chip model's pulldown set (-1 before the chip has a model). */
typedef struct c64_wave
{
	uint32_t accumulator;
	bool sync;
	bool msb_rising;
	bool test;
	bool test_or_reset;
	bool is6581;
	uint8_t pad0[3];
	uint16_t pw;
	uint32_t shift_register;
	uint32_t shift_latch;
	int32_t shift_pipeline;
	uint32_t ring_msb_mask;
	uint16_t no_noise;
	uint16_t noise_output;
	uint16_t no_noise_or_noise_output;
	uint16_t no_pulse;
	uint16_t pulse_output;
	int32_t waveform;
	uint16_t waveform_output;
	uint16_t freq;
	uint16_t tri_saw_pipeline;
	uint16_t osc3;
	int32_t shift_register_reset;
	int32_t floating_output_ttl;
	int32_t pulldown_model;
} c64_wave;

/* The ADSR envelope generator of one voice. */
typedef struct c64_env
{
	uint16_t lfsr;
	uint16_t rate;
	int32_t exponential_counter;
	int32_t exponential_counter_period;
	int32_t new_exponential_counter_period;
	int32_t state_pipeline;
	int32_t envelope_pipeline;
	int32_t exponential_pipeline;
	int32_t state;
	int32_t next_state;
	bool counter_enabled;
	bool gate;
	bool reset_lfsr;
	uint8_t envelope_counter;
	uint8_t attack;
	uint8_t decay;
	uint8_t sustain;
	uint8_t release;
	uint8_t env3;
	uint8_t pad0[3];
} c64_env;

typedef struct c64_voice
{
	c64_wave wave;
	c64_env envelope;
} c64_voice;

/* The mixer and the multi-mode filter. Voices (bit 0 = voice 1) left out of the mix are muted by mute_mask. */
typedef struct c64_filter
{
	bool is6581;
	bool filt1;
	bool filt2;
	bool filt3;
	bool filtE;
	bool voice3off;
	bool hp;
	bool bp;
	bool lp;
	bool enabled;
	uint8_t pad0[2];
	double clock_hz;
	double vhp;
	double vbp;
	double vlp;
	float ve;
	int32_t fc;
	int32_t res;
	double w0;
	double q_inv;
	int32_t vol;
	uint8_t filt;
	uint8_t mute_mask;
	uint8_t pad1[2];
	float wave_zero;
	float voice_dc;
	float mixer_dc;
} c64_filter;

/* The C64's audio output stage: a 16 kHz RC low-pass and the coupling capacitor's high-pass at about 16 Hz. */
typedef struct c64_ext_filter
{
	double vlp;
	double vhp;
	double w_lp;
	double w_hp;
} c64_ext_filter;

enum
{
	C64_SID_DECIMATION = 8,
	C64_SID_A_TAPS = 64,
	C64_SID_B_TAPS = 128,
	C64_SID_B_PHASES = 128
};

/* Decimates the chip's one sample per cycle to the output rate without aliasing: a 64-tap FIR takes every eighth cycle,
   then a polyphase windowed-sinc filter interpolates to the output rate. */
typedef struct c64_resampler
{
	float a_coeff[C64_SID_A_TAPS];
	float a_ring[2 * C64_SID_A_TAPS];
	int32_t a_pos;
	int32_t a_count;
	float b_table[(C64_SID_B_PHASES + 1) * C64_SID_B_TAPS]; /* (b_phases + 1) rows of b_taps, oldest sample first */
	float b_ring[2 * C64_SID_B_TAPS];
	int32_t b_pos;
	double b_step; /* decimated samples per output sample */
	double b_acc;
} c64_resampler;

/* One register write, timestamped at an absolute CPU cycle. */
typedef struct c64_queued_write
{
	uint8_t offset;
	uint8_t value;
	int64_t cycle;
} c64_queued_write;

/* The writes a chip queues for replay, at most C64_SID_WRITE_QUEUE of them: when full, the oldest half takes effect at once and
   leaves the queue. */
enum
{
	C64_SID_WRITE_QUEUE = 65536
};

typedef struct c64_sid_chip
{
	c64_voice voices[3];
	c64_filter filter;
	c64_ext_filter ext_filter;
	c64_resampler resampler;
	c64_sid_tables tables;
	c64_sid_model model;
	int32_t model_ttl;
	uint8_t bus_value;
	uint8_t pad0[3];
	int32_t bus_value_ttl;
	int64_t next_voice_sync;
	double clock_frequency;
	double sampling_frequency;
	int64_t audio_cycle; /* absolute CPU cycle the chip has produced audio up to */
	uint32_t write_count;
	c64_queued_write write_queue[C64_SID_WRITE_QUEUE];
} c64_sid_chip;

void c64_sid_chip_init(c64_sid_chip* c);
void c64_sid_chip_reset(c64_sid_chip* c);
void c64_sid_chip_set_chip_model(c64_sid_chip* c, c64_sid_model model);
void c64_sid_chip_set_sampling_parameters(c64_sid_chip* c, double clock_frequency, double sampling_frequency);
uint8_t c64_sid_chip_read(c64_sid_chip* c, uint16_t offset);
void c64_sid_chip_write(c64_sid_chip* c, uint16_t offset, uint8_t value, int64_t cycle);
void c64_sid_chip_write_now(c64_sid_chip* c, uint16_t offset, uint8_t value);
/* Applies every queued write now, in order, and empties the queue. */
void c64_sid_chip_flush_writes(c64_sid_chip* c);
uint8_t c64_sid_chip_envelope_level(const c64_sid_chip* c, uint32_t voice);
void c64_sid_chip_set_voice_muted(c64_sid_chip* c, uint32_t voice, bool muted);
bool c64_sid_chip_voice_muted(const c64_sid_chip* c, uint32_t voice);
/* The chip's filter cutoff in hertz for a model (is6581 true for a 6581) at an FC register value 0-2047. */
double c64_sid_filter_cutoff_hz(bool is6581, int32_t fc);

/* The most samples clocking the chip for cycles writes, from where its resampler stands: what out must hold. */
size_t c64_sid_chip_samples_for(const c64_sid_chip* c, int64_t cycles);

/* Clocks the chip for cycles, replaying the queued writes at their timestamps, and writes up to out.len samples into out
   from its start. Answers the number of samples written. */
size_t c64_sid_chip_clock(c64_sid_chip* c, int32_t cycles, dd_slice_i16 out, int64_t start_cycle);

/* Whether a chip's bytes, as a snapshot holds them, are a state the chip's code can run: every bool 0 or 1, the model
   one of the two, and every index, count, pipeline and phase within what that code gives it. */
bool c64_sid_chip_fits(dd_view_u8 chip);

#ifdef __cplusplus
}
#endif

#endif
