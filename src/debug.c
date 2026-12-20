/* lib64 by Zac Walker
 *
 * Machine introspection (see lib64/debug.h): a passive read of the emulated chips plus a 6502 disassembler driven by
 * the shared opcode table, and the debugger's hooks on the bus - the breakpoint and watchpoint masks, the watchpoint
 * checks and the instruction trace ring.
 */

#include "machine_state.h"
#include "opcodes.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* The addressing-mode names in opcodes.c, in a form that is cheap to switch on. Matching the strings once here keeps
   the format table below readable. */
typedef enum addr_mode
{
	AM_UNKNOWN,
	AM_IMPLIED,
	AM_ACCUMULATOR,
	AM_IMMEDIATE,
	AM_ZP,
	AM_ZP_X,
	AM_ZP_Y,
	AM_ABS,
	AM_ABS_X,
	AM_ABS_Y,
	AM_IND,
	AM_IND_X,
	AM_IND_Y,
	AM_RELATIVE,
} addr_mode;

typedef struct mode_entry
{
	const char* text;
	addr_mode mode;
} mode_entry;

static addr_mode mode_of(const char* name)
{
	// clang-format off
	static const mode_entry table[] = {
		{"implied", AM_IMPLIED},
		{"accumulator", AM_ACCUMULATOR},
		{"#immediate", AM_IMMEDIATE},
		{"$zero page", AM_ZP},
		{"$zero page,X", AM_ZP_X},
		{"$zero page,Y", AM_ZP_Y},
		{"$absolute", AM_ABS},
		{"$absolute,X", AM_ABS_X},
		{"$absolute,Y", AM_ABS_Y},
		{"($indirect)", AM_IND},
		{"($indirect,X)", AM_IND_X},
		{"($indirect),Y", AM_IND_Y},
		{"relative", AM_RELATIVE},
	};
	// clang-format on
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
	{
		if (strcmp(name, table[i].text) == 0)
		{
			return table[i].mode;
		}
	}
	return AM_UNKNOWN;
}

static dd_string mode_name(uint32_t mode)
{
	switch (mode)
	{
	case 0: return dd_string_cstr("TEXT");
	case 1: return dd_string_cstr("MC TEXT");
	case 2: return dd_string_cstr("BITMAP");
	case 3: return dd_string_cstr("MC BITMAP");
	case 4: return dd_string_cstr("ECM TEXT");
	default: return dd_string_cstr("INVALID");
	}
}

/* Formats the instruction whose opcode and operand bytes begin bytes, three of them, as it would read at address (branch
   targets are resolved), into out as NUL-terminated text, cut to fit. Returns its length in bytes (1-3). */
static size_t format_instruction(uint16_t address, dd_view_u8 bytes, dd_slice_u8 out)
{
	const uint8_t opcode = c64_view_u8_at(bytes, 0);
	const char* name = c64_opcodes[opcode].name;
	/* A JAM has no length; report 1 so callers walking a listing keep advancing. */
	const size_t length = c64_opcodes[opcode].length > 0 ? c64_opcodes[opcode].length : 1;
	const uint8_t lo = c64_view_u8_at(bytes, 1);
	const uint16_t word = (uint16_t)(lo | (uint32_t)c64_view_u8_at(bytes, 2) << 8);
	char* const text = (char*)out.p;
	const size_t cap = out.len;

	if (cap == 0)
	{
		return length;
	}
	switch (mode_of(c64_opcodes[opcode].addressing_mode))
	{
	case AM_IMPLIED: (void)snprintf(text, cap, "%s", name); break;
	case AM_ACCUMULATOR: (void)snprintf(text, cap, "%s A", name); break;
	case AM_IMMEDIATE: (void)snprintf(text, cap, "%s #$%02" PRIX8, name, lo); break;
	case AM_ZP: (void)snprintf(text, cap, "%s $%02" PRIX8, name, lo); break;
	case AM_ZP_X: (void)snprintf(text, cap, "%s $%02" PRIX8 ",X", name, lo); break;
	case AM_ZP_Y: (void)snprintf(text, cap, "%s $%02" PRIX8 ",Y", name, lo); break;
	case AM_ABS: (void)snprintf(text, cap, "%s $%04" PRIX16, name, word); break;
	case AM_ABS_X: (void)snprintf(text, cap, "%s $%04" PRIX16 ",X", name, word); break;
	case AM_ABS_Y: (void)snprintf(text, cap, "%s $%04" PRIX16 ",Y", name, word); break;
	case AM_IND: (void)snprintf(text, cap, "%s ($%04" PRIX16 ")", name, word); break;
	case AM_IND_X: (void)snprintf(text, cap, "%s ($%02" PRIX8 ",X)", name, lo); break;
	case AM_IND_Y: (void)snprintf(text, cap, "%s ($%02" PRIX8 "),Y", name, lo); break;
	case AM_RELATIVE:
	{
		const uint16_t target = (uint16_t)(address + 2 + (int8_t)lo);
		(void)snprintf(text, cap, "%s $%04" PRIX16, name, target);
		break;
	}
	case AM_UNKNOWN: (void)snprintf(text, cap, "?? $%02" PRIX8, opcode); break;
	}

	return length;
}

