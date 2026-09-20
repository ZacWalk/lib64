/* lib64 by Zac Walker
 *
 * The agent's tools that look into the machine and change it: c64_debug's side-effect-free inspection, c64_memory's
 * writes and diffs, c64_trap's breakpoints, watchpoints and trace, and c64_snapshot's save states, each answering as
 * docs/mcp.md says.
 */

#include "app.h"

#include "libdesktop/sys/atomic.h"
#include "libdesktop/text/compare.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	DIFF_SHOWN = 256, /* the changes a diff lists, of all it counts */
	FRAMES_MAX = 128  /* the JSR frames a stack holds at most */
};

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

static const dd_string none = {NULL, 0};

static dd_string arg_text(const ui_agent_call* call, const char* name, const char* fallback)
{
	return ui_agent_arg_text(call, cstr(name), fallback != NULL ? cstr(fallback) : none);
}

static bool has(const ui_agent_call* call, const char* name)
{
	return ui_agent_arg_has(call, cstr(name));
}

static bool is(dd_string text, const char* word)
{
	const size_t n = strlen(word);
	return text.len == n && (n == 0 || memcmp(text.p, word, n) == 0);
}

static void fail(ui_agent_result* r, const char* text)
{
	ui_agent_result_fail(r, cstr(text));
}

static void copy_text(char* to, size_t cap, dd_string from)
{
	(void)snprintf(to, cap, "%.*s", (int)from.len, (const char*)from.p);
}

/* Bytes as hexadecimal pairs, a space between, into storage. */
static dd_string hex_bytes(const uint8_t* bytes, size_t count, char* storage, size_t cap)
{
	size_t n = 0;
	size_t i;
	static const char digits[] = "0123456789ABCDEF";
	for (i = 0; i < count && n + 3 < cap; ++i)
	{
		if (i > 0)
		{
			storage[n++] = ' ';
		}
		storage[n++] = digits[bytes[i] >> 4];
		storage[n++] = digits[bytes[i] & 15];
	}
	storage[n] = 0;
	return dd_string_make((const uint8_t*)storage, n);
}

/* ---- c64_debug --------------------------------------------------------------------------------------------------- */

typedef struct call_frame
{
	uint16_t call_site;
	uint16_t return_pc;
	uint16_t callee;
	uint8_t sp_offset;
	uint8_t reserved;
} call_frame;

/* What c64_debug reads with the machine held, beyond its snapshot. */
typedef struct debug_reading
{
	c64_debug_snapshot state;
	c64_debug_event last_stop;
	c64_memory_space space;
	bool want_memory;
	uint16_t memory_address;
	char memory_label[APP8_EXPR];
	uint8_t* memory;
	uint32_t length;
	c64_disassembly_line custom[64];
	uint32_t custom_count;
	bool use_custom;
	uint8_t stack[256];
	uint32_t stack_count;
	call_frame frames[FRAMES_MAX];
	uint32_t frame_count;
	c64_trace_entry* trace;
	size_t trace_count;
	uint8_t screen[1000];
	uint8_t colour[1000];
} debug_reading;

static void disassemble_at_locked(app8_state* a, uint16_t address, c64_disassembly_line* out)
{
	uint32_t b;
	size_t length;
	memset(out, 0, sizeof *out);
	out->address = address;
	for (b = 0; b < 3; ++b)
	{
		out->bytes[b] = c64_machine_peek(a->machine, (uint16_t)(address + b));
	}
	length = c64_disassemble(address, dd_view_u8_make(out->bytes, 3),
	                         dd_slice_u8_make((uint8_t*)out->text, sizeof out->text - 1));
	out->length = (uint8_t)(length >= 1 && length <= 3 ? length : 1);
}

static bool debug_read_locked(app8_state* a, const ui_agent_call* call, debug_reading* d, char* error, size_t error_cap)
{
	int64_t lines = C64_DISASSEMBLY_LINES;
	uint32_t i;
	if (!app8_arg_int(call, "disasm_lines", 1, 64, C64_DISASSEMBLY_LINES, &lines, error, error_cap))
	{
		return false;
	}
	c64_machine_capture_debug(a->machine, &d->state);
	d->last_stop = a->last_stop;
	if (has(call, "symbol"))
	{
		const dd_string symbol = arg_text(call, "symbol", NULL);
		copy_text(d->memory_label, sizeof d->memory_label, symbol);
		if (!app8_resolve(app8_syms(), symbol, &d->memory_address, error, error_cap))
		{
			return false;
		}
		d->want_memory = true;
	}
	else if (has(call, "address"))
	{
		int64_t address = 0;
		if (!app8_arg_int(call, "address", 0, 0xFFFF, 0, &address, error, error_cap))
		{
			return false;
		}
		d->memory_address = (uint16_t)address;
		d->want_memory = true;
	}
	/* A length the call leaves out stops at the end of memory; one it gives must fit. */
	if (d->want_memory && !has(call, "length") && (uint32_t)d->memory_address + d->length > 0x10000u)
	{
		d->length = 0x10000u - (uint32_t)d->memory_address;
	}
	if (d->want_memory && (uint32_t)d->memory_address + d->length > 0x10000u)
	{
		(void)snprintf(error, error_cap, "The peek runs past $FFFF: use a shorter length or a lower address.");
		return false;
	}
	if (d->want_memory && d->memory != NULL)
	{
		for (i = 0; i < d->length; ++i)
		{
			d->memory[i] = c64_machine_peek_space(a->machine, d->space, (uint16_t)(d->memory_address + i));
		}
	}
	if (has(call, "disasm_target") || lines != C64_DISASSEMBLY_LINES)
	{
		uint16_t cursor = d->state.pc;
		char expr[APP8_EXPR];
		if (has(call, "disasm_target") &&
		    !app8_arg_address(call, "disasm_target", &cursor, expr, sizeof expr, error, error_cap))
		{
			return false;
		}
		d->use_custom = true;
		for (i = 0; i < lines && i < 64; ++i)
		{
			disassemble_at_locked(a, cursor, &d->custom[i]);
			cursor = (uint16_t)(cursor + d->custom[i].length);
			d->custom_count += 1;
		}
	}
	if (ui_agent_arg_flag(call, cstr("stack"), false))
	{
		uint32_t off;
		for (off = (uint32_t)d->state.sp + 1; off <= 0xFF; ++off)
		{
			d->stack[d->stack_count++] = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, (uint16_t)(0x0100 + off));
		}
		for (i = 0; i + 1 < d->stack_count && d->frame_count < FRAMES_MAX; ++i)
		{
			const uint16_t pushed = (uint16_t)(d->stack[i] | (d->stack[i + 1] << 8));
			if (pushed >= 2 && c64_machine_peek(a->machine, (uint16_t)(pushed - 2)) == 0x20)
			{
				call_frame* f = &d->frames[d->frame_count++];
				f->sp_offset = (uint8_t)(d->state.sp + 1 + i);
				f->call_site = (uint16_t)(pushed - 2);
				f->return_pc = (uint16_t)(pushed + 1);
				f->callee = (uint16_t)(c64_machine_peek(a->machine, (uint16_t)(pushed - 1)) |
				                       (c64_machine_peek(a->machine, pushed) << 8));
			}
		}
	}
	if (ui_agent_arg_flag(call, cstr("trace"), false))
	{
		const size_t capacity = c64_machine_trace_count(a->machine);
		if (capacity != 0)
		{
			d->trace = (c64_trace_entry*)dd_arena_array(&a->scratch, capacity, sizeof(c64_trace_entry),
			                                            _Alignof(c64_trace_entry));
			if (d->trace == NULL ||
			    c64_machine_trace(a->machine, (c64_slice_trace_entry){d->trace, capacity}, &d->trace_count) != DD_OK)
			{
				d->trace_count = 0;
			}
		}
	}
	if (ui_agent_arg_flag(call, cstr("screen_dump"), false))
	{
		for (i = 0; i < 1000; ++i)
		{
			d->screen[i] = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, (uint16_t)(d->state.screen_base + i));
			d->colour[i] = c64_machine_peek_space(a->machine, C64_MEMORY_COLOR, (uint16_t)i);
		}
	}
	return true;
}

