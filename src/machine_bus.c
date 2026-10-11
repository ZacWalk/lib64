/* lib64 by Zac Walker
 *
 * The C64's memory bus and the chips behind it, as the CPU sees them: the banking the processor port selects, the
 * VIC-II, CIA and SID registers, the CIAs' timers and time of day, and the interrupt lines the chips drive.
 */

#include "machine_state.h"

#include <string.h>

/* PAL raster timing, as read_vic needs it; machine_clock.c has the same two. */
enum
{
	CYCLES_PER_RASTER_LINE = 63,
	RASTER_LINES_PER_FRAME = 312,
	/* PAL mains, 50 Hz, in CPU cycles. */
	TOD_TICK_CYCLES = 985248 / 50,
};

static uint8_t c64_bcd_increment(uint8_t v)
{
	return (v & 0x0F) == 9 ? (uint8_t)((v & 0xF0) + 0x10) : (uint8_t)(v + 1);
}

c64_cia c64_cia_initial(void)
{
	c64_cia c;
	memset(&c, 0, sizeof c);
	c.timer_a_latch = 0xFFFF;
	c.timer_a_counter = 0xFFFF;
	c.timer_b_latch = 0xFFFF;
	c.timer_b_counter = 0xFFFF;
	c.nmi_line = true;
	c.tod[3] = 0x01;
	return c;
}

static const size_t cia_bools[] = {offsetof(c64_cia, timer_a_running), offsetof(c64_cia, timer_a_int_enabled),
                                   offsetof(c64_cia, timer_b_running), offsetof(c64_cia, timer_b_int_enabled),
                                   offsetof(c64_cia, nmi_line),        offsetof(c64_cia, tod_latched),
                                   offsetof(c64_cia, tod_running)};

/* A timer counts down to zero and reloads from its 16-bit latch, or from 0x10000 where the latch is zero. */
bool c64_cia_fits(dd_view_u8 cia)
{
	const int32_t timer_a = c64_field_i32(cia, offsetof(c64_cia, timer_a_counter));
	const int32_t timer_b = c64_field_i32(cia, offsetof(c64_cia, timer_b_counter));
	const int32_t tod_cycles = c64_field_i32(cia, offsetof(c64_cia, tod_cycles));
	return c64_fields_are_bools(cia, 0, (c64_offset_list){cia_bools, sizeof cia_bools / sizeof cia_bools[0]}) &&
	       timer_a >= 0 && timer_a <= 0x10000 && timer_b >= 0 && timer_b <= 0x10000 && tod_cycles >= 0 &&
	       tod_cycles < TOD_TICK_CYCLES;
}

c64_sid_player c64_sid_player_initial(void)
{
	c64_sid_player p;
	memset(&p, 0, sizeof p);
	p.screen_base = 0x0400;
	p.clock_hz = C64_PAL_CLOCK_HZ;
	memset(p.prev_keys, 0xFF, sizeof p.prev_keys);
	return p;
}

void c64_state_reset(c64_machine_state* s)
{
	memset(s->RAM, 0, C64_RAM_SIZE);
	memset(s->color_ram, 0, sizeof(s->color_ram));

	/* Processor port: a reset makes every line an input, so all three bank lines float high and BASIC, KERNAL and I/O are
	   visible until the KERNAL's IOINIT sets the direction. A cartridge runs before IOINIT, and may write $01 first. */
	s->RAM[0x0000] = 0x00;
	s->RAM[0x0001] = 0x07;

	memset(s->read_map, 0, sizeof(s->read_map));
	memset(s->write_map, 0, sizeof(s->write_map));
	s->memory_map_key = 0xFFFFFFFFu;
	c64_state_update_memory_map(s);

	s->irq_pending = false;
	s->nmi_pending = false;
	s->ext_irq = false;

	s->instruction_count = 0;
	s->clock_ticks = 0;

	s->cia1 = c64_cia_initial();
	s->cia2 = c64_cia_initial();
	memset(&s->vic, 0, sizeof(s->vic));
	c64_sid_chip_reset(&s->sid);
	/* The machine is PAL; only an NTSC tune runs the chip at the NTSC clock. */
	c64_sid_chip_set_sampling_parameters(&s->sid, C64_PAL_CLOCK_HZ, s->sid.sampling_frequency);
	s->sid.audio_cycle = 0;
	memset(s->sid_regs, 0, sizeof(s->sid_regs));
	s->sid_player = c64_sid_player_initial(); /* any reset leaves the tune front end */
	/* A reset lets go of the tune, the program, the tape and the typing; the disk and the cartridge stay. */
	c64_media_drop(s, C64_MEDIUM_TUNE);
	c64_media_drop(s, C64_MEDIUM_PROGRAM);
	c64_media_drop(s, C64_MEDIUM_TAPE);
	memset(&s->deck, 0, sizeof s->deck);
	s->program_load = 0;
	s->typing_len = 0;
	s->typing_deadline = 0;
	s->autostart_entry_len = 0;

	/* Reset the cartridge before reading the reset vector so an Ultimax cart can supply $FFFC/$FFFD. */
	c64_cart_reset(s);

	s->joystick1 = 0xFF;
	s->joystick2 = 0xFF;
	memset(s->key_matrix, 0xFF, sizeof(s->key_matrix));

	/* The 6502 loads PC from the reset vector and comes up with interrupts masked; the kernal reset routine sets
	   everything else up from there. */
	s->cpu.pc = (uint16_t)(c64_state_ram_read_fetch(s, 0xFFFC) | (c64_state_ram_read_fetch(s, 0xFFFD) << 8));
	s->cpu.a = 0;
	s->cpu.x = 0;
	s->cpu.y = 0;
	s->cpu.sp = 0xFD;
	s->cpu.status = C64_FLAG_CONSTANT | C64_FLAG_INTERRUPT;
	s->cpu_halted = false;
}