size_t c64_disassemble(uint16_t address, dd_view_u8 bytes, dd_slice_u8 out)
{
	uint8_t window[3] = {0, 0, 0};
	const size_t n = bytes.len < 3 ? bytes.len : 3;
	for (size_t i = 0; i < n; i++)
	{
		window[i] = bytes.p[i];
	}
	return format_instruction(address, dd_view_of(window, sizeof window), out);
}

/* Reads a byte through the current banking map without any I/O side effects. Addresses that select an I/O register
   return the RAM hidden underneath. */
uint8_t c64_debug_peek(const c64_machine_state* s, uint16_t address)
{
	if (s->raw_ram)
	{
		return s->RAM[address];
	}

	switch (s->read_map[address >> 8])
	{
	case 1: return c64_state_roms(s)->basic.p[address & 0x1FFF];
	case 2: return c64_state_roms(s)->kernal.p[address & 0x1FFF];
	case 3: return c64_state_roms(s)->characters.p[address & 0x0FFF];
	case 5:
	case 6:
	{
		uint8_t out = 0;
		if (s->cart.enabled && c64_cart_read(s, address, &out))
		{
			return out;
		}
		if (s->read_map[address >> 8] == 6 && s->is_basic_on && address >= 0xA000 && address < 0xC000)
		{
			return c64_state_roms(s)->basic.p[address & 0x1FFF];
		}
		if (s->read_map[address >> 8] == 6 && s->is_kernal_on && address >= 0xE000)
		{
			return c64_state_roms(s)->kernal.p[address & 0x1FFF];
		}
		return s->RAM[address];
	}
	default: return s->RAM[address]; /* RAM, and the RAM hidden under I/O */
	}
}

/* Side-effect-free peek from any named address space. */
uint8_t c64_debug_peek_space(const c64_machine_state* s, c64_memory_space space, uint16_t address)
{
	switch (space)
	{
	case C64_MEMORY_CPU: return c64_debug_peek(s, address);
	case C64_MEMORY_RAM: return s->RAM[address];
	case C64_MEMORY_COLOR: return s->color_ram[address & 0x03FF] & 0x0F;
	case C64_MEMORY_VIC:
	{
		const uint32_t reg = address & 0x3Fu;
		if (reg == 0x12)
		{
			return (uint8_t)(s->vic.raster_line & 0xFF);
		}
		if (reg == 0x11)
		{
			return (uint8_t)((s->vic.regs[0x11] & 0x7F) | ((s->vic.raster_line & 0x100) >> 1));
		}
		if (reg == 0x19)
		{
			return (uint8_t)(s->vic.irq_status | 0x70);
		}
		if (reg == 0x1A)
		{
			return (uint8_t)(s->vic.irq_enable | 0xF0);
		}
		if (reg >= 0x2F)
		{
			return 0xFF;
		}
		return s->vic.regs[reg];
	}
	case C64_MEMORY_CIA1:
	case C64_MEMORY_CIA2:
	{
		const c64_cia* c = (space == C64_MEMORY_CIA1) ? &s->cia1 : &s->cia2;
		const uint32_t reg = address & 0x0Fu;
		switch (reg)
		{
		case 0x04: return (uint8_t)((uint32_t)c->timer_a_counter & 0xFF);
		case 0x05: return (uint8_t)(((uint32_t)c->timer_a_counter >> 8) & 0xFF);
		case 0x06: return (uint8_t)((uint32_t)c->timer_b_counter & 0xFF);
		case 0x07: return (uint8_t)(((uint32_t)c->timer_b_counter >> 8) & 0xFF);
		case 0x08:
		case 0x09:
		case 0x0A:
		case 0x0B: return c->tod[reg - 8];
		case 0x0D: return c->icr_data;
		case 0x0E: return c->cra;
		case 0x0F: return c->crb;
		default: return c->regs[reg];
		}
	}
	case C64_MEMORY_SID: return s->sid_regs[address & 0x1F];
	}
	return 0;
}

