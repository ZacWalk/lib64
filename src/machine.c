/* lib64 by Zac Walker
 *
 * The machine behind c64_machine: its block, running it, the picture, the peeks and pokes, the debugger's traps, trace
 * and profiler, snapshots, and the keyboard and joysticks. The bus and the chips are in machine_bus.c and
 * machine_clock.c, the CPU in cpu.c, the media in machine_media.c and the tune player in machine_sid.c.
 */

#include "machine_state.h"
#include "tap.h"

#include "cpu.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum
{
	CYCLES_PER_RASTER_LINE = 63,
	RASTER_LINES_PER_FRAME = 312,
	SNAPSHOT_VERSION = 4,
	/* magic, version, trace_capacity, profiler, the state prefix's length */
	SNAPSHOT_HEADER_BYTES = 4 + 4 + 4 + 1 + 4,
	/* A profile table: a 64-bit counter for each PC. */
	PC_TABLE_BYTES = C64_PROFILE_PCS * 8
};

/* A snapshot copies the state up to its debugger, which is the last member of c64_machine_state. */
static const size_t state_prefix_bytes = offsetof(c64_machine_state, dbg);
static const uint8_t snapshot_magic[4] = {'C', '6', '4', 'S'};

_Static_assert(sizeof(c64_trace_entry) == 24, "a trace entry is 24 bytes");
_Static_assert(_Alignof(c64_machine) <= C64_MACHINE_ALIGN, "a machine's block is aligned to C64_MACHINE_ALIGN");

/* A ref at off, len bytes long. */
static dd_ref ref_of(size_t off, size_t len)
{
	dd_ref r;
	const bool fits = dd_size_to_u32(off, &r.off) && dd_size_to_u32(len, &r.len);
	C64_CHECK(fits);
	return r;
}

static const c64_trace_entry* trace_entries(const c64_machine* m)
{
	return (const c64_trace_entry*)(const void*)c64_block_view(m, m->st.dbg.trace).p;
}

static uint32_t checked_u32(size_t value)
{
	uint32_t out = 0;
	const bool fits = dd_size_to_u32(value, &out);
	C64_CHECK(fits);
	return out;
}

/* Where each part of a block starts, from the block's start, and the whole block's size. */
typedef struct machine_layout
{
	size_t scratch;
	size_t trace;
	size_t pc_cycles; /* 0 without a profiler */
	size_t pc_hits;
	size_t size;
} machine_layout;

static bool roms_valid(const c64_roms* roms)
{
	return roms->kernal.p != NULL && roms->kernal.len == (size_t)C64_KERNAL_ROM_SIZE && roms->basic.p != NULL &&
	       roms->basic.len == (size_t)C64_BASIC_ROM_SIZE && roms->characters.p != NULL &&
	       roms->characters.len == (size_t)C64_CHARACTER_ROM_SIZE;
}

static bool layout_for(const c64_config* config, machine_layout* lay)
{
	const size_t align = (size_t)C64_MACHINE_ALIGN;
	size_t at = 0;
	size_t bytes = 0;
	uint32_t limit = 0;
	if (config == NULL || config->trace_capacity > (uint32_t)C64_TRACE_MAX_CAPACITY || !roms_valid(&config->roms))
	{
		return false;
	}
	if (!dd_align_size(sizeof(c64_machine), align, &lay->scratch) ||
	    !dd_add_size(lay->scratch, (size_t)C64_SCRATCH_BYTES, &at) || !dd_align_size(at, align, &lay->trace) ||
	    !dd_mul_size(config->trace_capacity, sizeof(c64_trace_entry), &bytes) || !dd_add_size(lay->trace, bytes, &at))
	{
		return false;
	}
	lay->pc_cycles = 0;
	lay->pc_hits = 0;
	if (config->profiler)
	{
		if (!dd_align_size(at, align, &lay->pc_cycles) || !dd_add_size(lay->pc_cycles, (size_t)PC_TABLE_BYTES, &at) ||
		    !dd_align_size(at, align, &lay->pc_hits) || !dd_add_size(lay->pc_hits, (size_t)PC_TABLE_BYTES, &at))
		{
			return false;
		}
	}
	lay->size = at;
	return dd_size_to_u32(lay->size, &limit);
}

/* Every field of a run's options, at their defaults; a run then sets what it needs. */
static c64_cpu_run_options run_options(void)
{
	const c64_cpu_run_options opts = {
		.max_cycles = 0,
		.max_instructions = 0,
		.stop_on_traps = true,
		.skip_first_bp = false,
		.initial_depth = 0,
		.stop_depth = -1,
		.wait_for_call = false,
		.target_raster = -1,
	};
	return opts;
}

/* The debugger needs the CPU's debug run whenever any of these is set. */
static bool needs_debug_exec(const c64_debugger* d)
{
	return d->has_breakpoints || d->has_read_watch || d->has_write_watch || d->break_on_brk || d->trace_enabled ||
	       d->profiling;
}