static void write_vector(txt_json_writer* j, const char* key, uint16_t vector)
{
	app8_name name;
	const dd_string sym = app8_format_symbol(app8_syms(), vector, APP8_SYMBOL_REACH, &name);
	app8_json_key(j, key);
	txt_json_writer_object(j);
	app8_json_int(j, "address", vector);
	app8_json_hex(j, "hex", vector);
	if (sym.len != 0)
	{
		app8_json_string(j, "symbol", sym);
	}
	txt_json_writer_end_object(j);
}

static void debug_cpu(txt_json_writer* j, const c64_debug_snapshot* s)
{
	app8_name name;
	char flags[9];
	const dd_string sym = app8_format_symbol(app8_syms(), s->pc, APP8_SYMBOL_REACH, &name);
	app8_flags_text(s->status, flags);
	app8_json_key(j, "cpu");
	txt_json_writer_object(j);
	app8_json_int(j, "pc", s->pc);
	app8_json_hex(j, "pc_hex", s->pc);
	app8_json_int(j, "a", s->a);
	app8_json_int(j, "x", s->x);
	app8_json_int(j, "y", s->y);
	app8_json_int(j, "sp", s->sp);
	app8_json_int(j, "status", s->status);
	app8_json_text(j, "flags", flags);
	app8_json_int(j, "cycles", s->cycles);
	app8_json_int(j, "instructions", s->instructions);
	app8_json_bool(j, "irq_pending", s->irq_pending);
	app8_json_bool(j, "nmi_pending", s->nmi_pending);
	app8_json_bool(j, "halted", s->halted);
	if (sym.len != 0)
	{
		app8_json_string(j, "symbol", sym);
	}
	app8_json_where(j, s->pc, true);
	txt_json_writer_end_object(j);
	app8_json_key(j, "banking");
	txt_json_writer_object(j);
	app8_json_int(j, "port", s->port);
	app8_json_bool(j, "basic", s->basic_on);
	app8_json_bool(j, "kernal", s->kernal_on);
	app8_json_bool(j, "io", s->io_on);
	app8_json_bool(j, "char", s->char_on);
	app8_json_bool(j, "cartridge", s->cart_inserted);
	txt_json_writer_end_object(j);
	app8_json_key(j, "vectors");
	txt_json_writer_object(j);
	write_vector(j, "irq", s->irq_vector);
	write_vector(j, "nmi", s->nmi_vector);
	write_vector(j, "hw_irq", s->hw_irq_vector);
	write_vector(j, "hw_nmi", s->hw_nmi_vector);
	txt_json_writer_end_object(j);
}

