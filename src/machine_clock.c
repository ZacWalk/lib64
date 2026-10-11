/* lib64 by Zac Walker
 *
 * The VIC-II's raster, stepped through each line alongside the CPU: the bad lines, the sprites' DMA and the bus they
 * take, and the CPU's writes that land in the cycle they were made for. step_hardware runs the chips with the CPU.
 */

#include "machine_state.h"
#include "tap.h"

/* Where the parts of a raster line come, in cycles from its start, where RASTER moves on and is compared for the raster
   interrupt. */
enum
{
	CYCLES_PER_RASTER_LINE = 63, /* PAL VIC-II raster timing, as machine_bus.c's read_vic needs it */
	RASTER_LINES_PER_FRAME = 312,
	BAD_LINE_CYCLE = 11,       /* BA falls for the character fetches; VC is loaded, RC cleared */
	SPRITE_ADVANCE_CYCLE = 15, /* each sprite's MCBASE takes its next row */
	DRAW_CYCLE = 35,           /* halfway through the 40 character fetches, the line is drawn */
	SPRITE_DMA_CYCLE = 54,     /* sprite DMA turns on at Y; BA falls for sprite 0's fetch */
	ROW_CYCLE = 57,            /* RC moves on or the display idles; sprites for the next line */
	SPRITE_BUS_IN_LINE = CYCLES_PER_RASTER_LINE - SPRITE_DMA_CYCLE,
	SPRITE_BUS_CYCLES = 19, /* the cycles all eight sprites' fetches take the bus for, from SPRITE_DMA_CYCLE */
};

static inline int32_t c64_min32(int32_t a, int32_t b)
{
	return b < a ? b : a;
}

/* Trailing zeros and ones: countr_zero of zero is the bit width. */
static inline int32_t c64_countr_zero8(uint8_t v)
{
	int32_t n = 0;
	while (n < 8 && (v & 1u) == 0)
	{
		v = (uint8_t)(v >> 1);
		++n;
	}
	return n;
}

static inline int32_t c64_countr_zero32(uint32_t v)
{
	int32_t n = 0;
	while (n < 32 && (v & 1u) == 0)
	{
		v >>= 1;
		++n;
	}
	return n;
}

static inline int32_t c64_countr_one32(uint32_t v)
{
	int32_t n = 0;
	while (n < 32 && (v & 1u) != 0)
	{
		v >>= 1;
		++n;
	}
	return n;
}

/* Each sprite fetches its pointer and row in two cycles of its own: sprites 0-2 from ROW_CYCLE to the end of the line,
   3-7 as the next line begins. */
static inline int32_t c64_sprite_fetch_cycle(int32_t sprite)
{
	return sprite < 3 ? ROW_CYCLE + sprite * 2 : (sprite - 3) * 2;
}

static inline int32_t c64_sprite_bus_cycle(int32_t bit)
{
	return bit < SPRITE_BUS_IN_LINE ? SPRITE_DMA_CYCLE + bit : bit - SPRITE_BUS_IN_LINE;
}

/* The cycles sprite fetches take the bus for, bit k the k-th from SPRITE_DMA_CYCLE. A sprite's run is five cycles, its
   two fetches and three before them as BA falls, starting at bit 2k; neighbouring runs share cycles where the VIC
   fetches sprites back to back, so all eight take 19. The first nine are the line's, the rest the next line's from its
   start. */
static uint32_t c64_sprite_bus_cycles(uint8_t sprites)
{
	uint32_t bus = 0;
	for (int sprite = 0; sprite < 8; ++sprite)
	{
		if ((sprites & (1u << sprite)) != 0)
		{
			bus |= 0x1Fu << (sprite * 2);
		}
	}
	return bus;
}

/* DEN set on raster $30 gives a frame bad lines: those of $30-$F7 whose low three bits are YSCROLL. */
static bool c64_bad_line_condition(const c64_machine_state* s)
{
	const int32_t line = s->vic.raster_line;
	return s->vic.bad_lines && line >= 0x30 && line <= 0xF7 && (line & 7) == (s->vic.regs[0x11] & 7);
}