static void set_matrix_key(c64_machine_state* s, uint32_t row, uint32_t col, bool pressed)
{
	uint8_t bit;
	if (row > 7 || col > 7)
	{
		return;
	}
	bit = (uint8_t)(1u << col);
	s->key_matrix[row] = pressed ? (uint8_t)(s->key_matrix[row] & ~(uint32_t)bit) : (uint8_t)(s->key_matrix[row] | bit);
}

static void apply_key(c64_machine* m, c64_queued_key key)
{
	if (key.row != C64_RESTORE_ROW)
	{
		set_matrix_key(&m->st, key.row, key.col, key.pressed);
	}
	else if (m->st.cia2.nmi_line)
	{
		m->st.nmi_pending = true; /* the RESTORE edge */
	}
}

static void flush_keys(c64_machine* m)
{
	for (size_t i = 0; i < m->key_count; ++i)
	{
		apply_key(m, m->keys[i]);
	}
	m->key_count = 0;
}

/* Stops at the first change for a key that has already changed in this call, so that change, and everything queued
   after it, waits for the next exec(). */
static void apply_queued_keys(c64_machine* m)
{
	uint64_t changed = 0;
	bool restored = false;
	size_t used = 0;
	for (; used < m->key_count; ++used)
	{
		const c64_queued_key key = m->keys[used];
		if (key.row == C64_RESTORE_ROW)
		{
			if (restored)
			{
				break;
			}
			restored = true;
		}
		else
		{
			const uint64_t bit = UINT64_C(1) << ((uint32_t)key.row * 8u + key.col);
			if ((changed & bit) != 0)
			{
				break;
			}
			changed |= bit;
		}
		apply_key(m, key);
	}
	for (size_t i = used; i < m->key_count; ++i)
	{
		m->keys[i - used] = m->keys[i];
	}
	m->key_count -= used;
}

/* More than any typist or paste could queue between two frames: past the queue's capacity, a host that has stopped
   calling exec() gets its changes applied at once. */
static void push_key(c64_machine* m, c64_queued_key key)
{
	if (m->key_count >= (size_t)C64_KEY_QUEUE_CAPACITY)
	{
		flush_keys(m);
	}
	m->keys[m->key_count++] = key;
}

static void clear_keys(c64_machine* m)
{
	memset(m->st.key_matrix, 0xFF, sizeof m->st.key_matrix);
	m->key_count = 0;
}

/* Zeroes a profile's counters and span. Its tables' refs are the block's, and stay. */
static void profile_clear(c64_profile_state* p)
{
	const dd_ref cycles = p->pc_cycles;
	const dd_ref hits = p->pc_hits;
	memset(p, 0, sizeof *p);
	p->pc_cycles = cycles;
	p->pc_hits = hits;
}

/* Moves a profile table into the start of a caller's counts, which hold C64_PROFILE_PCS, and clears the table; without a
   profiler, the counts are zeros. */
static void take_pc_table(c64_machine* m, dd_ref table, dd_slice_u64 out)
{
	C64_CHECK(out.len >= (size_t)C64_PROFILE_PCS);
	const dd_slice_u8 counts = dd_slice_of(out.p, (size_t)PC_TABLE_BYTES);
	if (m->config.profiler)
	{
		c64_slice_u8_copy(counts, c64_block_view(m, table));
		c64_slice_u8_fill(c64_block_slice(m, table), 0);
	}
	else
	{
		c64_slice_u8_fill(counts, 0);
	}
}

/* ---- The block: layout, lifecycle ----------------------------------------------------------------------------- */

size_t c64_machine_size(const c64_config* config)
{
	machine_layout lay;
	return layout_for(config, &lay) ? lay.size : 0;
}