static void debug_vic(txt_json_writer* j, const c64_debug_snapshot* s)
{
	uint32_t i;
	app8_json_key(j, "vic");
	txt_json_writer_object(j);
	app8_json_string(j, "mode", s->mode);
	app8_json_int(j, "raster", s->raster);
	app8_json_int(j, "raster_compare", s->raster_compare);
	app8_json_int(j, "ctrl1", s->ctrl1);
	app8_json_int(j, "ctrl2", s->ctrl2);
	app8_json_int(j, "mem_ptr", s->mem_ptr);
	app8_json_int(j, "xscroll", s->ctrl2 & 0x07);
	app8_json_int(j, "yscroll", s->ctrl1 & 0x07);
	app8_json_int(j, "border", s->border);
	app8_json_int(j, "background", s->background);
	app8_json_int(j, "vic_bank", s->vic_bank);
	app8_json_int(j, "screen_base", s->screen_base);
	app8_json_int(j, "char_base", s->char_base);
	app8_json_int(j, "bitmap_base", s->bitmap_base);
	app8_json_int(j, "sprite_enable", s->sprite_enable);
	app8_json_int(j, "sprite_sprite_hit", s->sprite_sprite_hit);
	app8_json_int(j, "sprite_bg_hit", s->sprite_bg_hit);
	app8_json_int(j, "vic_irq_enable", s->vic_irq_enable);
	app8_json_int(j, "vic_irq_status", s->vic_irq_status);
	app8_json_key(j, "bg_colors");
	txt_json_writer_array(j);
	for (i = 0; i < 3; ++i)
	{
		txt_json_writer_integer(j, s->bg_colors[i]);
	}
	txt_json_writer_end_array(j);
	app8_json_key(j, "sprite_mc");
	txt_json_writer_array(j);
	txt_json_writer_integer(j, s->sprite_mc[0]);
	txt_json_writer_integer(j, s->sprite_mc[1]);
	txt_json_writer_end_array(j);
	app8_json_key(j, "sprites");
	txt_json_writer_array(j);
	for (i = 0; i < 8; ++i)
	{
		const c64_sprite_snapshot* sp = &s->sprites[i];
		txt_json_writer_object(j);
		app8_json_int(j, "index", i);
		app8_json_bool(j, "enabled", sp->enabled);
		app8_json_int(j, "x", sp->x);
		app8_json_int(j, "y", sp->y);
		app8_json_int(j, "pointer", sp->pointer);
		app8_json_int(j, "data_address", (uint16_t)(s->vic_bank + sp->pointer * 64));
		app8_json_int(j, "color", sp->color);
		app8_json_bool(j, "multicolor", sp->multicolor);
		app8_json_bool(j, "expand_x", sp->expand_x);
		app8_json_bool(j, "expand_y", sp->expand_y);
		app8_json_bool(j, "behind_bg", sp->behind_bg);
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
	app8_json_key(j, "cia");
	txt_json_writer_object(j);
	for (i = 0; i < 2; ++i)
	{
		app8_json_key(j, i == 0 ? "cia1" : "cia2");
		txt_json_writer_object(j);
		app8_json_int(j, "timer_a", s->timer[i * 2]);
		app8_json_bool(j, "timer_a_running", s->timer_running[i * 2]);
		app8_json_int(j, "timer_b", s->timer[i * 2 + 1]);
		app8_json_bool(j, "timer_b_running", s->timer_running[i * 2 + 1]);
		app8_json_int(j, "icr", s->cia_icr[i]);
		app8_json_int(j, "mask", s->cia_mask[i]);
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_object(j);
}

static void debug_disassembly(ui_agent_result* r, txt_json_writer* j, const debug_reading* d)
{
	const app8_symbols* syms = app8_syms();
	const uint32_t count = d->use_custom ? d->custom_count : d->state.disassembly_count;
	const uint32_t cap = d->use_custom ? (uint32_t)(sizeof d->custom / sizeof d->custom[0])
	                                   : (uint32_t)C64_DISASSEMBLY_LINES;
	char line[400];
	uint32_t i;
	app8_json_key(j, "disassembly");
	txt_json_writer_array(j);
	for (i = 0; i < count && i < cap; ++i)
	{
		const c64_disassembly_line* l = d->use_custom ? &d->custom[i] : &d->state.disassembly[i];
		const bool current = l->address == d->state.pc;
		const dd_string label = app8_exact_symbol(syms, l->address);
		app8_name name;
		app8_where where;
		const dd_string op = app8_operand_symbol(syms, l->text, &name);
		const bool located = app8_locate(syms, l->address, &where);
		char raw[12];
		int n;
		(void)hex_bytes(l->bytes, l->length <= 3 ? l->length : 3, raw, sizeof raw);
		txt_json_writer_object(j);
		app8_json_int(j, "address", l->address);
		app8_json_hex(j, "hex", l->address);
		app8_json_text(j, "bytes", raw);
		app8_json_text(j, "text", l->text);
		app8_json_bool(j, "current", current);
		if (label.len != 0)
		{
			app8_json_string(j, "label", label);
		}
		if (op.len != 0)
		{
			app8_json_string(j, "operand_symbol", op);
		}
		app8_json_where(j, l->address, true);
		txt_json_writer_end_object(j);
		n = snprintf(line, sizeof line, "\n%s%04X  %-8s  %-14s", current ? ">" : " ", l->address, raw, l->text);
		if (label.len != 0 && n > 0 && (size_t)n < sizeof line)
		{
			n += snprintf(line + n, sizeof line - (size_t)n, "  [%.*s:]", (int)label.len, (const char*)label.p);
		}
		if (op.len != 0 && n > 0 && (size_t)n < sizeof line)
		{
			n += snprintf(line + n, sizeof line - (size_t)n, "  ; %.*s", (int)op.len, (const char*)op.p);
		}
		if (located && n > 0 && (size_t)n < sizeof line)
		{
			(void)snprintf(line + n, sizeof line - (size_t)n, "  (%.*s:%" PRId32 ")", (int)where.file.len,
			               (const char*)where.file.p, where.line);
		}
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
}

static void debug_memory(app8_state* a, ui_agent_result* r, txt_json_writer* j, const debug_reading* d)
{
	const size_t cap = (size_t)d->length * 3 + 1;
	char* hex = (char*)dd_arena_alloc(&a->scratch, cap, 1);
	char* ascii = (char*)dd_arena_alloc(&a->scratch, (size_t)d->length + 1, 1);
	char line[160];
	dd_string hex_text = none;
	uint32_t i;
	if (hex == NULL || ascii == NULL || d->memory == NULL)
	{
		return;
	}
	hex_text = hex_bytes(d->memory, d->length, hex, cap);
	for (i = 0; i < d->length; ++i)
	{
		ascii[i] = d->memory[i] >= 32 && d->memory[i] < 127 ? (char)d->memory[i] : '.';
	}
	ascii[d->length] = 0;
	app8_json_key(j, "memory");
	txt_json_writer_object(j);
	app8_json_text(j, "space", app8_space_name(d->space));
	app8_json_int(j, "address", d->memory_address);
	app8_json_hex(j, "hex_address", d->memory_address);
	app8_json_int(j, "length", d->length);
	app8_json_string(j, "hex", hex_text);
	app8_json_string(j, "ascii", dd_string_make((const uint8_t*)ascii, d->length));
	if (d->memory_label[0] != 0)
	{
		app8_json_text(j, "symbol", d->memory_label);
	}
	txt_json_writer_end_object(j);
	(void)snprintf(line, sizeof line, "\nMemory [%s] $%04X (%" PRIu32 " bytes): ", app8_space_name(d->space),
	               d->memory_address, d->length);
	app8_say(r, line);
	ui_agent_result_say(r, hex_text);
}

static void debug_stack(ui_agent_result* r, txt_json_writer* j, const debug_reading* d)
{
	const app8_symbols* syms = app8_syms();
	char hex[256 * 3 + 1];
	char line[160];
	const dd_string hex_text = hex_bytes(d->stack, d->stack_count, hex, sizeof hex);
	uint32_t i;
	app8_json_key(j, "stack");
	txt_json_writer_object(j);
	app8_json_int(j, "sp", d->state.sp);
	app8_json_int(j, "used", d->stack_count);
	app8_json_string(j, "hex", hex_text);
	app8_json_key(j, "frames");
	txt_json_writer_array(j);
	for (i = 0; i < d->frame_count; ++i)
	{
		const call_frame* f = &d->frames[i];
		app8_name site_name;
		app8_name callee_name;
		const dd_string site = app8_format_symbol(syms, f->call_site, APP8_SYMBOL_REACH, &site_name);
		const dd_string callee = app8_format_symbol(syms, f->callee, APP8_SYMBOL_REACH, &callee_name);
		txt_json_writer_object(j);
		app8_json_int(j, "stack_offset", f->sp_offset);
		app8_json_int(j, "call_site", f->call_site);
		app8_json_int(j, "return_pc", f->return_pc);
		app8_json_int(j, "callee", f->callee);
		if (site.len != 0)
		{
			app8_json_string(j, "call_site_symbol", site);
		}
		if (callee.len != 0)
		{
			app8_json_string(j, "callee_symbol", callee);
		}
		app8_json_where(j, f->call_site, false);
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
	(void)snprintf(line, sizeof line,
	               "\nStack (%" PRIu32 " bytes used, %" PRIu32 " candidate JSR frames): ", d->stack_count,
	               d->frame_count);
	app8_say(r, line);
	ui_agent_result_say(r, hex_text);
}

static void debug_trace(ui_agent_result* r, txt_json_writer* j, const debug_reading* d, size_t limit)
{
	const app8_symbols* syms = app8_syms();
	const size_t from = d->trace_count > limit ? d->trace_count - limit : 0;
	char line[240];
	size_t i;
	app8_json_key(j, "trace");
	txt_json_writer_array(j);
	(void)snprintf(line, sizeof line, "\nTrace (%zu of %zu entries):", d->trace_count - from, d->trace_count);
	app8_say(r, line);
	for (i = from; i < d->trace_count; ++i)
	{
		const c64_trace_entry* t = &d->trace[i];
		char dis[24];
		app8_name name;
		dd_string sym;
		memset(dis, 0, sizeof dis);
		(void)c64_disassemble(t->pc, dd_view_u8_make(t->bytes, 3), dd_slice_u8_make((uint8_t*)dis, sizeof dis - 1));
		sym = app8_format_symbol(syms, t->pc, APP8_SYMBOL_REACH, &name);
		txt_json_writer_object(j);
		app8_json_int(j, "pc", t->pc);
		app8_json_hex(j, "pc_hex", t->pc);
		app8_json_text(j, "text", dis);
		app8_json_int(j, "a", t->a);
		app8_json_int(j, "x", t->x);
		app8_json_int(j, "y", t->y);
		app8_json_int(j, "sp", t->sp);
		app8_json_int(j, "status", t->status);
		app8_json_int(j, "raster", t->raster);
		app8_json_int(j, "cycles", t->cycles);
		if (sym.len != 0)
		{
			app8_json_string(j, "symbol", sym);
		}
		app8_json_where(j, t->pc, false);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  $%04X %-14s A=%02X X=%02X Y=%02X SP=%02X r=%3u%s%.*s", t->pc, dis, t->a,
		               t->x, t->y, t->sp, (uint32_t)t->raster, sym.len != 0 ? " ; " : "", (int)sym.len,
		               (const char*)sym.p);
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
}

static void debug_screen_dump(txt_json_writer* j, const debug_reading* d)
{
	static const char digits[] = "0123456789ABCDEF";
	char row[81];
	uint32_t y;
	uint32_t x;
	app8_json_key(j, "screen_dump");
	txt_json_writer_object(j);
	app8_json_int(j, "screen_base", d->state.screen_base);
	app8_json_key(j, "codes");
	txt_json_writer_array(j);
	for (y = 0; y < 25; ++y)
	{
		for (x = 0; x < 40; ++x)
		{
			const uint8_t code = d->screen[y * 40 + x];
			row[x * 2] = digits[code >> 4];
			row[x * 2 + 1] = digits[code & 15];
		}
		txt_json_writer_text(j, dd_string_make((const uint8_t*)row, 80));
	}
	txt_json_writer_end_array(j);
	app8_json_key(j, "colors");
	txt_json_writer_array(j);
	for (y = 0; y < 25; ++y)
	{
		for (x = 0; x < 40; ++x)
		{
			row[x] = digits[d->colour[y * 40 + x] & 15];
		}
		txt_json_writer_text(j, dd_string_make((const uint8_t*)row, 40));
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
}

void app8_tool_debug(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	debug_reading* d = (debug_reading*)dd_arena_alloc(&a->scratch, sizeof(debug_reading), _Alignof(debug_reading));
	int64_t length = 64;
	int64_t trace_limit = 32;
	char error[APP8_ERROR];
	char line[400];
	char flags[9];
	char sym_part[112];
	app8_name name;
	dd_string pc_sym;
	txt_json_writer* j;
	bool ok;
	(void)ctx;
	if (d == NULL)
	{
		fail(r, "Out of memory.");
		return;
	}
	memset(d, 0, sizeof *d);
	if (!app8_parse_space(arg_text(call, "space", "cpu"), &d->space))
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, "Unknown memory space.");
		return;
	}
	if (!app8_arg_int(call, "length", 1, 4096, 64, &length, error, sizeof error) ||
	    !app8_arg_int(call, "trace_limit", 1, 256, 32, &trace_limit, error, sizeof error))
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, error);
		return;
	}
	d->length = (uint32_t)length;
	d->memory = (uint8_t*)dd_arena_alloc(&a->scratch, d->length, 1);
	sys_mutex_lock_exclusive(&a->machine_lock);
	ok = debug_read_locked(a, call, d, error, sizeof error);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (!ok)
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, error);
		return;
	}

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	debug_cpu(j, &d->state);
	debug_vic(j, &d->state);
	pc_sym = app8_format_symbol(app8_syms(), d->state.pc, APP8_SYMBOL_REACH, &name);
	app8_flags_text(d->state.status, flags);
	sym_part[0] = 0;
	if (pc_sym.len != 0)
	{
		(void)snprintf(sym_part, sizeof sym_part, " (%.*s)", (int)pc_sym.len, (const char*)pc_sym.p);
	}
	(void)snprintf(line, sizeof line,
	               "PC $%04X%s  A $%02X X $%02X Y $%02X SP $%02X SR $%02X (%s)  VIC %.*s raster %u/%u  SPR $%02X%s",
	               d->state.pc, sym_part, d->state.a, d->state.x, d->state.y, d->state.sp, d->state.status, flags,
	               (int)d->state.mode.len, (const char*)d->state.mode.p, (uint32_t)d->state.raster,
	               (uint32_t)d->state.raster_compare, d->state.sprite_enable, d->state.halted ? "  [HALTED/JAM]" : "");
	app8_say(r, line);
	if (c64_debug_event_stopped(d->last_stop))
	{
		app8_json_key(j, "last_stop");
		app8_write_stop(j, &d->last_stop, line, sizeof line);
		app8_say(r, "\n");
		app8_say(r, line);
	}
	debug_disassembly(r, j, d);
	if (d->want_memory)
	{
		debug_memory(a, r, j, d);
	}
	if (ui_agent_arg_flag(call, cstr("stack"), false))
	{
		debug_stack(r, j, d);
	}
	if (ui_agent_arg_flag(call, cstr("trace"), false))
	{
		debug_trace(r, j, d, (size_t)trace_limit);
	}
	if (ui_agent_arg_flag(call, cstr("screen_dump"), false))
	{
		debug_screen_dump(j, d);
	}
	txt_json_writer_end_object(j);
	dd_arena_restore(&a->scratch, mark);
}