/* The CPU stands still while the VIC holds the bus, so the writes its instruction has still to make come that much
   later. */
static void c64_vic_steal(c64_machine_state* s, int32_t* stolen, int32_t taken)
{
	*stolen += taken;
	for (int32_t i = 0; i < s->vic.pending_count; ++i)
	{
		if (s->vic.pending[i].delay > 0)
		{
			s->vic.pending[i].delay += taken;
		}
	}
}

/* The sprites' fetches, each in its own cycles, and the runs of cycles they take the bus for, each from where BA falls
   for it: from SPRITE_DMA_CYCLE to the start of the next line. Where the next of them comes at or after at, in this
   line, or the line's end when none does. */
static int32_t c64_next_sprite_cycle(const c64_machine_state* s, int32_t at)
{
	int32_t due = CYCLES_PER_RASTER_LINE;
	if (s->vic.sprite_fetch != 0)
	{
		const int32_t c = c64_sprite_fetch_cycle(c64_countr_zero8(s->vic.sprite_fetch));
		if (c >= at)
		{
			due = c;
		}
	}
	if (s->vic.sprite_bus != 0)
	{
		const int32_t c = c64_sprite_bus_cycle(c64_countr_zero32(s->vic.sprite_bus));
		if (c >= at)
		{
			due = c64_min32(due, c);
		}
	}
	return due;
}

static void c64_vic_sprite_events(c64_machine_state* s, int32_t* stolen)
{
	const int32_t at = s->vic.line_cycle;
	if (s->vic.sprite_fetch != 0 && c64_sprite_fetch_cycle(c64_countr_zero8(s->vic.sprite_fetch)) == at)
	{
		const int32_t sprite = c64_countr_zero8(s->vic.sprite_fetch);
		if (c64_state_drawing(s))
		{
			c64_vic_fetch_sprite(s, (uint32_t)sprite);
		}
		s->vic.sprite_mc[sprite] = (uint8_t)((s->vic.sprite_mc[sprite] + 3) & 63);
		s->vic.sprite_fetch = (uint8_t)(s->vic.sprite_fetch & (s->vic.sprite_fetch - 1));
	}
	if (s->vic.sprite_bus != 0 && c64_sprite_bus_cycle(c64_countr_zero32(s->vic.sprite_bus)) == at)
	{
		const int32_t first = c64_countr_zero32(s->vic.sprite_bus);
		const int32_t run = c64_countr_one32(s->vic.sprite_bus >> first);
		c64_vic_steal(s, stolen, run);
		s->vic.sprite_bus &= ~(((1u << run) - 1) << first);
	}
}