void c64_debug_capture(const c64_machine_state* s, c64_debug_snapshot* out)
{
	out->pc = s->cpu.pc;
	out->a = s->cpu.a;
	out->x = s->cpu.x;
	out->y = s->cpu.y;
	out->sp = s->cpu.sp;
	out->status = s->cpu.status;
	out->cycles = s->clock_ticks;
	out->instructions = s->instruction_count;
	out->irq_pending = s->irq_pending;
	out->nmi_pending = s->nmi_pending;
	out->halted = s->cpu_halted;

	const uint8_t ddr = s->RAM[0];
	out->port = (uint8_t)((s->RAM[1] & ddr) | (0x17 & ~ddr));
	out->basic_on = s->is_basic_on;
	out->kernal_on = s->is_kernal_on;
	out->io_on = s->is_io_on;
	out->char_on = s->is_char_on;
	out->cart_inserted = s->cart.enabled;

	out->irq_vector = (uint16_t)(s->RAM[0x0314] | (s->RAM[0x0315] << 8));
	out->nmi_vector = (uint16_t)(s->RAM[0x0318] | (s->RAM[0x0319] << 8));
	out->hw_irq_vector = (uint16_t)(s->RAM[0xFFFE] | (s->RAM[0xFFFF] << 8));
	out->hw_nmi_vector = (uint16_t)(s->RAM[0xFFFA] | (s->RAM[0xFFFB] << 8));

	/* VIC-II, from the register file the picture is drawn from. */
	const uint8_t* const vic = s->vic.regs;
	out->ctrl1 = vic[0x11];
	out->ctrl2 = vic[0x16];
	out->mem_ptr = vic[0x18];
	out->border = vic[0x20] & 0x0F;
	out->background = vic[0x21] & 0x0F;
	for (int i = 0; i < 3; ++i)
	{
		out->bg_colors[i] = vic[0x22 + i] & 0x0F;
	}
	out->sprite_mc[0] = vic[0x25] & 0x0F;
	out->sprite_mc[1] = vic[0x26] & 0x0F;
	out->raster = (uint16_t)s->vic.raster_line;
	out->raster_compare = s->vic.raster_compare;
	out->vic_irq_enable = s->vic.irq_enable;
	out->vic_irq_status = s->vic.irq_status;
	out->sprite_enable = vic[0x15];
	out->sprite_sprite_hit = vic[0x1E];
	out->sprite_bg_hit = vic[0x1F];

	const uint8_t port_a = (uint8_t)((s->cia2.regs[0] & s->cia2.regs[2]) | ~s->cia2.regs[2]);
	const uint32_t bank_num = ~(uint32_t)port_a & 0x03u;
	out->vic_bank = (uint16_t)(bank_num * 0x4000);
	out->screen_base = (uint16_t)(out->vic_bank + ((out->mem_ptr >> 4) & 0x0F) * 0x0400);
	out->char_base = (uint16_t)(out->vic_bank + ((out->mem_ptr >> 1) & 0x07) * 0x0800);
	out->bitmap_base = (uint16_t)(out->vic_bank + ((out->mem_ptr & 0x08) != 0 ? 0x2000 : 0));

	for (int i = 0; i < 8; ++i)
	{
		const uint8_t bit = (uint8_t)(1u << i);
		c64_sprite_snapshot* sp = &out->sprites[i];
		sp->x = (uint16_t)(vic[i * 2] | ((vic[0x10] & bit) != 0 ? 0x100 : 0));
		sp->y = vic[i * 2 + 1];
		sp->pointer = s->RAM[(uint16_t)(out->screen_base + 0x03F8 + i)];
		sp->color = vic[0x27 + i] & 0x0F;
		sp->enabled = (vic[0x15] & bit) != 0;
		sp->multicolor = (vic[0x1C] & bit) != 0;
		sp->expand_x = (vic[0x1D] & bit) != 0;
		sp->expand_y = (vic[0x17] & bit) != 0;
		sp->behind_bg = (vic[0x1B] & bit) != 0;
	}

	{
		const bool ecm = (out->ctrl1 & 0x40) != 0;
		const bool bmm = (out->ctrl1 & 0x20) != 0;
		const bool mcm = (out->ctrl2 & 0x10) != 0;
		uint32_t mode = 0;
		if (ecm && (bmm || mcm))
		{
			mode = 5;
		}
		else if (bmm && mcm)
		{
			mode = 3;
		}
		else if (bmm)
		{
			mode = 2;
		}
		else if (ecm)
		{
			mode = 4;
		}
		else if (mcm)
		{
			mode = 1;
		}
		out->mode = mode_name(mode);
	}

	const c64_cia* const cias[2] = {&s->cia1, &s->cia2};
	for (int i = 0; i < 2; i++)
	{
		const c64_cia* c = cias[i];
		out->timer[i * 2 + 0] = (uint16_t)c->timer_a_counter;
		out->timer[i * 2 + 1] = (uint16_t)c->timer_b_counter;
		out->timer_ctrl[i * 2 + 0] = c->cra;
		out->timer_ctrl[i * 2 + 1] = c->crb;
		out->timer_running[i * 2 + 0] = c->timer_a_running;
		out->timer_running[i * 2 + 1] = c->timer_b_running;
		out->cia_icr[i] = c->icr_data;
		out->cia_mask[i] = c->icr_mask;
	}

	memcpy(out->sid, s->sid_regs, sizeof(out->sid));
	for (uint32_t i = 0; i < 3; i++)
	{
		out->sid_env[i] = c64_sid_chip_envelope_level(&s->sid, i);
	}

	/* Walking backwards through 6502 code is ambiguous, so find the furthest start within a few bytes that decodes
	   exactly onto the PC; if none does, start at the PC. */
	const int32_t before = 3;
	int32_t start = s->cpu.pc;
	for (int32_t back = 3 * before; back >= 1; --back)
	{
		const int32_t candidate = s->cpu.pc - back;
		if (candidate < 0)
		{
			continue;
		}
		int32_t address = candidate;
		int32_t count = 0;
		while (address < s->cpu.pc)
		{
			const int32_t length = c64_opcodes[c64_debug_peek(s, (uint16_t)address)].length;
			address += length > 0 ? length : 1;
			++count;
		}
		if (address == s->cpu.pc && count <= before)
		{
			start = candidate;
			break;
		}
	}

	out->disassembly_count = 0;
	out->current = 0;
	uint16_t address = (uint16_t)start;
	for (uint32_t i = 0; i < (uint32_t)C64_DISASSEMBLY_LINES; i++)
	{
		c64_disassembly_line* line = &out->disassembly[i];
		line->address = address;
		for (uint32_t b = 0; b < 3; b++)
		{
			line->bytes[b] = c64_debug_peek(s, (uint16_t)(address + b));
		}
		line->length = (uint8_t)format_instruction(address, dd_view_of(line->bytes, sizeof line->bytes),
		                                           dd_slice_of(line->text, sizeof line->text));
		if (address == s->cpu.pc)
		{
			out->current = i;
		}
		address = (uint16_t)(address + line->length);
		out->disassembly_count = i + 1;
	}
}