void c64_state_update_memory_map(c64_machine_state* s)
{
	/* Model the processor port the same way ram_read does: bits configured as inputs (or not connected) float high
	   rather than reading the stale latch. */
	const uint8_t ddr = s->RAM[0];
	const uint8_t bank = (uint8_t)((s->RAM[1] & ddr) | (0x17 & ~ddr));
	const bool has_roml = c64_cart_has_roml(&s->cart);
	const bool has_romh = c64_cart_has_romh(&s->cart);

	const uint32_t key = (uint32_t)(bank & 0x07) | (s->cart.enabled ? 0x08u : 0u) | (s->cart.exrom != 0 ? 0x10u : 0u) |
	                     (s->cart.game != 0 ? 0x20u : 0u) | (has_roml ? 0x40u : 0u) | (has_romh ? 0x80u : 0u);
	if (key == s->memory_map_key)
	{
		return;
	}
	s->memory_map_key = key;

	/* Bit 0 (LORAM): BASIC ROM at $A000-$BFFF
	   Bit 1 (HIRAM): KERNAL ROM at $E000-$FFFF
	   Bit 2 (CHAREN): 0 = Char ROM at $D000-$DFFF, 1 = I/O */
	s->is_basic_on = (bank & 3) == 3;
	s->is_kernal_on = (bank & 2) != 0;
	s->is_io_on = (bank & 4) != 0 && (bank & 3) != 0;
	s->is_char_on = (bank & 4) == 0 && (bank & 3) != 0;

	memset(s->read_map, 0, sizeof(s->read_map));
	if (s->is_basic_on)
	{
		memset(s->read_map + 0xA0, 1, 0x20); /* $A000-$BFFF */
	}
	if (s->is_kernal_on)
	{
		memset(s->read_map + 0xE0, 2, 0x20); /* $E000-$FFFF */
	}

	if (s->is_io_on)
	{
		memset(s->read_map + 0xD0, 4, 0x10);  /* I/O reads */
		memset(s->write_map + 0xD0, 1, 0x10); /* I/O writes */
	}
	else
	{
		memset(s->write_map + 0xD0, 0, 0x10); /* RAM writes under $D000-$DFFF */
		if (s->is_char_on)
		{
			memset(s->read_map + 0xD0, 3, 0x10); /* Char ROM reads */
		}
	}

	/* Cartridge ROML/ROMH overrides. cart.exrom/game are active-low lines (0 = asserted). The PLA also needs the
	   processor port to be asking for ROM: a cartridge that writes $34 to $01 reaches the RAM under its own ROM. */
	if (s->cart.enabled)
	{
		const bool exrom_low = s->cart.exrom == 0;
		const bool game_low = s->cart.game == 0;
		const bool loram = (bank & 1) != 0;
		const bool hiram = (bank & 2) != 0;

		if (game_low && !exrom_low)
		{
			/* Ultimax: the cartridge owns the map. Only $0000-$0FFF is RAM, I/O is always visible, and there is no
			   BASIC, KERNAL or character ROM. */
			s->is_basic_on = false;
			s->is_kernal_on = false;
			s->is_char_on = false;
			s->is_io_on = true;
			memset(s->read_map + 0x10, 0, 0xF0);
			memset(s->read_map + 0xD0, 4, 0x10);
			memset(s->write_map + 0xD0, 1, 0x10);
			if (has_roml)
			{
				memset(s->read_map + 0x80, 5, 0x20); /* $8000-$9FFF */
			}
			if (has_romh)
			{
				memset(s->read_map + 0xE0, 6, 0x20); /* $E000-$FFFF */
			}
		}
		else if (exrom_low)
		{
			if (has_roml && loram && hiram)
			{
				memset(s->read_map + 0x80, 5, 0x20); /* $8000-$9FFF ROML */
			}
			if (has_romh && game_low && hiram)
			{
				s->is_basic_on = false;              /* ROMH replaces BASIC */
				memset(s->read_map + 0xA0, 6, 0x20); /* 16K: ROMH at $A000-$BFFF */
			}
		}
	}
}