/* ---- c64_memory -------------------------------------------------------------------------------------------------- */

typedef struct byte_change
{
	uint16_t address;
	uint8_t old_value;
	uint8_t new_value;
} byte_change;

/* The memory snapshot named name, or null. */
static int32_t memory_snapshot_named(const app8_state* a, const char* name)
{
	int32_t i;
	for (i = 0; i < APP8_SNAPSHOTS; ++i)
	{
		if (a->memory_snapshots[i].bytes.p != NULL && strcmp(a->memory_snapshots[i].name, name) == 0)
		{
			return i;
		}
	}
	return -1;
}

/* Walks the writes c64_memory was given. With apply false, it checks every write before any changes: the target, the space,
   each byte a whole number from 0 to 255, and no byte past $FFFF. With apply true it pokes them, which the checks have proved
   cannot fail. A bad write leaves the machine as it was. */
static bool memory_writes_walk(app8_state* a, const ui_agent_call* call, bool apply, uint32_t* written, char* error,
                               size_t error_cap)
{
	const txt_json* doc;
	txt_json_node root;
	size_t i;
	bool ok;
	if (!app8_arg_array(call, "writes", &doc, error, error_cap))
	{
		return false;
	}
	if (doc == NULL)
	{
		return true;
	}
	root = txt_json_root(doc);
	ok = true;
	for (i = 0; i < txt_json_element_count(doc, root) && ok; ++i)
	{
		const txt_json_node w = txt_json_element(doc, root, i);
		const txt_json_node space_node = txt_json_find(doc, w, cstr("space"));
		const txt_json_node bytes = txt_json_find(doc, w, cstr("bytes"));
		c64_memory_space space = C64_MEMORY_RAM;
		char expr[APP8_EXPR];
		uint16_t address = 0;
		size_t count;
		size_t b;
		if (txt_json_kind_of(doc, w) != TXT_JSON_OBJECT)
		{
			(void)snprintf(error, error_cap, "Each write is an object with a target and its bytes.");
			ok = false;
			break;
		}
		ok = app8_node_address(doc, txt_json_find(doc, w, cstr("target")), &address, expr, sizeof expr, error,
		                       error_cap);
		if (ok && space_node != TXT_JSON_NONE &&
		    (txt_json_kind_of(doc, space_node) != TXT_JSON_STRING ||
		     !app8_parse_space(txt_json_string(doc, space_node), &space)))
		{
			(void)snprintf(error, error_cap, "Unknown memory space.");
			ok = false;
		}
		if (ok && (bytes == TXT_JSON_NONE || txt_json_kind_of(doc, bytes) != TXT_JSON_ARRAY ||
		           txt_json_element_count(doc, bytes) == 0))
		{
			(void)snprintf(error, error_cap, "A write's bytes are a JSON array of at least one byte.");
			ok = false;
		}
		if (!ok)
		{
			break;
		}
		count = txt_json_element_count(doc, bytes);
		if ((size_t)address + count > 0x10000u)
		{
			(void)snprintf(error, error_cap, "A write runs past $FFFF: its target and bytes must lie in $0000-$FFFF.");
			ok = false;
			break;
		}
		for (b = 0; b < count && ok; ++b)
		{
			uint8_t value = 0;
			ok = app8_node_byte(doc, txt_json_element(doc, bytes, b), "Each byte", &value, error, error_cap);
			if (ok && apply)
			{
				c64_machine_poke(a->machine, space, (uint16_t)(address + b), value);
			}
		}
		if (ok && apply)
		{
			*written += (uint32_t)count;
		}
	}
	app8_tree_free(doc);
	return ok;
}

/* The register edits c64_memory was given, read into *regs without changing the machine: a field that is not a whole number
   from 0 to 255 or a PC that is not an address, and a registers argument that is not an object, are refused. */