void c64_debug_rebuild_masks(c64_debugger* d)
{
	memset(d->bp_bits, 0, sizeof(d->bp_bits));
	d->has_breakpoints = false;
	for (uint32_t i = 0; i < d->breakpoint_count; i++)
	{
		const c64_breakpoint* bp = &d->breakpoints[i];
		if (!bp->enabled)
		{
			continue;
		}
		d->bp_bits[bp->address >> 3] |= (uint8_t)(1u << (bp->address & 7));
		d->has_breakpoints = true;
	}

	memset(d->wp_read_pages, 0, sizeof(d->wp_read_pages));
	memset(d->wp_write_pages, 0, sizeof(d->wp_write_pages));
	d->has_read_watch = false;
	d->has_write_watch = false;
	for (uint32_t i = 0; i < d->watchpoint_count; i++)
	{
		const c64_watchpoint* wp = &d->watchpoints[i];
		if (!wp->enabled)
		{
			continue;
		}
		const uint32_t first_page = wp->start >> 8;
		const uint32_t last_page = wp->end >> 8;
		if ((wp->kind & C64_WATCH_READ) != 0)
		{
			d->has_read_watch = true;
			for (uint32_t p = first_page; p <= last_page; ++p)
			{
				d->wp_read_pages[p >> 6] |= (uint64_t)1 << (p & 63);
			}
		}
		if ((wp->kind & (C64_WATCH_WRITE | C64_WATCH_CHANGE)) != 0)
		{
			d->has_write_watch = true;
			for (uint32_t p = first_page; p <= last_page; ++p)
			{
				d->wp_write_pages[p >> 6] |= (uint64_t)1 << (p & 63);
			}
		}
	}
}