uint8_t c64_state_port_pins(const c64_machine_state* s)
{
	const uint8_t ddr = s->RAM[0];
	const uint8_t pulled = s->deck.playing ? 0x07 : 0x17;
	return (uint8_t)((s->RAM[1] & ddr) | (pulled & ~ddr));
}

uint8_t c64_state_ram_read_fetch(c64_machine_state* s, uint16_t address)
{
	if (s->raw_ram)
	{
		return s->RAM[address]; /* bare 6502 + flat RAM (CPU test vectors) */
	}

	const uint8_t type = s->read_map[address >> 8];

	if (type == 0)
	{
		if (address == 1)
		{
			return c64_state_port_pins(s);
		}
		return s->RAM[address];
	}

	if (type == 1)
	{
		return c64_state_roms(s)->basic.p[address & 0x1FFF];
	}
	if (type == 2)
	{
		return c64_state_roms(s)->kernal.p[address & 0x1FFF];
	}
	if (type == 3)
	{
		return c64_state_roms(s)->characters.p[address & 0x0FFF];
	}

	if (type == 4)
	{
		if (address < 0xD400)
		{
			return c64_state_read_vic(s, address);
		}
		if (address < 0xD800)
		{
			return c64_state_sid_read(s, (uint16_t)(address & 0x1F));
		}
		if (address < 0xDC00)
		{
			return (uint8_t)(s->color_ram[address & 0x3FF] & 0x0F); /* 4-bit cells */
		}
		if (address < 0xDD00)
		{
			return c64_state_read_cia1(s, address);
		}
		if (address < 0xDE00)
		{
			return c64_state_read_cia2(s, address);
		}
		/* $DE00-$DFFF I/O expansion: some cartridges bank-switch on read. */
		if (s->cart.enabled)
		{
			uint8_t out = 0;
			const bool served = c64_cart_read_io(s, address, &out);
			c64_state_update_memory_map(s);
			if (served)
			{
				return out;
			}
		}
		return 0xFF; /* nothing drives the bus there */
	}

	if (type == 5 || type == 6)
	{
		uint8_t out = 0;
		if (type == 5)
		{
			c64_cart_touch_roml(s, address);
		}
		if (s->cart.enabled && c64_cart_read(s, address, &out))
		{
			return out;
		}
		if (type == 6 && s->is_basic_on && address >= 0xA000 && address < 0xC000)
		{
			return c64_state_roms(s)->basic.p[address & 0x1FFF];
		}
		if (type == 6 && s->is_kernal_on && address >= 0xE000)
		{
			return c64_state_roms(s)->kernal.p[address & 0x1FFF];
		}
		return s->RAM[address];
	}

	return s->RAM[address];
}

uint8_t c64_state_ram_read(c64_machine_state* s, uint16_t address)
{
	const uint8_t value = c64_state_ram_read_fetch(s, address);
	if (s->dbg.has_read_watch)
	{
		c64_debug_on_read(s, address, value);
	}
	return value;
}