static bool memory_registers_read(const app8_state* a, const ui_agent_call* call, c64_cpu_registers* regs,
                                  bool* updated, char* error, size_t error_cap)
{
	static const char* const names[] = {"a", "x", "y", "sp", "status"};
	uint8_t* const fields[] = {&regs->a, &regs->x, &regs->y, &regs->sp, &regs->status};
	const txt_json* doc;
	txt_json_node root;
	txt_json_node pc;
	bool ok = true;
	size_t k;
	*regs = c64_machine_registers(a->machine);
	*updated = false;
	if (!has(call, "registers"))
	{
		return true;
	}
	doc = app8_arg_tree(call, "registers");
	if (doc == NULL || txt_json_kind_of(doc, txt_json_root(doc)) != TXT_JSON_OBJECT)
	{
		app8_tree_free(doc);
		(void)snprintf(error, error_cap, "registers must be a JSON object.");
		return false;
	}
	root = txt_json_root(doc);
	pc = txt_json_find(doc, root, cstr("pc"));
	if (pc != TXT_JSON_NONE)
	{
		char expr[APP8_EXPR];
		ok = app8_node_address(doc, pc, &regs->pc, expr, sizeof expr, error, error_cap);
	}
	for (k = 0; k < sizeof names / sizeof names[0] && ok; ++k)
	{
		const txt_json_node v = txt_json_find(doc, root, cstr(names[k]));
		if (v != TXT_JSON_NONE)
		{
			ok = app8_node_byte(doc, v, names[k], fields[k], error, error_cap);
		}
	}
	*updated = ok;
	app8_tree_free(doc);
	return ok;
}

/* A memory snapshot's new bytes, allocated before the machine is changed, for the slot the name replaces or else the first
   free slot. */
typedef struct memory_snapshot_plan
{
	int32_t slot;
	app8_bytes bytes;
} memory_snapshot_plan;

/* Plans a snapshot of length bytes under name. False, with why in error, when there is no slot or no memory for it; nothing
   is changed either way. */
static bool memory_snapshot_plan_make(app8_state* a, const char* name, uint32_t length, memory_snapshot_plan* plan,
                                      char* error, size_t error_cap)
{
	uint32_t i;
	plan->slot = memory_snapshot_named(a, name);
	if (plan->slot < 0)
	{
		for (i = 0; i < APP8_SNAPSHOTS && plan->slot < 0; ++i)
		{
			if (a->memory_snapshots[i].bytes.p == NULL)
			{
				plan->slot = (int32_t)i;
			}
		}
	}
	if (plan->slot < 0)
	{
		(void)snprintf(error, error_cap, "Every memory snapshot slot is in use: clear one first.");
		return false;
	}
	plan->bytes.p = (uint8_t*)dd_alloc(a->alloc, length);
	plan->bytes.len = length;
	if (plan->bytes.p == NULL)
	{
		(void)snprintf(error, error_cap, "Out of memory.");
		return false;
	}
	return true;
}

/* Fills a planned snapshot from the machine, then installs it, freeing only then the bytes its slot held. Under machine_lock. */
static void memory_snapshot_install_locked(app8_state* a, memory_snapshot_plan* plan, const char* name,
                                           c64_memory_space space, uint16_t start)
{
	uint32_t i;
	for (i = 0; i < plan->bytes.len; ++i)
	{
		plan->bytes.p[i] = c64_machine_peek_space(a->machine, space, (uint16_t)(start + i));
	}
	app8_free_bytes(&a->memory_snapshots[plan->slot].bytes);
	a->memory_snapshots[plan->slot].bytes = plan->bytes;
	(void)snprintf(a->memory_snapshots[plan->slot].name, sizeof a->memory_snapshots[plan->slot].name, "%s", name);
	a->memory_snapshots[plan->slot].space = (uint32_t)space;
	a->memory_snapshots[plan->slot].start = start;
}