int32_t c64_state_tick_vic(c64_machine_state* s, int32_t cycles)
{
	int32_t stolen = 0;

	while (cycles > 0)
	{
		const int32_t at = s->vic.line_cycle;
		const int32_t next = at < BAD_LINE_CYCLE         ? BAD_LINE_CYCLE
		                     : at < SPRITE_ADVANCE_CYCLE ? SPRITE_ADVANCE_CYCLE
		                     : at < DRAW_CYCLE           ? DRAW_CYCLE
		                     : at < SPRITE_DMA_CYCLE     ? SPRITE_DMA_CYCLE
		                     : at < ROW_CYCLE            ? ROW_CYCLE
		                                                 : CYCLES_PER_RASTER_LINE;
		int32_t step = c64_min32(cycles, next - at);
		step = c64_min32(step, c64_next_sprite_cycle(s, at) - at);
		for (int32_t i = 0; i < s->vic.pending_count; ++i)
		{
			step = c64_min32(step, s->vic.pending[i].delay);
		}
		s->vic.line_cycle += step;
		cycles -= step;
		for (int32_t i = 0; i < s->vic.pending_count; ++i)
		{
			s->vic.pending[i].delay -= step;
		}

		/* What the VIC does in a cycle comes in its first half, before the CPU's access in the second. */
		if (s->vic.line_cycle == next)
		{
			const uint8_t* const regs = s->vic.regs;
			switch (next)
			{
			case BAD_LINE_CYCLE:
				if (s->vic.raster_line == 0x30 && (regs[0x11] & 0x10) != 0)
				{
					s->vic.bad_lines = true;
				}
				s->vic.bad_line = c64_bad_line_condition(s);
				s->vic.vc = s->vic.vcbase;
				if (s->vic.bad_line)
				{
					s->vic.rc = 0;
					s->vic.display = true;
					c64_vic_steal(s, &stolen, 40);
				}
				break;

			case SPRITE_ADVANCE_CYCLE:
				for (int sprite = 0; sprite < 8 && s->vic.sprite_dma != 0; ++sprite)
				{
					const uint8_t bit = (uint8_t)(1 << sprite);
					if ((s->vic.sprite_advance & bit) == 0)
					{
						continue;
					}
					s->vic.sprite_mcbase[sprite] = s->vic.sprite_mc[sprite];
					if (s->vic.sprite_mcbase[sprite] == 63)
					{
						s->vic.sprite_dma = (uint8_t)(s->vic.sprite_dma & ~bit);
					}
				}
				break;

			case DRAW_CYCLE:
				if (c64_state_drawing(s))
				{
					c64_vic_render_scanline(s, s->vic.raster_line);
				}
				break;

			case SPRITE_DMA_CYCLE:
			{
				/* A sprite's DMA starts only on the line its Y names, so one moved to a line already passed waits for
				   the next frame. The flip-flop is set while a sprite is not expanded; an expanded one's holds each row
				   for two lines. */
				const uint8_t enabled = regs[0x15];
				const uint8_t expanded = regs[0x17];
				const uint8_t y = (uint8_t)s->vic.raster_line;
				for (int sprite = 0; sprite < 8 && (enabled | s->vic.sprite_dma) != 0; ++sprite)
				{
					const uint8_t bit = (uint8_t)(1 << sprite);
					if ((enabled & bit) != 0 && regs[1 + sprite * 2] == y && (s->vic.sprite_dma & bit) == 0)
					{
						s->vic.sprite_dma |= bit;
						s->vic.sprite_mcbase[sprite] = 0;
						s->vic.sprite_advance |= bit;
					}
					if ((expanded & bit) == 0)
					{
						s->vic.sprite_advance |= bit;
					}
					else if ((s->vic.sprite_dma & bit) != 0)
					{
						s->vic.sprite_advance = (uint8_t)(s->vic.sprite_advance ^ bit);
					}
				}
				s->vic.sprite_bus = c64_sprite_bus_cycles(s->vic.sprite_dma);
				break;
			}

			case ROW_CYCLE:
			{
				/* A sprite whose DMA is on is shown from the line after its Y, from the rows it fetches at the end of
				   each line or the start of the next, until it has fetched 21. Without DMA, MC already holds MCBASE. */
				if (s->vic.sprite_dma != 0)
				{
					const uint8_t enabled = regs[0x15];
					const uint8_t y = (uint8_t)s->vic.raster_line;
					for (int sprite = 0; sprite < 8; ++sprite)
					{
						const uint8_t bit = (uint8_t)(1 << sprite);
						s->vic.sprite_mc[sprite] = s->vic.sprite_mcbase[sprite];
						if ((s->vic.sprite_dma & bit) == 0)
						{
							s->vic.sprite_shown = (uint8_t)(s->vic.sprite_shown & ~bit);
						}
						else if ((enabled & bit) != 0 && regs[1 + sprite * 2] == y)
						{
							s->vic.sprite_shown |= bit;
						}
					}
					s->vic.sprite_fetch = s->vic.sprite_dma;
				}
				else
				{
					s->vic.sprite_shown = 0;
				}

				/* The line's 40 fetches moved VC on in display state. After a row's eighth line the display idles,
				   unless a bad line follows at once. */
				if (s->vic.display)
				{
					s->vic.vc = (uint16_t)((s->vic.vc + 40) & 0x3FF);
				}
				if (s->vic.rc == 7)
				{
					s->vic.vcbase = s->vic.vc;
					s->vic.display = false;
				}
				if (s->vic.display || c64_bad_line_condition(s))
				{
					s->vic.rc = (uint8_t)((s->vic.rc + 1) & 7);
					s->vic.display = true;
				}
				break;
			}

			default: /* the line ends, and the next begins */
				s->vic.line_cycle = 0;
				if (++s->vic.raster_line >= RASTER_LINES_PER_FRAME)
				{
					s->vic.raster_line = 0;
					s->vic.bad_lines = false;
					s->vic.vcbase = 0;
				}
				c64_state_check_raster_compare(s);
				break;
			}
		}

		/* The sprites' fetches and bus cycles that come in this cycle. */
		c64_vic_sprite_events(s, &stolen);

		/* Then the CPU's writes made in this cycle. */
		while (s->vic.pending_count > 0 && s->vic.pending[0].delay == 0)
		{
			const c64_vic_write w = s->vic.pending[0];
			for (int32_t i = 1; i < s->vic.pending_count; ++i)
			{
				s->vic.pending[i - 1] = s->vic.pending[i];
			}
			--s->vic.pending_count;
			c64_state_write_vic(s, (uint16_t)(0xD000 | w.reg), w.value);
		}
	}
	return stolen;
}