void c64_state_ram_write(c64_machine_state* s, uint16_t address, uint8_t value)
{
	if (s->dbg.has_write_watch)
	{
		uint8_t old_val = s->RAM[address];
		if (!s->raw_ram && s->write_map[address >> 8] != 0 && s->is_io_on)
		{
			if (address < 0xD400)
			{
				old_val = c64_debug_peek_space(s, C64_MEMORY_VIC, address);
			}
			else if (address < 0xD800)
			{
				old_val = c64_debug_peek_space(s, C64_MEMORY_SID, address);
			}
			else if (address < 0xDC00)
			{
				old_val = c64_debug_peek_space(s, C64_MEMORY_COLOR, address);
			}
			else if (address < 0xDD00)
			{
				old_val = c64_debug_peek_space(s, C64_MEMORY_CIA1, address);
			}
			else if (address < 0xDE00)
			{
				old_val = c64_debug_peek_space(s, C64_MEMORY_CIA2, address);
			}
		}
		c64_debug_on_write(s, address, old_val, value);
	}

	if (s->raw_ram) /* bare 6502 + flat RAM */
	{
		s->RAM[address] = value;
		return;
	}

	if (s->write_map[address >> 8] == 0) /* RAM */
	{
		if (address > 1)
		{
			s->RAM[address] = value;
			return;
		}
		if (address == 0)
		{
			s->RAM[0] = value;
			c64_state_update_memory_map(s);
			return;
		}
		/* address == 1: store the full latch and re-evaluate banking. */
		s->RAM[1] = value;
		c64_state_update_memory_map(s);
		return;
	}

	/* I/O write (write_map == 1). If the CPU banked I/O out mid-access fall back to RAM underneath. */
	if (!s->is_io_on)
	{
		s->RAM[address] = value;
		return;
	}

	// clang-format off
	if (address < 0xD400) { c64_state_vic_bus_write(s, address, value); return; }
	if (address < 0xD800) { c64_state_sid_write(s, (uint16_t)(address & 0x1F), value); return; }
	if (address < 0xDC00) { s->color_ram[address & 0x3FF] = (uint8_t)(value & 0x0F); return; }
	if (address < 0xDD00) { c64_state_write_cia1(s, address, value); return; }
	if (address < 0xDE00) { c64_state_write_cia2(s, address, value); return; }
	// clang-format on
	/* $DE00-$DFFF I/O expansion: cartridge bank switching. Nothing is stored there without a cartridge. */
	if (s->cart.enabled)
	{
		c64_cart_write_io(s, address, value);
		c64_state_update_memory_map(s);
	}
}

uint8_t c64_state_read_vic(c64_machine_state* s, uint16_t address)
{
	/* The VIC-II has 47 registers at $D000-$D02E and mirrors its 64-byte block every 64 bytes through $D3FF. */
	const uint32_t reg = address & 0x3Fu;
	uint8_t* const regs = s->vic.regs;

	/* The raster as the instruction's read cycle finds it, which may be in the next line. */
	int32_t raster_line = s->vic.raster_line;
	if (s->vic.line_cycle + s->bus_delay >= CYCLES_PER_RASTER_LINE && ++raster_line >= RASTER_LINES_PER_FRAME)
	{
		raster_line = 0;
	}

	switch (reg)
	{
	case 0x12: /* raster counter low 8 bits */ return (uint8_t)(raster_line & 0xFF);
	case 0x11: /* control register 1: bit 7 is raster bit 8 */
		return (uint8_t)((regs[0x11] & 0x7F) | ((raster_line & 0x100) >> 1));
	case 0x16: /* control register 2: bits 6-7 are unused (read as 1) */ return (uint8_t)(regs[0x16] | 0xC0);
	case 0x18: /* memory pointers: bit 0 is unused (read as 1) */ return (uint8_t)(regs[0x18] | 0x01);
	case 0x19: /* interrupt status: bits 4-6 are unused (read as 1) */ return (uint8_t)(s->vic.irq_status | 0x70);
	case 0x1A: /* interrupt enable: bits 4-7 are unused (read as 1) */ return (uint8_t)(s->vic.irq_enable | 0xF0);
	case 0x1E: /* sprite-sprite collision (cleared on read) */
	case 0x1F: /* sprite-background collision (cleared on read) */
	{
		const uint8_t v = regs[reg];
		regs[reg] = 0;
		return v;
	}
	default:
		/* Colour registers $D020-$D02E only use the low nibble; the high nibble reads back as 1. Registers
		   $D02F-$D03F do not exist and read as $FF. */
		if (reg >= 0x20 && reg <= 0x2E)
		{
			return (uint8_t)(regs[reg] | 0xF0);
		}
		if (reg >= 0x2F)
		{
			return 0xFF;
		}
		return regs[reg];
	}
}

void c64_state_write_vic(c64_machine_state* s, uint16_t address, uint8_t value)
{
	const uint32_t reg = address & 0x3Fu;
	uint8_t* const regs = s->vic.regs;
	switch (reg)
	{
	case 0x11:
		regs[reg] = value;
		s->vic.raster_compare = (uint16_t)(regs[0x12] | ((value & 0x80) << 1));
		if (s->vic.raster_line == 0x30 && (value & 0x10) != 0)
		{
			s->vic.bad_lines = true;
		}
		c64_state_check_raster_compare(s);
		return;
	case 0x12:
		regs[reg] = value;
		s->vic.raster_compare = (uint16_t)(((regs[0x11] & 0x80) << 1) | value);
		c64_state_check_raster_compare(s);
		return;
	case 0x19:
		/* Acknowledge interrupts: writing 1s clears the matching status bits. */
		s->vic.irq_status = (uint8_t)(s->vic.irq_status & ~(value & 0x0F));
		c64_state_update_vic_irq(s);
		return;
	case 0x1A:
		s->vic.irq_enable = (uint8_t)(value & 0x0F);
		regs[reg] = value;
		c64_state_update_vic_irq(s);
		return;
	case 0x1E: /* collision registers are read-only */
	case 0x1F: return;
	default:
		if (reg < 0x2F)
		{
			regs[reg] = value;
		}
		return;
	}
}