void app8_tool_memory(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_string action = arg_text(call, "diff_action", NULL);
	char name[APP8_NAME];
	char error[APP8_ERROR];
	char line[400];
	char flags[9];
	c64_cpu_registers regs;
	memory_snapshot_plan plan;
	byte_change changes[DIFF_SHOWN];
	uint32_t change_count = 0;
	uint32_t total_changes = 0;
	uint32_t written = 0;
	uint32_t snap_length = 0;
	uint16_t snap_start = 0;
	c64_memory_space snap_space = C64_MEMORY_RAM;
	int32_t diff_slot = -1;
	bool updated = false;
	bool ok;
	bool said = false;
	txt_json_writer* j;
	uint32_t i;
	(void)ctx;
	if (!app8_copy_text(name, sizeof name, arg_text(call, "diff_name", "default"), "diff_name", error, sizeof error))
	{
		fail(r, error);
		return;
	}
	memset(&regs, 0, sizeof regs);
	memset(&plan, 0, sizeof plan);
	error[0] = 0;
	/* What the call asks is checked before anything changes: a snapshot's length, space and range here, and the writes and
	   registers under the lock. */
	ok = true;
	if (is(action, "snapshot"))
	{
		char expr[APP8_EXPR];
		int64_t length = 256;
		if (!app8_arg_int(call, "diff_length", 1, 65536, 256, &length, error, sizeof error))
		{
			ok = false;
		}
		else if (!app8_parse_space(arg_text(call, "diff_space", "ram"), &snap_space))
		{
			(void)snprintf(error, sizeof error, "Unknown diff_space.");
			ok = false;
		}
		else if (has(call, "diff_target") &&
		         !app8_arg_address(call, "diff_target", &snap_start, expr, sizeof expr, error, sizeof error))
		{
			ok = false;
		}
		else if (!has(call, "diff_length") && (uint32_t)snap_start + (uint32_t)length > 0x10000u)
		{
			length = (int64_t)(0x10000u - (uint32_t)snap_start);
		}
		else if ((uint32_t)snap_start + (uint32_t)length > 0x10000u)
		{
			(void)snprintf(error, sizeof error,
			               "The snapshot runs past $FFFF: its start and length must lie in $0000-$FFFF.");
			ok = false;
		}
		snap_length = (uint32_t)length;
	}
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (ok)
	{
		ok = memory_writes_walk(a, call, false, &written, error, sizeof error) &&
		     memory_registers_read(a, call, &regs, &updated, error, sizeof error);
	}
	if (ok && is(action, "snapshot"))
	{
		ok = memory_snapshot_plan_make(a, name, snap_length, &plan, error, sizeof error);
	}
	else if (ok && is(action, "diff"))
	{
		diff_slot = memory_snapshot_named(a, name);
		if (diff_slot < 0)
		{
			(void)snprintf(error, sizeof error, "No memory snapshot named '%s'.", name);
			ok = false;
		}
	}
	if (ok)
	{
		/* The writes and registers were checked just above, so applying them cannot fail. */
		written = 0;
		(void)memory_writes_walk(a, call, true, &written, error, sizeof error);
		if (updated)
		{
			c64_machine_set_registers(a->machine, regs);
		}
	}
	if (ok && is(action, "snapshot"))
	{
		memory_snapshot_install_locked(a, &plan, name, snap_space, snap_start);
	}
	else if (ok && is(action, "diff"))
	{
		if (diff_slot >= 0)
		{
			snap_space = (c64_memory_space)a->memory_snapshots[diff_slot].space;
			snap_start = a->memory_snapshots[diff_slot].start;
			snap_length = (uint32_t)a->memory_snapshots[diff_slot].bytes.len;
			for (i = 0; i < snap_length; ++i)
			{
				const uint16_t address = (uint16_t)(snap_start + i);
				const uint8_t now = c64_machine_peek_space(a->machine, snap_space, address);
				const uint8_t then = a->memory_snapshots[diff_slot].bytes.p[i];
				if (now != then)
				{
					total_changes += 1;
					if (change_count < DIFF_SHOWN)
					{
						changes[change_count].address = address;
						changes[change_count].old_value = then;
						changes[change_count].new_value = now;
						change_count += 1;
					}
				}
			}
		}
	}
	else if (ok && is(action, "clear"))
	{
		const int32_t slot = memory_snapshot_named(a, name);
		if (slot >= 0)
		{
			app8_free_bytes(&a->memory_snapshots[slot].bytes);
			a->memory_snapshots[slot].name[0] = 0;
		}
	}
	if (written > 0 || updated)
	{
		app8_capture_frame_locked();
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (written > 0 || updated)
	{
		app8_present_frame();
		app8_redraw_panel();
	}
	if (!ok)
	{
		fail(r, error);
		return;
	}

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_int(j, "bytes_written", written);
	app8_json_bool(j, "registers_updated", updated);
	app8_flags_text(regs.status, flags);
	app8_json_key(j, "registers");
	txt_json_writer_object(j);
	app8_json_int(j, "pc", regs.pc);
	app8_json_int(j, "a", regs.a);
	app8_json_int(j, "x", regs.x);
	app8_json_int(j, "y", regs.y);
	app8_json_int(j, "sp", regs.sp);
	app8_json_int(j, "status", regs.status);
	app8_json_text(j, "flags", flags);
	txt_json_writer_end_object(j);
	if (written > 0)
	{
		(void)snprintf(line, sizeof line, "Wrote %" PRIu32 " byte(s). ", written);
		app8_say(r, line);
		said = true;
	}
	if (updated)
	{
		(void)snprintf(line, sizeof line, "Regs: PC $%04X A $%02X X $%02X Y $%02X SP $%02X %s. ", regs.pc, regs.a,
		               regs.x, regs.y, regs.sp, flags);
		app8_say(r, line);
		said = true;
	}
	if (is(action, "snapshot"))
	{
		app8_json_text(j, "diff_action", "snapshot");
		app8_json_text(j, "diff_name", name);
		app8_json_text(j, "space", app8_space_name(snap_space));
		app8_json_int(j, "start", snap_start);
		app8_json_int(j, "length", snap_length);
		(void)snprintf(line, sizeof line, "Saved memory snapshot '%s' (%" PRIu32 " bytes at $%04X [%s]).", name,
		               snap_length, snap_start, app8_space_name(snap_space));
		app8_say(r, line);
		said = true;
	}
	else if (is(action, "diff"))
	{
		app8_json_text(j, "diff_action", "diff");
		app8_json_text(j, "diff_name", name);
		app8_json_int(j, "changed_count", total_changes);
		app8_json_key(j, "changes");
		txt_json_writer_array(j);
		(void)snprintf(line, sizeof line, "Diff '%s' (%" PRIu32 " byte(s) changed):", name, total_changes);
		app8_say(r, line);
		said = true;
		for (i = 0; i < change_count; ++i)
		{
			const byte_change* c = &changes[i];
			app8_name sym_name;
			const dd_string sym = app8_format_symbol(app8_syms(), c->address, 0x20, &sym_name);
			char sym_part[112];
			txt_json_writer_object(j);
			app8_json_int(j, "address", c->address);
			app8_json_hex(j, "hex", c->address);
			app8_json_int(j, "old", c->old_value);
			app8_json_int(j, "new", c->new_value);
			if (sym.len != 0)
			{
				app8_json_string(j, "symbol", sym);
			}
			txt_json_writer_end_object(j);
			sym_part[0] = 0;
			if (sym.len != 0)
			{
				(void)snprintf(sym_part, sizeof sym_part, " (%.*s)", (int)sym.len, (const char*)sym.p);
			}
			(void)snprintf(line, sizeof line, "\n  $%04X%s: $%02X -> $%02X", c->address, sym_part, c->old_value,
			               c->new_value);
			app8_say(r, line);
		}
		txt_json_writer_end_array(j);
	}
	else if (is(action, "clear"))
	{
		app8_json_text(j, "diff_action", "clear");
		app8_json_text(j, "diff_name", name);
		(void)snprintf(line, sizeof line, "Cleared memory snapshot '%s'.", name);
		app8_say(r, line);
		said = true;
	}
	if (!said)
	{
		app8_say(r, "No memory changes requested.");
	}
	txt_json_writer_end_object(j);
}

/* ---- c64_trap ---------------------------------------------------------------------------------------------------- */

static uint8_t watch_kind_of(dd_string text)
{
	if (is(text, "read"))
	{
		return C64_WATCH_READ;
	}
	if (is(text, "change"))
	{
		return C64_WATCH_CHANGE;
	}
	if (is(text, "rw"))
	{
		return C64_WATCH_READ | C64_WATCH_WRITE;
	}
	if (is(text, "read_change"))
	{
		return C64_WATCH_READ | C64_WATCH_CHANGE;
	}
	return C64_WATCH_WRITE;
}

static void forget_symbolic(app8_state* a, uint32_t id)
{
	uint32_t i = 0;
	while (i < a->bp_count)
	{
		if (a->bps[i].id == id)
		{
			a->bps[i] = a->bps[--a->bp_count];
		}
		else
		{
			i += 1;
		}
	}
	i = 0;
	while (i < a->wp_count)
	{
		if (a->wps[i].id == id)
		{
			a->wps[i] = a->wps[--a->wp_count];
		}
		else
		{
			i += 1;
		}
	}
}

static bool trap_add_breakpoint_locked(app8_state* a, const ui_agent_call* call, uint32_t* id, char* note,
                                       size_t note_cap, char* error, size_t error_cap)
{
	char expr[APP8_EXPR];
	uint16_t address = 0;
	const bool temporary = ui_agent_arg_flag(call, cstr("temporary"), false);
	int64_t ignore = 0;
	if (!app8_arg_address(call, "target", &address, expr, sizeof expr, error, error_cap))
	{
		return false;
	}
	if (!app8_arg_int(call, "ignore_count", 0, 1000000, 0, &ignore, error, error_cap))
	{
		return false;
	}
	*id = app8_add_breakpoint_locked(address, temporary, (uint32_t)ignore);
	if (*id == 0)
	{
		(void)snprintf(error, error_cap, "The machine has no room for another breakpoint.");
		return false;
	}
	if (a->bp_count < C64_MAX_BREAKPOINTS)
	{
		app8_symbolic_bp* b = &a->bps[a->bp_count++];
		memset(b, 0, sizeof *b);
		b->id = *id;
		b->ignore_count = (uint32_t)ignore;
		b->temporary = temporary;
		(void)snprintf(b->expr, sizeof b->expr, "%s", expr);
	}
	(void)snprintf(note, note_cap, "Added breakpoint #%" PRIu32 " at $%04X (%s)", *id, address, expr);
	return true;
}

static bool trap_add_watchpoint_locked(app8_state* a, const ui_agent_call* call, uint32_t* id, char* note,
                                       size_t note_cap, char* error, size_t error_cap)
{
	char start_expr[APP8_EXPR];
	char end_expr[APP8_EXPR];
	char kind_text[24];
	uint16_t start = 0;
	uint16_t end = 0;
	int64_t length = 1;
	int64_t match_value = 0;
	const uint8_t kind = watch_kind_of(arg_text(call, "kind", "write"));
	const bool has_match = has(call, "value");
	uint8_t match;
	end_expr[0] = 0;
	if (!app8_arg_int(call, "length", 1, 65536, 1, &length, error, error_cap) ||
	    !app8_arg_int(call, "value", 0, 255, 0, &match_value, error, error_cap))
	{
		return false;
	}
	match = (uint8_t)match_value;
	if (!app8_arg_address(call, "target", &start, start_expr, sizeof start_expr, error, error_cap))
	{
		return false;
	}
	if (has(call, "end"))
	{
		if (!app8_arg_address(call, "end", &end, end_expr, sizeof end_expr, error, error_cap))
		{
			return false;
		}
	}
	else
	{
		const uint32_t last = (uint32_t)start + (uint32_t)length - 1u;
		if (last > 0xFFFFu)
		{
			(void)snprintf(error, error_cap, "The watchpoint runs past $FFFF: use a shorter length or an end address.");
			return false;
		}
		end = (uint16_t)last;
	}
	*id = app8_add_watchpoint_locked(start, end, kind, has_match, match);
	if (*id == 0)
	{
		(void)snprintf(error, error_cap, "The machine has no room for another watchpoint.");
		return false;
	}
	if (a->wp_count < C64_MAX_WATCHPOINTS)
	{
		app8_symbolic_wp* w = &a->wps[a->wp_count++];
		memset(w, 0, sizeof *w);
		w->id = *id;
		w->length = has(call, "end") ? 0 : (uint32_t)length;
		w->kind = kind;
		w->has_match = has_match;
		w->match = match;
		(void)snprintf(w->start, sizeof w->start, "%s", start_expr);
		(void)snprintf(w->end, sizeof w->end, "%s", end_expr);
	}
	app8_watch_kind_text(kind, kind_text, sizeof kind_text);
	(void)snprintf(note, note_cap, "Added %s watchpoint #%" PRIu32 " on $%04X-$%04X (%s)", kind_text, *id, start, end,
	               start_expr);
	return true;
}

static bool trap_action_locked(app8_state* a, const ui_agent_call* call, dd_string action, uint32_t* id, char* note,
                               size_t note_cap, char* error, size_t error_cap)
{
	if (is(action, "add_breakpoint"))
	{
		return trap_add_breakpoint_locked(a, call, id, note, note_cap, error, error_cap);
	}
	if (is(action, "add_watchpoint"))
	{
		return trap_add_watchpoint_locked(a, call, id, note, note_cap, error, error_cap);
	}
	if (is(action, "remove"))
	{
		int64_t named = 0;
		uint32_t which;
		bool removed;
		if (!has(call, "id"))
		{
			(void)snprintf(error, error_cap, "action='remove' requires 'id'.");
			return false;
		}
		if (!app8_arg_int(call, "id", 1, UINT32_MAX, 1, &named, error, error_cap))
		{
			return false;
		}
		which = (uint32_t)named;
		removed = c64_machine_remove_breakpoint(a->machine, which);
		removed = c64_machine_remove_watchpoint(a->machine, which) || removed;
		forget_symbolic(a, which);
		if (!removed)
		{
			(void)snprintf(error, error_cap, "No breakpoint or watchpoint with id %" PRIu32 ".", which);
			return false;
		}
		(void)snprintf(note, note_cap, "Removed trap #%" PRIu32 ".", which);
		return true;
	}
	if (is(action, "clear"))
	{
		const dd_string kind = arg_text(call, "clear_kind", "all");
		const bool all = is(kind, "all");
		if (all || is(kind, "breakpoints"))
		{
			c64_machine_clear_breakpoints(a->machine);
			a->bp_count = 0;
		}
		if (all || is(kind, "watchpoints"))
		{
			c64_machine_clear_watchpoints(a->machine);
			a->wp_count = 0;
		}
		if (all || is(kind, "trace"))
		{
			c64_machine_clear_trace(a->machine);
		}
		(void)snprintf(note, note_cap, "Cleared %.*s.", (int)kind.len, (const char*)kind.p);
		return true;
	}
	if (is(action, "configure"))
	{
		int64_t trace_size = 256;
		if (!app8_arg_int(call, "trace_size", 16, 16384, 256, &trace_size, error, error_cap))
		{
			return false;
		}
		if (has(call, "break_on_brk"))
		{
			c64_machine_set_break_on_brk(a->machine, ui_agent_arg_flag(call, cstr("break_on_brk"), false));
		}
		if (has(call, "break_on_jam"))
		{
			c64_machine_set_break_on_jam(a->machine, ui_agent_arg_flag(call, cstr("break_on_jam"), true));
		}
		if (has(call, "trace_enabled") || has(call, "trace_size"))
		{
			const bool enabled = has(call, "trace_enabled") ? ui_agent_arg_flag(call, cstr("trace_enabled"), false)
			                                                : c64_machine_trace_enabled(a->machine);
			(void)c64_machine_set_trace_enabled(a->machine, enabled, (uint32_t)trace_size);
		}
		(void)snprintf(note, note_cap, "Updated debug trap configuration.");
		return true;
	}
	note[0] = 0;
	return true;
}

static const char* symbolic_bp_expr(const app8_state* a, uint32_t id)
{
	uint32_t i;
	for (i = 0; i < a->bp_count; ++i)
	{
		if (a->bps[i].id == id)
		{
			return a->bps[i].expr;
		}
	}
	return "";
}

static const char* symbolic_wp_expr(const app8_state* a, uint32_t id)
{
	uint32_t i;
	for (i = 0; i < a->wp_count; ++i)
	{
		if (a->wps[i].id == id)
		{
			return a->wps[i].start;
		}
	}
	return "";
}

/* The traps set by expression that the machine no longer has - a temporary breakpoint hit - are forgotten. */
static void sync_symbolic(app8_state* a, const c64_breakpoint* bps, size_t bp_count)
{
	uint32_t i = 0;
	while (i < a->bp_count)
	{
		bool found = false;
		size_t k;
		for (k = 0; k < bp_count && !found; ++k)
		{
			found = bps[k].id == a->bps[i].id;
		}
		if (found)
		{
			i += 1;
		}
		else
		{
			a->bps[i] = a->bps[--a->bp_count];
		}
	}
}

static void trap_list(txt_json_writer* j, const app8_state* a, const c64_breakpoint* bps, size_t bp_count,
                      const c64_watchpoint* wps, size_t wp_count)
{
	const app8_symbols* syms = app8_syms();
	size_t i;
	app8_json_key(j, "breakpoints");
	txt_json_writer_array(j);
	for (i = 0; i < bp_count; ++i)
	{
		const c64_breakpoint* b = &bps[i];
		const char* expr = symbolic_bp_expr(a, b->id);
		app8_name name;
		const dd_string sym = app8_format_symbol(syms, b->address, APP8_SYMBOL_REACH, &name);
		txt_json_writer_object(j);
		app8_json_int(j, "id", b->id);
		app8_json_int(j, "address", b->address);
		app8_json_hex(j, "hex", b->address);
		app8_json_bool(j, "temporary", b->temporary);
		app8_json_int(j, "ignore_count", b->ignore_count);
		app8_json_int(j, "hits", b->hits);
		if (expr[0] != 0)
		{
			app8_json_text(j, "expr", expr);
		}
		if (sym.len != 0)
		{
			app8_json_string(j, "symbol", sym);
		}
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_array(j);
	app8_json_key(j, "watchpoints");
	txt_json_writer_array(j);
	for (i = 0; i < wp_count; ++i)
	{
		const c64_watchpoint* w = &wps[i];
		const char* expr = symbolic_wp_expr(a, w->id);
		app8_name name;
		char kind[24];
		const dd_string sym = app8_format_symbol(syms, w->start, 0x40, &name);
		app8_watch_kind_text(w->kind, kind, sizeof kind);
		txt_json_writer_object(j);
		app8_json_int(j, "id", w->id);
		app8_json_int(j, "start", w->start);
		app8_json_int(j, "end", w->end);
		app8_json_text(j, "kind", kind);
		app8_json_int(j, "hits", w->hits);
		if (w->has_match)
		{
			app8_json_int(j, "value", w->match_value);
		}
		if (expr[0] != 0)
		{
			app8_json_text(j, "expr", expr);
		}
		if (sym.len != 0)
		{
			app8_json_string(j, "symbol", sym);
		}
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_array(j);
}

void app8_tool_trap(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	const dd_string action = arg_text(call, "action", NULL);
	c64_breakpoint* bps = (c64_breakpoint*)dd_arena_array(&a->scratch, C64_MAX_BREAKPOINTS, sizeof(c64_breakpoint),
	                                                      _Alignof(c64_breakpoint));
	c64_watchpoint* wps = (c64_watchpoint*)dd_arena_array(&a->scratch, C64_MAX_WATCHPOINTS, sizeof(c64_watchpoint),
	                                                      _Alignof(c64_watchpoint));
	char note[240];
	char error[APP8_ERROR];
	char line[400];
	size_t bp_count = 0;
	size_t wp_count = 0;
	uint32_t id = 0;
	bool brk;
	bool jam;
	bool trace;
	size_t trace_count;
	txt_json_writer* j;
	bool ok;
	(void)ctx;
	if (bps == NULL || wps == NULL)
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, "Out of memory.");
		return;
	}
	note[0] = 0;
	sys_mutex_lock_exclusive(&a->machine_lock);
	ok = trap_action_locked(a, call, action, &id, note, sizeof note, error, sizeof error);
	if (c64_machine_breakpoints(a->machine, (c64_slice_breakpoint){bps, C64_MAX_BREAKPOINTS}, &bp_count) != DD_OK)
	{
		bp_count = 0;
	}
	if (c64_machine_watchpoints(a->machine, (c64_slice_watchpoint){wps, C64_MAX_WATCHPOINTS}, &wp_count) != DD_OK)
	{
		wp_count = 0;
	}
	sync_symbolic(a, bps, bp_count);
	brk = c64_machine_break_on_brk(a->machine);
	jam = c64_machine_break_on_jam(a->machine);
	trace = c64_machine_trace_enabled(a->machine);
	trace_count = c64_machine_trace_count(a->machine);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (!ok)
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, error);
		return;
	}

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	if (id > 0)
	{
		app8_json_int(j, "id", id);
	}
	app8_json_bool(j, "break_on_brk", brk);
	app8_json_bool(j, "break_on_jam", jam);
	app8_json_bool(j, "trace_enabled", trace);
	app8_json_int(j, "trace_count", (int64_t)trace_count);
	trap_list(j, a, bps, bp_count, wps, wp_count);
	txt_json_writer_end_object(j);
	app8_say(r, note[0] != 0 ? note : "Debug traps:");
	(void)snprintf(line, sizeof line,
	               "\nBreakpoints: %zu, Watchpoints: %zu, break_on_brk=%s, break_on_jam=%s, trace=%s (%zu entries)",
	               bp_count, wp_count, brk ? "on" : "off", jam ? "on" : "off", trace ? "on" : "off", trace_count);
	app8_say(r, line);
	dd_arena_restore(&a->scratch, mark);
	if (!is(action, "list"))
	{
		app8_redraw_panel();
	}
}