dd_status c64_machine_init(dd_slice_u8 block, const c64_config* config, c64_machine** out)
{
	machine_layout lay;
	c64_machine* m;
	c64_machine_state* s;

	C64_CHECK(out != NULL);
	*out = NULL;
	if (!layout_for(config, &lay) || block.p == NULL || ((uintptr_t)block.p & (uintptr_t)(C64_MACHINE_ALIGN - 1)) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	if (block.len < lay.size)
	{
		return DD_TOO_SMALL;
	}

	memset(block.p, 0, lay.size);
	m = (c64_machine*)(void*)block.p;
	m->magic = (uint32_t)C64_MACHINE_MAGIC;
	m->config = *config;
	/* Pascual's KERNAL at 84f96d05: KLOAD and the KCHRIN editor's polling loop have moved. */
	const bool pascual_kernal = c64_media_hash(config->roms.kernal) == UINT64_C(0xf84755d573eeda14);
	m->kernal_load = pascual_kernal ? 0xF0F4 : C64_STOCK_KERNAL_LOAD;
	m->editor_wait = pascual_kernal ? 0xE752 : C64_STOCK_EDITOR_WAIT;
	m->size = lay.size;
	m->scratch = ref_of(lay.scratch, (size_t)C64_SCRATCH_BYTES);
	m->key_count = 0;

	s = &m->st;
	s->dbg.trace = ref_of(lay.trace, (size_t)config->trace_capacity * sizeof(c64_trace_entry));
	if (config->profiler)
	{
		s->dbg.profile.pc_cycles = ref_of(lay.pc_cycles, (size_t)PC_TABLE_BYTES);
		s->dbg.profile.pc_hits = ref_of(lay.pc_hits, (size_t)PC_TABLE_BYTES);
	}
	/* The debugger starts with JAM traps on, breakpoint ids from 1, and imm_addr -1, so no operand is skipped. */
	s->dbg.break_on_jam = true;
	s->dbg.next_id = 1;
	s->dbg.imm_addr = -1;

	c64_sid_chip_init(&s->sid);
	s->cia1 = c64_cia_initial();
	s->cia2 = c64_cia_initial();
	c64_cart_clear(&s->cart);
	c64_state_reset(s);

	*out = m;
	return DD_OK;
}

dd_status c64_machine_create(const c64_config* config, const dd_allocator* alloc, c64_machine** out)
{
	const size_t size = c64_machine_size(config);
	void* block;
	dd_status status;

	C64_CHECK(alloc != NULL && out != NULL);
	*out = NULL;
	if (size == 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	block = dd_alloc(alloc, size);
	if (block == NULL)
	{
		return DD_NO_MEMORY;
	}
	status = c64_machine_init(dd_slice_u8_make((uint8_t*)block, size), config, out);
	if (status != DD_OK)
	{
		dd_free(alloc, block, size);
	}
	return status;
}

void c64_machine_destroy(c64_machine* machine, const dd_allocator* alloc)
{
	if (machine == NULL)
	{
		return;
	}
	C64_CHECK(machine->magic == (uint32_t)C64_MACHINE_MAGIC);
	dd_free(alloc, machine, machine->size);
}

/* ---- Running ------------------------------------------------------------------------------------------------- */

void c64_machine_exec(c64_machine* m, int32_t cycles)
{
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	if (m->st.sid_player.active)
	{
		c64_sid_player_step(m);
	}
	if (cycles <= 0)
	{
		return; /* the debug run reads no budget as no limit, so an empty run must not reach it */
	}
	if (needs_debug_exec(&m->st.dbg))
	{
		c64_cpu_run_options opts = run_options();
		opts.max_cycles = cycles;
		opts.stop_on_traps = false;
		(void)c64_cpu_exec_debug(m, &opts); /* with traps off, the run ends only when its cycles are spent */
		return;
	}
	c64_cpu_exec(&m->st, cycles);
}

void c64_machine_exec_frame(c64_machine* m)
{
	const c64_vic* vic = &m->st.vic;
	c64_machine_exec(m, (RASTER_LINES_PER_FRAME - vic->raster_line) * CYCLES_PER_RASTER_LINE - vic->line_cycle);
}

int64_t c64_machine_cycles(const c64_machine* m)
{
	return m->st.clock_ticks;
}

void c64_machine_reset(c64_machine* m)
{
	clear_keys(m);
	c64_state_reset(&m->st);
}

void c64_machine_irq(c64_machine* m)
{
	m->st.ext_irq = true;
	c64_state_update_irq_line(&m->st);
}

/* ---- The picture, peeks and pokes ----------------------------------------------------------------------------- */

dd_status c64_machine_set_picture(c64_machine* m, dd_image_slice picture)
{
	if (picture.pixels == NULL)
	{
		memset(&m->picture, 0, sizeof m->picture);
		return DD_OK;
	}
	if (picture.format != DD_PIXEL_BGRX8 || picture.width < (int32_t)C64_FRAME_WIDTH ||
	    picture.height < (int32_t)C64_FRAME_HEIGHT || picture.stride < (ptrdiff_t)C64_FRAME_WIDTH * 4 ||
	    (picture.stride & 3) != 0 || ((uintptr_t)picture.pixels & (uintptr_t)3) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	m->picture = picture;
	return DD_OK;
}

uint8_t c64_machine_peek(const c64_machine* m, uint16_t address)
{
	return c64_debug_peek(&m->st, address);
}

uint8_t c64_machine_peek_space(const c64_machine* m, c64_memory_space space, uint16_t address)
{
	return c64_debug_peek_space(&m->st, space, address);
}

void c64_machine_poke(c64_machine* m, c64_memory_space space, uint16_t address, uint8_t value)
{
	c64_machine_state* s = &m->st;
	/* Host-initiated pokes should not falsely trigger CPU watchpoints, so the watch hooks are off for the write. */
	const bool saved_read = s->dbg.has_read_watch;
	const bool saved_write = s->dbg.has_write_watch;
	s->dbg.has_read_watch = false;
	s->dbg.has_write_watch = false;
	switch (space)
	{
	case C64_MEMORY_CPU: c64_state_ram_write(s, address, value); break;
	case C64_MEMORY_RAM:
		s->RAM[address] = value;
		if (address <= 1)
		{
			c64_state_update_memory_map(s);
		}
		break;
	case C64_MEMORY_COLOR: s->color_ram[address & 0x03FF] = (uint8_t)(value & 0x0F); break;
	case C64_MEMORY_VIC: c64_state_write_vic(s, (uint16_t)(0xD000 | (address & 0x3F)), value); break;
	case C64_MEMORY_CIA1: c64_state_write_cia1(s, (uint16_t)(0xDC00 | (address & 0x0F)), value); break;
	case C64_MEMORY_CIA2: c64_state_write_cia2(s, (uint16_t)(0xDD00 | (address & 0x0F)), value); break;
	case C64_MEMORY_SID: c64_state_sid_write(s, (uint16_t)(address & 0x1F), value); break;
	}
	s->dbg.has_read_watch = saved_read;
	s->dbg.has_write_watch = saved_write;
}

void c64_machine_load_ram(c64_machine* m, uint16_t address, dd_view_u8 data)
{
	c64_machine_state* s = &m->st;
	bool touched_port = false;
	for (size_t i = 0; i < data.len; ++i)
	{
		const uint16_t dst = (uint16_t)(address + i);
		s->RAM[dst] = data.p[i];
		if (dst <= 1)
		{
			touched_port = true;
		}
	}
	if (touched_port)
	{
		c64_state_update_memory_map(s);
	}
}

c64_cpu_registers c64_machine_registers(const c64_machine* m)
{
	const c64_cpu* c = &m->st.cpu;
	c64_cpu_registers r;
	r.pc = c->pc;
	r.a = c->a;
	r.x = c->x;
	r.y = c->y;
	r.sp = c->sp;
	r.status = c->status;
	return r;
}

void c64_machine_set_registers(c64_machine* m, c64_cpu_registers regs)
{
	c64_cpu* c = &m->st.cpu;
	c->pc = regs.pc;
	c->a = regs.a;
	c->x = regs.x;
	c->y = regs.y;
	c->sp = regs.sp;
	c->status = (uint8_t)(regs.status | C64_FLAG_CONSTANT);
	m->st.cpu_halted = false;
}

void c64_machine_capture_debug(const c64_machine* m, c64_debug_snapshot* out)
{
	C64_CHECK(out != NULL);
	memset(out, 0, sizeof *out);
	c64_debug_capture(&m->st, out);
}

/* ---- Breakpoints and watchpoints ------------------------------------------------------------------------------ */

dd_status c64_machine_add_breakpoint(c64_machine* m, uint16_t address, bool temporary, uint32_t ignore_count,
                                     uint32_t* id)
{
	c64_debugger* d = &m->st.dbg;
	c64_breakpoint* b;
	C64_CHECK(id != NULL);
	if (d->breakpoint_count >= (uint32_t)C64_MAX_BREAKPOINTS)
	{
		return DD_LIMIT;
	}
	b = &d->breakpoints[d->breakpoint_count++];
	b->id = d->next_id++;
	b->address = address;
	b->enabled = true;
	b->temporary = temporary;
	b->ignore_count = ignore_count;
	b->hits = 0;
	c64_debug_rebuild_masks(d);
	*id = b->id;
	return DD_OK;
}

bool c64_machine_remove_breakpoint(c64_machine* m, uint32_t id)
{
	c64_debugger* d = &m->st.dbg;
	for (uint32_t i = 0; i < d->breakpoint_count; ++i)
	{
		if (d->breakpoints[i].id != id)
		{
			continue;
		}
		for (uint32_t j = i + 1; j < d->breakpoint_count; ++j)
		{
			d->breakpoints[j - 1] = d->breakpoints[j];
		}
		--d->breakpoint_count;
		c64_debug_rebuild_masks(d);
		return true;
	}
	return false;
}

void c64_machine_clear_breakpoints(c64_machine* m)
{
	c64_debugger* d = &m->st.dbg;
	d->breakpoint_count = 0;
	c64_debug_rebuild_masks(d);
}

size_t c64_machine_breakpoint_count(const c64_machine* m)
{
	return m->st.dbg.breakpoint_count;
}

dd_status c64_machine_breakpoints(const c64_machine* m, c64_slice_breakpoint out, size_t* count)
{
	const c64_debugger* d = &m->st.dbg;
	C64_CHECK(count != NULL);
	if (out.len < d->breakpoint_count)
	{
		return DD_TOO_SMALL;
	}
	if (d->breakpoint_count != 0)
	{
		memcpy(out.p, d->breakpoints, d->breakpoint_count * sizeof d->breakpoints[0]);
	}
	*count = d->breakpoint_count;
	return DD_OK;
}

dd_status c64_machine_add_watchpoint(c64_machine* m, uint16_t start, uint16_t end, uint8_t kind, bool has_match,
                                     uint8_t match_value, uint32_t* id)
{
	c64_debugger* d = &m->st.dbg;
	c64_watchpoint* w;
	C64_CHECK(id != NULL);
	if (d->watchpoint_count >= (uint32_t)C64_MAX_WATCHPOINTS)
	{
		return DD_LIMIT;
	}
	w = &d->watchpoints[d->watchpoint_count++];
	w->id = d->next_id++;
	w->start = start < end ? start : end;
	w->end = start < end ? end : start;
	w->kind = kind;
	w->enabled = true;
	w->has_match = has_match;
	w->match_value = (uint8_t)(has_match ? match_value : 0);
	w->hits = 0;
	c64_debug_rebuild_masks(d);
	*id = w->id;
	return DD_OK;
}

bool c64_machine_remove_watchpoint(c64_machine* m, uint32_t id)
{
	c64_debugger* d = &m->st.dbg;
	for (uint32_t i = 0; i < d->watchpoint_count; ++i)
	{
		if (d->watchpoints[i].id != id)
		{
			continue;
		}
		for (uint32_t j = i + 1; j < d->watchpoint_count; ++j)
		{
			d->watchpoints[j - 1] = d->watchpoints[j];
		}
		--d->watchpoint_count;
		c64_debug_rebuild_masks(d);
		return true;
	}
	return false;
}

void c64_machine_clear_watchpoints(c64_machine* m)
{
	c64_debugger* d = &m->st.dbg;
	d->watchpoint_count = 0;
	c64_debug_rebuild_masks(d);
}

size_t c64_machine_watchpoint_count(const c64_machine* m)
{
	return m->st.dbg.watchpoint_count;
}

dd_status c64_machine_watchpoints(const c64_machine* m, c64_slice_watchpoint out, size_t* count)
{
	const c64_debugger* d = &m->st.dbg;
	C64_CHECK(count != NULL);
	if (out.len < d->watchpoint_count)
	{
		return DD_TOO_SMALL;
	}
	if (d->watchpoint_count != 0)
	{
		memcpy(out.p, d->watchpoints, d->watchpoint_count * sizeof d->watchpoints[0]);
	}
	*count = d->watchpoint_count;
	return DD_OK;
}

/* ---- Traps, trace and stepping -------------------------------------------------------------------------------- */

void c64_machine_set_break_on_brk(c64_machine* m, bool enabled)
{
	m->st.dbg.break_on_brk = enabled;
}

bool c64_machine_break_on_brk(const c64_machine* m)
{
	return m->st.dbg.break_on_brk;
}

void c64_machine_set_break_on_jam(c64_machine* m, bool enabled)
{
	m->st.dbg.break_on_jam = enabled;
}

bool c64_machine_break_on_jam(const c64_machine* m)
{
	return m->st.dbg.break_on_jam;
}

bool c64_machine_has_debug_traps(const c64_machine* m)
{
	const c64_debugger* d = &m->st.dbg;
	return d->has_breakpoints || d->has_read_watch || d->has_write_watch || d->break_on_brk || d->break_on_jam;
}

dd_status c64_machine_set_trace_enabled(c64_machine* m, bool enabled, uint32_t capacity)
{
	c64_debugger* d = &m->st.dbg;
	uint32_t cap = capacity;
	if (!enabled)
	{
		d->trace_enabled = false;
		return DD_OK;
	}
	if (cap < (uint32_t)C64_TRACE_MIN_CAPACITY)
	{
		cap = C64_TRACE_MIN_CAPACITY;
	}
	if (cap > (uint32_t)C64_TRACE_MAX_CAPACITY)
	{
		cap = C64_TRACE_MAX_CAPACITY;
	}
	if (cap > m->config.trace_capacity)
	{
		return DD_LIMIT;
	}
	d->trace_enabled = true;
	if (d->trace_size != cap)
	{
		const dd_slice_u8 ring = c64_block_slice(m, d->trace);
		c64_slice_u8_fill(c64_slice_u8_sub(ring, 0, (size_t)cap * sizeof(c64_trace_entry)), 0);
		d->trace_size = cap;
		d->trace_head = 0;
		d->trace_count = 0;
	}
	return DD_OK;
}

bool c64_machine_trace_enabled(const c64_machine* m)
{
	return m->st.dbg.trace_enabled;
}

size_t c64_machine_trace_count(const c64_machine* m)
{
	return m->st.dbg.trace_count;
}

dd_status c64_machine_trace(const c64_machine* m, c64_slice_trace_entry out, size_t* count)
{
	const c64_debugger* d = &m->st.dbg;
	const size_t held = d->trace_count;
	C64_CHECK(count != NULL);
	if (out.len < held)
	{
		return DD_TOO_SMALL;
	}
	if (held != 0)
	{
		const c64_trace_entry* ring = trace_entries(m);
		const size_t cap = d->trace_size;
		const size_t oldest = (d->trace_head + cap - held) % cap;
		for (size_t i = 0; i < held; ++i)
		{
			out.p[i] = ring[(oldest + i) % cap];
		}
	}
	*count = held;
	return DD_OK;
}

void c64_machine_clear_trace(c64_machine* m)
{
	m->st.dbg.trace_head = 0;
	m->st.dbg.trace_count = 0;
}

c64_debug_event c64_machine_step_instruction(c64_machine* m)
{
	c64_cpu_run_options opts = run_options();
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	opts.max_instructions = 1;
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	return c64_cpu_exec_debug(m, &opts);
}

c64_debug_event c64_machine_step_over(c64_machine* m, int32_t max_cycles)
{
	c64_cpu_run_options opts;
	if (c64_debug_peek(&m->st, m->st.cpu.pc) != 0x20)
	{
		return c64_machine_step_instruction(m);
	}
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	opts = run_options();
	opts.max_cycles = max_cycles < 1 ? 1 : max_cycles;
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.initial_depth = 0;
	opts.stop_depth = 0;
	opts.wait_for_call = true;
	return c64_cpu_exec_debug(m, &opts);
}

c64_debug_event c64_machine_step_out(c64_machine* m, int32_t max_cycles)
{
	c64_cpu_run_options opts = run_options();
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	opts.max_cycles = max_cycles < 1 ? 1 : max_cycles;
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.initial_depth = 1;
	opts.stop_depth = 0;
	return c64_cpu_exec_debug(m, &opts);
}

c64_debug_event c64_machine_exec_debug(c64_machine* m, int32_t cycles, bool skip_first_bp)
{
	c64_cpu_run_options opts = run_options();
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	if (m->st.sid_player.active)
	{
		c64_sid_player_step(m);
	}
	opts.max_cycles = cycles < 1 ? 1 : cycles;
	opts.stop_on_traps = true;
	opts.skip_first_bp = skip_first_bp;
	return c64_cpu_exec_debug(m, &opts);
}

c64_debug_event c64_machine_exec_frame_debug(c64_machine* m, bool skip_first_bp)
{
	const c64_vic* vic = &m->st.vic;
	const int32_t cycles = (RASTER_LINES_PER_FRAME - vic->raster_line) * CYCLES_PER_RASTER_LINE - vic->line_cycle;
	return c64_machine_exec_debug(m, cycles, skip_first_bp);
}

c64_debug_event c64_machine_run_to_raster(c64_machine* m, uint16_t line, int32_t max_cycles)
{
	c64_cpu_run_options opts = run_options();
	if (m->key_count != 0)
	{
		apply_queued_keys(m);
	}
	opts.max_cycles = max_cycles < 1 ? 1 : max_cycles;
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.target_raster = (int32_t)(line % RASTER_LINES_PER_FRAME);
	return c64_cpu_exec_debug(m, &opts);
}

/* ---- Profiling ------------------------------------------------------------------------------------------------ */

dd_status c64_machine_start_profile(c64_machine* m, bool has_span, uint16_t span_start, uint16_t span_end)
{
	c64_debugger* d = &m->st.dbg;
	if (!m->config.profiler)
	{
		return DD_UNSUPPORTED;
	}
	profile_clear(&d->profile);
	c64_slice_u8_fill(c64_block_slice(m, d->profile.pc_cycles), 0);
	c64_slice_u8_fill(c64_block_slice(m, d->profile.pc_hits), 0);
	if (has_span)
	{
		d->profile.span.active = true;
		d->profile.span.start_pc = span_start;
		d->profile.span.end_pc = span_end;
	}
	d->irq_depth = 0;
	d->irq_start_cycles = 0;
	d->span_running = false;
	d->span_start_cycles = 0;
	d->profiling = true;
	return DD_OK;
}

dd_status c64_machine_stop_profile(c64_machine* m, dd_slice_u64 cycles, dd_slice_u64 hits, c64_profile_data* out)
{
	c64_debugger* d = &m->st.dbg;
	C64_CHECK(out != NULL);
	if (cycles.len < (size_t)C64_PROFILE_PCS || hits.len < (size_t)C64_PROFILE_PCS)
	{
		return DD_TOO_SMALL;
	}
	d->profiling = false;
	d->span_running = false;
	out->total_cycles = d->profile.total_cycles;
	out->total_instructions = d->profile.total_instructions;
	out->irq_count = d->profile.irq_count;
	out->irq_cycles = d->profile.irq_cycles;
	out->max_irq_cycles = d->profile.max_irq_cycles;
	out->nmi_count = d->profile.nmi_count;
	out->span = d->profile.span;
	take_pc_table(m, d->profile.pc_cycles, cycles);
	take_pc_table(m, d->profile.pc_hits, hits);
	profile_clear(&d->profile);
	return DD_OK;
}

bool c64_machine_profiling(const c64_machine* m)
{
	return m->st.dbg.profiling;
}

/* ---- Snapshots ------------------------------------------------------------------------------------------------ */

size_t c64_machine_snapshot_size(const c64_machine* m)
{
	(void)m; /* every machine's state has the same size */
	return (size_t)SNAPSHOT_HEADER_BYTES + state_prefix_bytes;
}

dd_status c64_machine_save(const c64_machine* m, dd_slice_u8 out, size_t* written)
{
	const size_t need = c64_machine_snapshot_size(m);
	dd_writer w;
	C64_CHECK(written != NULL);
	*written = 0;
	if (out.len < need)
	{
		return DD_TOO_SMALL;
	}
	w = dd_writer_make(out);
	dd_write_bytes(&w, dd_view_u8_make(snapshot_magic, sizeof snapshot_magic));
	dd_write_u32le(&w, SNAPSHOT_VERSION);
	dd_write_u32le(&w, m->config.trace_capacity);
	dd_write_u8(&w, (uint8_t)(m->config.profiler ? 1 : 0));
	dd_write_u32le(&w, checked_u32(state_prefix_bytes));
	dd_write_bytes(&w, dd_view_of(&m->st, state_prefix_bytes));
	C64_CHECK(!w.failed && w.pos == need);
	*written = need;
	return DD_OK;
}

/* The bools of a machine's state outside its chips: its own, the cartridge's and the SID player's. */
static const size_t state_bools[] = {
	offsetof(c64_machine_state, cpu_halted),
	offsetof(c64_machine_state, penalty_addr),
	offsetof(c64_machine_state, raw_ram),
	offsetof(c64_machine_state, is_basic_on),
	offsetof(c64_machine_state, is_kernal_on),
	offsetof(c64_machine_state, is_io_on),
	offsetof(c64_machine_state, is_char_on),
	offsetof(c64_machine_state, irq_pending),
	offsetof(c64_machine_state, nmi_pending),
	offsetof(c64_machine_state, ext_irq),
	offsetof(c64_machine_state, audio_enabled),
	offsetof(c64_machine_state, cart) + offsetof(c64_cartridge, enabled),
	offsetof(c64_machine_state, deck) + offsetof(c64_tape_deck, playing),
	offsetof(c64_machine_state, sid_player) + offsetof(c64_sid_player, active),
	offsetof(c64_machine_state, sid_player) + offsetof(c64_sid_player, chip_8580),
	offsetof(c64_machine_state, sid_player) + offsetof(c64_sid_player, timed_by_cia),
};

_Static_assert(sizeof(bool) == 1, "a snapshot holds each bool in a byte");

/* A clock no run could reach in ten thousand years of emulation, and far enough from INT64_MAX that a run's budget, a
   deadline or an interrupt's cycles added to it cannot overflow. */
static const int64_t clock_limit = INT64_MAX / 8;

/* Whether a snapshot's state can be restored into a machine holding the media now holds: DD_CHANGED for other media,
   DD_MALFORMED for a state no machine's code could have made - a bool that is neither true nor false, a SID model that
   is neither, an index, count, divisor or pipeline outside what the code gives it. Read field by field, so nothing of
   the snapshot is taken until it is known good, and no bool or enum is made of its bytes until each is known to be
   one. */
static dd_status check_state(const c64_machine_state* now, dd_view_u8 state)
{
	c64_media_print media[C64_MEDIUM_COUNT];
	c64_cartridge cart;
	c64_sid_player player;
	c64_tape_deck deck;
	uint16_t program_load;
	uint32_t typing_len;
	uint8_t entry_len;
	int64_t clock;
	int64_t instructions;
	int64_t deadline;
	int64_t audio_cycle;

	/* Zeroed first, as the field readers' values are, so nothing is read that a take did not write. */
	memset(media, 0, sizeof media);
	memset(&cart, 0, sizeof cart);
	memset(&player, 0, sizeof player);
	memset(&deck, 0, sizeof deck);
	c64_take_field(dd_slice_of(media, sizeof media), state, offsetof(c64_machine_state, media));
	if (memcmp(media, now->media, sizeof media) != 0)
	{
		return DD_CHANGED;
	}
	if (!c64_fields_are_bools(state, 0, (c64_offset_list){state_bools, sizeof state_bools / sizeof state_bools[0]}) ||
	    !c64_cia_fits(c64_view_u8_sub(state, offsetof(c64_machine_state, cia1), sizeof(c64_cia))) ||
	    !c64_cia_fits(c64_view_u8_sub(state, offsetof(c64_machine_state, cia2), sizeof(c64_cia))) ||
	    !c64_vic_fits(c64_view_u8_sub(state, offsetof(c64_machine_state, vic), sizeof(c64_vic))) ||
	    !c64_sid_chip_fits(c64_view_u8_sub(state, offsetof(c64_machine_state, sid), sizeof(c64_sid_chip))))
	{
		return DD_MALFORMED;
	}
	/* Their bools known good, the cartridge, the player and the deck are taken whole. */
	c64_take_field(dd_slice_of(&cart, sizeof cart), state, offsetof(c64_machine_state, cart));
	c64_take_field(dd_slice_of(&player, sizeof player), state, offsetof(c64_machine_state, sid_player));
	c64_take_field(dd_slice_of(&deck, sizeof deck), state, offsetof(c64_machine_state, deck));
	program_load = c64_field_u16(state, offsetof(c64_machine_state, program_load));
	typing_len = c64_field_u32(state, offsetof(c64_machine_state, typing_len));
	entry_len = c64_field_u8(state, offsetof(c64_machine_state, autostart_entry_len));
	clock = c64_field_i64(state, offsetof(c64_machine_state, clock_ticks));
	instructions = c64_field_i64(state, offsetof(c64_machine_state, instruction_count));
	deadline = c64_field_i64(state, offsetof(c64_machine_state, typing_deadline));
	audio_cycle = c64_field_i64(state, offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, audio_cycle));
	if (clock < 0 || clock > clock_limit || instructions < 0 || instructions > clock_limit || deadline < 0 ||
	    deadline > 2 * clock_limit || audio_cycle < 0 || audio_cycle > 2 * clock_limit ||
	    (player.active && (player.start_ticks < 0 || player.start_ticks > clock)))
	{
		return DD_MALFORMED;
	}
	if (media[C64_MEDIUM_PROGRAM].len > (uint64_t)C64_RAM_SIZE - (uint64_t)program_load ||
	    typing_len > (uint32_t)C64_TYPING_CAPACITY || entry_len > sizeof now->autostart_entry ||
	    !c64_cart_fits(&cart, media[C64_MEDIUM_CART].len) || !c64_tape_fits(&deck, media[C64_MEDIUM_TAPE].len) ||
	    (uint32_t)player.screen_base + 1000u > (uint32_t)C64_RAM_SIZE || player.songs > 256 ||
	    player.song > player.songs || player.title[32] != 0 || player.author[32] != 0 || player.released[32] != 0 ||
	    player.clock_hz == 0)
	{
		return DD_MALFORMED;
	}
	return DD_OK;
}
/* Everything is checked before anything is written, so a failed restore changes nothing. The debugger and the trace and
   profile tables stay as they are, and so do the media, the ROMs and the picture, which are the header's; the queued
   keys are dropped. */
dd_status c64_machine_restore(c64_machine* m, dd_view_u8 snapshot)
{
	dd_reader r;
	uint32_t version;
	uint32_t trace;
	uint32_t state_bytes;
	uint8_t profiler;
	size_t magic_len;
	dd_view_u8 state;
	dd_status status;

	if (snapshot.len == 0)
	{
		return DD_TRUNCATED;
	}
	magic_len = snapshot.len < sizeof snapshot_magic ? snapshot.len : sizeof snapshot_magic;
	if (memcmp(snapshot.p, snapshot_magic, magic_len) != 0)
	{
		return DD_UNSUPPORTED;
	}
	if (snapshot.len < (size_t)SNAPSHOT_HEADER_BYTES)
	{
		return DD_TRUNCATED;
	}

	r = dd_reader_make(snapshot);
	dd_read_skip(&r, sizeof snapshot_magic);
	version = dd_read_u32le(&r);
	trace = dd_read_u32le(&r);
	profiler = dd_read_u8(&r);
	state_bytes = dd_read_u32le(&r);
	if (version != (uint32_t)SNAPSHOT_VERSION)
	{
		return DD_UNSUPPORTED;
	}
	if (trace != m->config.trace_capacity || profiler != (m->config.profiler ? 1 : 0) ||
	    state_bytes != state_prefix_bytes)
	{
		return DD_MALFORMED;
	}
	if (snapshot.len - (size_t)SNAPSHOT_HEADER_BYTES < state_prefix_bytes)
	{
		return DD_TRUNCATED;
	}
	if (snapshot.len - (size_t)SNAPSHOT_HEADER_BYTES > state_prefix_bytes)
	{
		return DD_MALFORMED;
	}
	state = c64_view_u8_sub(snapshot, (size_t)SNAPSHOT_HEADER_BYTES, state_prefix_bytes);
	status = check_state(&m->st, state);
	if (status != DD_OK)
	{
		return status;
	}
	memcpy(&m->st, state.p, state_prefix_bytes);
	m->key_count = 0;
	return DD_OK;
}

/* ---- Keys and joysticks --------------------------------------------------------------------------------------- */

void c64_machine_set_key(c64_machine* m, uint32_t row, uint32_t col, bool pressed)
{
	set_matrix_key(&m->st, row, col, pressed);
}

void c64_machine_queue_key(c64_machine* m, uint32_t row, uint32_t col, bool pressed)
{
	c64_queued_key key;
	if (row > 7 || col > 7)
	{
		return;
	}
	key.row = (uint8_t)row;
	key.col = (uint8_t)col;
	key.pressed = pressed;
	push_key(m, key);
}

void c64_machine_flush_keys(c64_machine* m)
{
	flush_keys(m);
}

void c64_machine_clear_keys(c64_machine* m)
{
	clear_keys(m);
}

bool c64_machine_key_held(const c64_machine* m, uint32_t row, uint32_t col)
{
	if (row > 7 || col > 7)
	{
		return false;
	}
	return (m->st.key_matrix[row] & (1u << col)) == 0;
}

void c64_machine_press_restore(c64_machine* m)
{
	c64_queued_key key;
	key.row = C64_RESTORE_ROW;
	key.col = 0;
	key.pressed = true;
	push_key(m, key);
}

void c64_machine_set_joystick(c64_machine* m, uint32_t port, uint8_t pressed)
{
	/* The CIA reads the lines active low. */
	const uint8_t lines = (uint8_t)~(uint32_t)(pressed & 0x1F);
	if (port == 1)
	{
		m->st.joystick1 = lines;
	}
	else if (port == 2)
	{
		m->st.joystick2 = lines;
	}
}

uint8_t c64_machine_joystick(const c64_machine* m, uint32_t port)
{
	uint8_t lines = 0xFF;
	if (port == 1)
	{
		lines = m->st.joystick1;
	}
	else if (port == 2)
	{
		lines = m->st.joystick2;
	}
	return (uint8_t)(~(uint32_t)lines & 0x1F);
}