void c64_state_vic_bus_write(c64_machine_state* s, uint16_t address, uint8_t value)
{
	/* The chip runs an instruction's cycles only once it has executed, so a write in its last cycle waits for tick_vic
	   to reach that cycle, and lands after whatever the chip does before it. */
	if (s->bus_delay > 0 && s->vic.pending_count < C64_VIC_PENDING_WRITES)
	{
		s->vic.pending[s->vic.pending_count++] = (c64_vic_write){.delay = s->bus_delay,
		                                                         .reg = (uint8_t)(address & 0x3F),
		                                                         .value = value};
		return;
	}
	c64_state_write_vic(s, address, value);
}

uint8_t c64_state_read_cia1(c64_machine_state* s, uint16_t address)
{
	/* The CIA has 16 registers mirrored every 16 bytes through its $DC00-$DCFF page. */
	const uint32_t reg = address & 0x0Fu;
	const uint8_t* const regs = s->cia1.regs;

	switch (reg)
	{
	case 0x00: /* Port A - joystick 2 + keyboard rows when columns are driven */
	{
		/* Pins configured as inputs float high; only output bits read back the latch. */
		const uint8_t ddra = regs[2];
		uint8_t result = (uint8_t)(((regs[0] & ddra) | ~ddra) & s->joystick2);
		/* Reverse scan: a game driving columns low on Port B (DDRB output) and reading Port A sees a row bit pulled low
		   where a key is pressed. */
		const uint8_t ddrb = regs[3];
		const uint8_t col_out = regs[1];
		for (int c = 0; c < 8; ++c)
		{
			if ((ddrb & (1u << c)) != 0 && (col_out & (1u << c)) == 0)
			{
				for (int r = 0; r < 8; ++r)
				{
					if ((s->key_matrix[r] & (1u << c)) == 0)
					{
						result = (uint8_t)(result & ~(1u << r));
					}
				}
			}
		}
		return result;
	}
	case 0x01: /* Port B - joystick 1 + keyboard columns for the selected rows */
	{
		const uint8_t ddrb = regs[3];
		uint8_t result = (uint8_t)(((regs[1] & ddrb) | ~ddrb) & s->joystick1);
		/* Rows are the Port A outputs (DDRA bit set, latch bit low = row selected). */
		const uint8_t ddra = regs[2];
		const uint8_t row_out = regs[0];
		for (int r = 0; r < 8; ++r)
		{
			if ((ddra & (1u << r)) != 0 && (row_out & (1u << r)) == 0)
			{
				result = (uint8_t)(result & s->key_matrix[r]);
			}
		}
		return result;
	}
	case 0x04: return (uint8_t)(s->cia1.timer_a_counter & 0xFF);
	case 0x05: return (uint8_t)((s->cia1.timer_a_counter >> 8) & 0xFF);
	case 0x06: return (uint8_t)(s->cia1.timer_b_counter & 0xFF);
	case 0x07: return (uint8_t)((s->cia1.timer_b_counter >> 8) & 0xFF);
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: return c64_state_read_tod(&s->cia1, reg - 8);
	case 0x0D: /* ICR - reading returns and clears the flags */
	{
		const uint8_t v = s->cia1.icr_data;
		s->cia1.icr_data = 0;
		c64_state_update_irq_line(s);
		return v;
	}
	case 0x0E: return s->cia1.cra;
	case 0x0F: return s->cia1.crb;
	default: return regs[reg];
	}
}

/* A write to $DC0D/$DD0D sets (bit 7 set) or clears the mask bits it names. The ICR's bit 7 then says whether a
   latched source is enabled, so a source enabled after its flag latched interrupts at once, as on the 6526. */
static void cia_write_icr_mask(c64_cia* c, uint8_t value)
{
	if ((value & 0x80) != 0)
	{
		c->icr_mask = (uint8_t)(c->icr_mask | (value & 0x1F));
	}
	else
	{
		c->icr_mask = (uint8_t)(c->icr_mask & ~(value & 0x1F));
	}
	c->timer_a_int_enabled = (c->icr_mask & 0x01) != 0;
	c->timer_b_int_enabled = (c->icr_mask & 0x02) != 0;
	if ((c->icr_data & c->icr_mask & 0x1F) != 0)
	{
		c->icr_data |= 0x80;
	}
	else
	{
		c->icr_data &= 0x7F;
	}
}