void c64_debug_on_read(c64_machine_state* s, uint16_t addr, uint8_t value)
{
	c64_debugger* d = &s->dbg;
	if (d->imm_addr == (int32_t)addr)
	{
		return;
	}
	const uint32_t page = addr >> 8;
	if ((d->wp_read_pages[page >> 6] & ((uint64_t)1 << (page & 63))) == 0)
	{
		return;
	}

	for (uint32_t i = 0; i < d->watchpoint_count; i++)
	{
		c64_watchpoint* wp = &d->watchpoints[i];
		if (!wp->enabled || (wp->kind & C64_WATCH_READ) == 0)
		{
			continue;
		}
		if (addr < wp->start || addr > wp->end)
		{
			continue;
		}
		if (wp->has_match && wp->match_value != value)
		{
			continue;
		}
		++wp->hits;
		if (!d->wp_triggered)
		{
			d->wp_triggered = true;
			d->pending_event = (c64_debug_event){
				.reason = C64_STOP_WATCHPOINT,
				.id = wp->id,
				.pc = d->current_pc,
				.address = addr,
				.old_value = value,
				.new_value = value,
				.is_write = false,
				.raster = (uint16_t)s->vic.raster_line,
				.cycles = s->clock_ticks,
			};
		}
	}
}

void c64_debug_on_write(c64_machine_state* s, uint16_t addr, uint8_t old_val, uint8_t new_val)
{
	c64_debugger* d = &s->dbg;
	const uint32_t page = addr >> 8;
	if ((d->wp_write_pages[page >> 6] & ((uint64_t)1 << (page & 63))) == 0)
	{
		return;
	}

	for (uint32_t i = 0; i < d->watchpoint_count; i++)
	{
		c64_watchpoint* wp = &d->watchpoints[i];
		if (!wp->enabled)
		{
			continue;
		}
		if (addr < wp->start || addr > wp->end)
		{
			continue;
		}
		const bool match_write = (wp->kind & C64_WATCH_WRITE) != 0;
		const bool match_change = (wp->kind & C64_WATCH_CHANGE) != 0 && old_val != new_val;
		if (!match_write && !match_change)
		{
			continue;
		}
		if (wp->has_match && wp->match_value != new_val)
		{
			continue;
		}
		++wp->hits;
		if (!d->wp_triggered)
		{
			d->wp_triggered = true;
			d->pending_event = (c64_debug_event){
				.reason = C64_STOP_WATCHPOINT,
				.id = wp->id,
				.pc = d->current_pc,
				.address = addr,
				.old_value = old_val,
				.new_value = new_val,
				.is_write = true,
				.raster = (uint16_t)s->vic.raster_line,
				.cycles = s->clock_ticks,
			};
		}
	}
}

void c64_debug_record_trace(c64_machine* m, uint16_t pc)
{
	c64_machine_state* s = c64_state_of(m);
	c64_debugger* d = &s->dbg;
	const size_t cap = d->trace_size;
	if (cap == 0)
	{
		return;
	}

	const dd_slice_u8 ring = c64_block_slice(m, d->trace);
	C64_CHECK(cap <= ring.len / sizeof(c64_trace_entry) && d->trace_head < cap);
	c64_trace_entry* entries = (c64_trace_entry*)ring.p;
	c64_trace_entry* e = &entries[d->trace_head];
	e->pc = pc;
	e->bytes[0] = c64_debug_peek(s, pc);
	e->bytes[1] = c64_debug_peek(s, (uint16_t)(pc + 1));
	e->bytes[2] = c64_debug_peek(s, (uint16_t)(pc + 2));
	const int32_t len = c64_opcodes[e->bytes[0]].length;
	e->length = (uint8_t)(len > 0 ? len : 1);
	e->a = s->cpu.a;
	e->x = s->cpu.x;
	e->y = s->cpu.y;
	e->sp = s->cpu.sp;
	e->status = s->cpu.status;
	e->raster = (uint16_t)s->vic.raster_line;
	e->cycles = s->clock_ticks;

	d->trace_head = (d->trace_head + 1) % cap;
	if (d->trace_count < cap)
	{
		++d->trace_count;
	}
}

bool c64_debug_event_stopped(c64_debug_event event)
{
	return event.reason != C64_STOP_NONE;
}