/* ---- c64_snapshot ------------------------------------------------------------------------------------------------ */

static int32_t snapshot_named(const app8_state* a, const char* name)
{
	int32_t i;
	for (i = 0; i < APP8_SNAPSHOTS; ++i)
	{
		if (a->snapshots[i].bytes.p != NULL && strcmp(a->snapshots[i].name, name) == 0)
		{
			return i;
		}
	}
	return -1;
}

static bool snapshot_save_locked(app8_state* a, const char* name, char* error, size_t error_cap)
{
	const size_t size = c64_machine_snapshot_size(a->machine);
	int32_t slot = snapshot_named(a, name);
	uint8_t* bytes;
	size_t written = 0;
	int32_t i;
	for (i = 0; i < APP8_SNAPSHOTS && slot < 0; ++i)
	{
		if (a->snapshots[i].bytes.p == NULL)
		{
			slot = i;
		}
	}
	if (slot < 0)
	{
		(void)snprintf(error, error_cap, "Every snapshot slot is in use: delete one first.");
		return false;
	}
	bytes = (uint8_t*)dd_alloc(a->alloc, size);
	if (bytes == NULL)
	{
		(void)snprintf(error, error_cap, "Out of memory.");
		return false;
	}
	if (c64_machine_save(a->machine, dd_slice_u8_make(bytes, size), &written) != DD_OK)
	{
		dd_free(a->alloc, bytes, size);
		(void)snprintf(error, error_cap, "The machine's state could not be saved.");
		return false;
	}
	app8_free_bytes(&a->snapshots[slot].bytes);
	a->snapshots[slot].bytes.p = bytes;
	a->snapshots[slot].bytes.len = size;
	(void)snprintf(a->snapshots[slot].name, sizeof a->snapshots[slot].name, "%s", name);
	return true;
}