void c64_state_write_cia1(c64_machine_state* s, uint16_t address, uint8_t value)
{
	const uint32_t reg = address & 0x0Fu;

	switch (reg)
	{
	case 0x04: s->cia1.timer_a_latch = (uint16_t)((s->cia1.timer_a_latch & 0xFF00) | value); break;
	case 0x05:
		s->cia1.timer_a_latch = (uint16_t)((s->cia1.timer_a_latch & 0x00FF) | (value << 8));
		if (!s->cia1.timer_a_running)
		{
			s->cia1.timer_a_counter = s->cia1.timer_a_latch;
		}
		break;
	case 0x06: s->cia1.timer_b_latch = (uint16_t)((s->cia1.timer_b_latch & 0xFF00) | value); break;
	case 0x07:
		s->cia1.timer_b_latch = (uint16_t)((s->cia1.timer_b_latch & 0x00FF) | (value << 8));
		if (!s->cia1.timer_b_running)
		{
			s->cia1.timer_b_counter = s->cia1.timer_b_latch;
		}
		break;
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: c64_state_write_tod(&s->cia1, reg - 8, value); break;
	case 0x0D:
		cia_write_icr_mask(&s->cia1, value);
		c64_state_update_irq_line(s);
		break;
	case 0x0E:
		s->cia1.cra = (uint8_t)(value & ~0x10);
		s->cia1.timer_a_running = (value & 0x01) != 0;
		if ((value & 0x10) != 0)
		{
			s->cia1.timer_a_counter = s->cia1.timer_a_latch;
		}
		break;
	case 0x0F:
		s->cia1.crb = (uint8_t)(value & ~0x10);
		s->cia1.timer_b_running = (value & 0x01) != 0;
		if ((value & 0x10) != 0)
		{
			s->cia1.timer_b_counter = s->cia1.timer_b_latch;
		}
		break;
	default: s->cia1.regs[reg] = value; break;
	}
}

uint8_t c64_state_read_cia2(c64_machine_state* s, uint16_t address)
{
	const uint32_t reg = address & 0x0Fu;
	const uint8_t* const regs = s->cia2.regs;

	switch (reg)
	{
	case 0x00:
		/* Port A drives the VIC bank on bits 0-1; lines set to input float high. */
		return (uint8_t)((regs[0] & regs[2]) | (0xFF & ~regs[2]));
	case 0x04: return (uint8_t)(s->cia2.timer_a_counter & 0xFF);
	case 0x05: return (uint8_t)((s->cia2.timer_a_counter >> 8) & 0xFF);
	case 0x06: return (uint8_t)(s->cia2.timer_b_counter & 0xFF);
	case 0x07: return (uint8_t)((s->cia2.timer_b_counter >> 8) & 0xFF);
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: return c64_state_read_tod(&s->cia2, reg - 8);
	case 0x0D:
	{
		const uint8_t v = s->cia2.icr_data;
		s->cia2.icr_data = 0;
		c64_state_update_nmi(s);
		return v;
	}
	case 0x0E: return s->cia2.cra;
	case 0x0F: return s->cia2.crb;
	default: return regs[reg];
	}
}

void c64_state_write_cia2(c64_machine_state* s, uint16_t address, uint8_t value)
{
	const uint32_t reg = address & 0x0Fu;

	switch (reg)
	{
	case 0x04: s->cia2.timer_a_latch = (uint16_t)((s->cia2.timer_a_latch & 0xFF00) | value); break;
	case 0x05:
		s->cia2.timer_a_latch = (uint16_t)((s->cia2.timer_a_latch & 0x00FF) | (value << 8));
		if (!s->cia2.timer_a_running)
		{
			s->cia2.timer_a_counter = s->cia2.timer_a_latch;
		}
		break;
	case 0x06: s->cia2.timer_b_latch = (uint16_t)((s->cia2.timer_b_latch & 0xFF00) | value); break;
	case 0x07:
		s->cia2.timer_b_latch = (uint16_t)((s->cia2.timer_b_latch & 0x00FF) | (value << 8));
		if (!s->cia2.timer_b_running)
		{
			s->cia2.timer_b_counter = s->cia2.timer_b_latch;
		}
		break;
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: c64_state_write_tod(&s->cia2, reg - 8, value); break;
	case 0x0D:
		cia_write_icr_mask(&s->cia2, value);
		c64_state_update_nmi(s);
		break;
	case 0x0E:
		s->cia2.cra = (uint8_t)(value & ~0x10);
		s->cia2.timer_a_running = (value & 0x01) != 0;
		if ((value & 0x10) != 0)
		{
			s->cia2.timer_a_counter = s->cia2.timer_a_latch;
		}
		break;
	case 0x0F:
		s->cia2.crb = (uint8_t)(value & ~0x10);
		s->cia2.timer_b_running = (value & 0x01) != 0;
		if ((value & 0x10) != 0)
		{
			s->cia2.timer_b_counter = s->cia2.timer_b_latch;
		}
		break;
	default:
		s->cia2.regs[reg] = value; /* port A bits 0-1 select the VIC bank */
		break;
	}
}