void c64_state_step_hardware(c64_machine_state* s, int32_t cycles)
{
	/* The cycles the VIC takes the bus for pass for every chip but the CPU, which waits through them. */
	while (cycles > 0)
	{
		c64_state_tick_cia(s, &s->cia1, cycles, false);
		c64_state_tick_cia(s, &s->cia2, cycles, true);
		if (s->deck.playing)
		{
			c64_tape_step(s, cycles);
		}
		const int32_t stolen = c64_state_tick_vic(s, cycles);
		s->clock_ticks += stolen;
		cycles = stolen;
	}
}

static const size_t vic_bools[] = {offsetof(c64_vic, bad_lines), offsetof(c64_vic, raster_matched),
                                   offsetof(c64_vic, bad_line), offsetof(c64_vic, display)};

/* The raster within its frame, the pending writes within their array, each due within a frame, and the sprites' bus
   cycles within the SPRITE_BUS_CYCLES c64_sprite_bus_cycles gives them. */
bool c64_vic_fits(dd_view_u8 vic)
{
	const int32_t pending_count = c64_field_i32(vic, offsetof(c64_vic, pending_count));
	const int32_t raster_line = c64_field_i32(vic, offsetof(c64_vic, raster_line));
	const int32_t line_cycle = c64_field_i32(vic, offsetof(c64_vic, line_cycle));
	if (!c64_fields_are_bools(vic, 0, (c64_offset_list){vic_bools, sizeof vic_bools / sizeof vic_bools[0]}) ||
	    pending_count < 0 || pending_count > C64_VIC_PENDING_WRITES || raster_line < 0 ||
	    raster_line >= RASTER_LINES_PER_FRAME || line_cycle < 0 || line_cycle >= CYCLES_PER_RASTER_LINE ||
	    (c64_field_u32(vic, offsetof(c64_vic, sprite_bus)) >> SPRITE_BUS_CYCLES) != 0)
	{
		return false;
	}
	for (int32_t i = 0; i < pending_count; ++i)
	{
		const int32_t delay = c64_field_i32(vic, offsetof(c64_vic, pending) + (size_t)i * sizeof(c64_vic_write) +
		                                             offsetof(c64_vic_write, delay));
		if (delay < 0 || delay > RASTER_LINES_PER_FRAME * CYCLES_PER_RASTER_LINE)
		{
			return false;
		}
	}
	return true;
}