void app8_tool_snapshot(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_string action = arg_text(call, "action", NULL);
	char name[APP8_NAME];
	char error[APP8_ERROR];
	char summary[400];
	int32_t order[APP8_SNAPSHOTS];
	int32_t count = 0;
	bool restored = false;
	bool ok = true;
	txt_json_writer* j;
	int32_t i;
	(void)ctx;
	if (!app8_copy_text(name, sizeof name, arg_text(call, "name", NULL), "name", error, sizeof error))
	{
		fail(r, error);
		return;
	}
	summary[0] = 0;
	if (!is(action, "list") && name[0] == 0)
	{
		(void)snprintf(error, sizeof error, "'name' is required for %.*s.", (int)action.len, (const char*)action.p);
		fail(r, error);
		return;
	}
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (is(action, "save"))
	{
		ok = snapshot_save_locked(a, name, error, sizeof error);
		(void)snprintf(summary, sizeof summary, "Saved snapshot '%s'.", name);
	}
	else if (is(action, "restore"))
	{
		const int32_t slot = snapshot_named(a, name);
		const dd_status status = slot < 0
		                             ? DD_NOT_FOUND
		                             : c64_machine_restore(a->machine, dd_view_u8_make(a->snapshots[slot].bytes.p,
		                                                                               a->snapshots[slot].bytes.len));
		if (slot < 0)
		{
			(void)snprintf(error, sizeof error, "No snapshot named '%s'.", name);
			ok = false;
		}
		else if (status != DD_OK)
		{
			(void)snprintf(error, sizeof error, "Could not restore snapshot '%s': %s", name, app8_status_text(status));
			ok = false;
		}
		else
		{
			memset(&a->last_stop, 0, sizeof a->last_stop);
			sys_atomic_store_u32(&a->sid_playing, c64_machine_sid_player_active(a->machine) ? 1u : 0u);
			app8_capture_frame_locked();
			restored = true;
			(void)snprintf(summary, sizeof summary, "Restored snapshot '%s'.", name);
		}
	}
	else if (is(action, "delete"))
	{
		const int32_t slot = snapshot_named(a, name);
		if (slot < 0)
		{
			(void)snprintf(error, sizeof error, "No snapshot named '%s'.", name);
			ok = false;
		}
		else
		{
			app8_free_bytes(&a->snapshots[slot].bytes);
			a->snapshots[slot].name[0] = 0;
			(void)snprintf(summary, sizeof summary, "Deleted snapshot '%s'.", name);
		}
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (!ok)
	{
		fail(r, error);
		return;
	}
	/* The names, sorted. */
	for (i = 0; i < APP8_SNAPSHOTS; ++i)
	{
		if (a->snapshots[i].bytes.p != NULL)
		{
			int32_t k = count++;
			while (k > 0 && strcmp(a->snapshots[order[k - 1]].name, a->snapshots[i].name) > 0)
			{
				order[k] = order[k - 1];
				k -= 1;
			}
			order[k] = i;
		}
	}
	if (restored)
	{
		app8_present_frame();
		app8_redraw_panel();
		app8_update_title();
	}
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_string(j, "action", action);
	if (name[0] != 0)
	{
		app8_json_text(j, "name", name);
	}
	app8_json_key(j, "snapshots");
	txt_json_writer_array(j);
	for (i = 0; i < count; ++i)
	{
		txt_json_writer_text(j, cstr(a->snapshots[order[i]].name));
	}
	txt_json_writer_end_array(j);
	if (summary[0] == 0)
	{
		(void)snprintf(summary, sizeof summary, "%" PRId32 " snapshot(s) saved.", count);
	}
	app8_say(r, summary);
	if (restored)
	{
		app8_say(r, "\n");
		app8_agent_view(j, &r->text, 20);
	}
	txt_json_writer_end_object(j);
}