uint8_t c64_state_read_tod(c64_cia* c, uint32_t reg)
{
	/* Reading the hours freezes the read-out, so the four registers read as one time; reading the tenths lets it run
	   on. */
	if (reg == 3 && !c->tod_latched)
	{
		memcpy(c->tod_latch, c->tod, sizeof(c->tod));
		c->tod_latched = true;
	}
	const uint8_t value = c->tod_latched ? c->tod_latch[reg] : c->tod[reg];
	if (reg == 0)
	{
		c->tod_latched = false;
	}
	return value;
}

void c64_state_write_tod(c64_cia* c, uint32_t reg, uint8_t value)
{
	static const uint8_t masks[4] = {0x0F, 0x7F, 0x7F, 0x9F};
	value = (uint8_t)(value & masks[reg]);

	/* CRB bit 7 points writes at the alarm rather than the clock. */
	if ((c->crb & 0x80) != 0)
	{
		c->tod_alarm[reg] = value;
		return;
	}

	c->tod[reg] = value;
	if (reg == 3)
	{
		c->tod_running = false;
	}
	if (reg == 0)
	{
		c->tod_running = true;
		c->tod_ticks = 0;
	}
}

void c64_state_tick_tod(c64_machine_state* s, c64_cia* c, int32_t cycles, bool is_cia2)
{
	if (!c->tod_running)
	{
		return;
	}

	c->tod_cycles += cycles;
	while (c->tod_cycles >= TOD_TICK_CYCLES)
	{
		c->tod_cycles -= TOD_TICK_CYCLES;
		/* CRA bit 7 says the mains is 50 Hz, so five ticks make a tenth; clear,
		   the chip expects 60 Hz and counts six. */
		if (++c->tod_ticks < ((c->cra & 0x80) != 0 ? 5 : 6))
		{
			continue;
		}
		c->tod_ticks = 0;

		c->tod[0] = (uint8_t)((c->tod[0] + 1) % 10);
		if (c->tod[0] == 0)
		{
			c->tod[1] = c64_bcd_increment(c->tod[1]);
			if (c->tod[1] == 0x60)
			{
				c->tod[1] = 0;
				c->tod[2] = c64_bcd_increment(c->tod[2]);
				if (c->tod[2] == 0x60)
				{
					c->tod[2] = 0;
					const uint8_t pm = c->tod[3] & 0x80;
					const uint8_t hours = c->tod[3] & 0x1F;
					if (hours == 0x11)
					{
						c->tod[3] = (uint8_t)(0x12 | (pm ^ 0x80));
					}
					else if (hours == 0x12)
					{
						c->tod[3] = (uint8_t)(0x01 | pm);
					}
					else
					{
						c->tod[3] = (uint8_t)(c64_bcd_increment(hours) | pm);
					}
				}
			}
		}

		if (memcmp(c->tod, c->tod_alarm, sizeof(c->tod)) == 0)
		{
			c->icr_data |= 0x04;
			if ((c->icr_mask & 0x04) != 0)
			{
				c->icr_data |= 0x80;
				if (is_cia2)
				{
					c64_state_update_nmi(s);
				}
				else
				{
					c64_state_update_irq_line(s);
				}
			}
		}
	}
}

uint8_t c64_state_sid_read(c64_machine_state* s, uint16_t reg)
{
	return c64_sid_chip_read(&s->sid, (uint8_t)(reg & 0x1F));
}

void c64_state_sid_write(c64_machine_state* s, uint16_t reg, uint8_t value)
{
	const uint8_t offset = (uint8_t)(reg & 0x1F);
	s->sid_regs[offset] = value;
	++s->sid_writes[offset];
	if (s->audio_enabled)
	{
		/* The write lands on the instruction's write cycle, not its first. */
		c64_sid_chip_write(&s->sid, offset, value, s->clock_ticks + s->bus_delay);
	}
	else
	{
		c64_sid_chip_write_now(&s->sid, offset, value);
	}
}

void c64_state_update_vic_irq(c64_machine_state* s)
{
	/* $D019 bit 7 is set while any latched source is also enabled in $D01A. */
	if ((s->vic.irq_status & s->vic.irq_enable & 0x0F) != 0)
	{
		s->vic.irq_status |= 0x80;
	}
	else
	{
		s->vic.irq_status &= 0x7F;
	}
	s->vic.regs[0x19] = s->vic.irq_status;
	c64_state_update_irq_line(s);
}

void c64_state_check_raster_compare(c64_machine_state* s)
{
	/* The compare coming to match the line raises the interrupt, whether the line moved on or the compare was
	   written, but a line raises it only once. */
	const bool matched = s->vic.raster_line == s->vic.raster_compare;
	if (matched && !s->vic.raster_matched)
	{
		s->vic.irq_status |= 0x01;
		c64_state_update_vic_irq(s);
	}
	s->vic.raster_matched = matched;
}

void c64_state_update_irq_line(c64_machine_state* s)
{
	const bool vic_irq = (s->vic.irq_status & 0x80) != 0;
	const bool cia_irq = (s->cia1.icr_data & 0x80) != 0;
	s->irq_pending = vic_irq || cia_irq || s->ext_irq;
}

void c64_state_update_nmi(c64_machine_state* s)
{
	/* Any enabled CIA2 source (both timers, serial, flag) drives NMI, edge triggered. */
	const bool nmi_active = (s->cia2.icr_data & s->cia2.icr_mask & 0x1F) != 0;

	if (nmi_active && s->cia2.nmi_line)
	{
		s->cia2.nmi_line = false; /* high -> low transition raises the NMI */
		s->nmi_pending = true;
	}
	else if (!nmi_active)
	{
		s->cia2.nmi_line = true; /* release the line */
	}
}

static void c64_cia_raise(c64_machine_state* s, c64_cia* c, uint8_t flag, bool enabled, bool is_cia2)
{
	c->icr_data |= flag;
	if (enabled)
	{
		c->icr_data |= 0x80;
		if (is_cia2)
		{
			c64_state_update_nmi(s);
		}
		else
		{
			c64_state_update_irq_line(s);
		}
	}
}

void c64_state_cia1_flag(c64_machine_state* s)
{
	c64_cia_raise(s, &s->cia1, 0x10, (s->cia1.icr_mask & 0x10) != 0, false);
}

void c64_state_tick_cia(c64_machine_state* s, c64_cia* c, int32_t cycles, bool is_cia2)
{
	int32_t timer_a_underflows = 0;

	/* CRA bit 5 counts transitions on the CNT pin, which nothing on a C64 drives. */
	if (c->timer_a_running && (c->cra & 0x20) == 0)
	{
		c->timer_a_counter -= cycles;
		/* A single call can span several periods when the latch is smaller than the instruction's cycle count, so keep
		   reloading until the counter is positive. */
		while (c->timer_a_counter <= 0)
		{
			++timer_a_underflows;
			if ((c->cra & 0x08) != 0) /* one-shot */
			{
				c->timer_a_counter = c->timer_a_latch;
				c->timer_a_running = false;
				c->cra = (uint8_t)(c->cra & ~0x01);
				break;
			}
			c->timer_a_counter += c->timer_a_latch != 0 ? c->timer_a_latch : 0x10000;
		}

		if (timer_a_underflows > 0)
		{
			c64_cia_raise(s, c, 0x01, c->timer_a_int_enabled, is_cia2);

			/* Timer B counting Timer A underflows (CRB bits 5-6 = 10 or 11). */
			if (c->timer_b_running && (c->crb & 0x60) >= 0x40)
			{
				c->timer_b_counter -= timer_a_underflows;
				bool underflowed = false;
				/* Its period is its latch, counted in Timer A's underflows, as the clock-counted timers' is in
				   cycles. */
				while (c->timer_b_counter <= 0)
				{
					underflowed = true;
					if ((c->crb & 0x08) != 0)
					{
						c->timer_b_counter = c->timer_b_latch;
						c->timer_b_running = false;
						c->crb = (uint8_t)(c->crb & ~0x01);
						break;
					}
					c->timer_b_counter += c->timer_b_latch != 0 ? c->timer_b_latch : 0x10000;
				}
				if (underflowed)
				{
					c64_cia_raise(s, c, 0x02, c->timer_b_int_enabled, is_cia2);
				}
			}
		}
	}

	/* Timer B counting the system clock (CRB bits 5-6 = 00). */
	if (c->timer_b_running && (c->crb & 0x60) == 0x00)
	{
		c->timer_b_counter -= cycles;
		bool underflowed = false;
		while (c->timer_b_counter <= 0)
		{
			underflowed = true;
			if ((c->crb & 0x08) != 0)
			{
				c->timer_b_counter = c->timer_b_latch;
				c->timer_b_running = false;
				c->crb = (uint8_t)(c->crb & ~0x01);
				break;
			}
			c->timer_b_counter += c->timer_b_latch != 0 ? c->timer_b_latch : 0x10000;
		}
		if (underflowed)
		{
			c64_cia_raise(s, c, 0x02, c->timer_b_int_enabled, is_cia2);
		}
	}

	c64_state_tick_tod(s, c, cycles, is_cia2);
}
