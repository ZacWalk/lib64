/* lib64 by Zac Walker
 *
 * What a monitor and a debugger see: the disassembler, which shares the CPU's length table, the debug snapshot that
 * perturbs nothing, and the traps, trace, stepping, profiler and snapshots on one program.
 */

#include "c64_test.h"

#include "opcodes.h"

#include <string.h>

/* The disassembler and the CPU share one length table; were they to disagree, a listing holding an undocumented opcode
   would fall out of step with the code that runs. */
static void test_opcode_lengths_match_cpu(dd_test* t)
{
	bool all_match = true;
	for (uint32_t op = 0; op < 256; ++op)
	{
		c64_machine* m;
		if (strcmp(c64_opcodes[op].name, "UNDEFINED") != 0 || c64_opcodes[op].length == 0)
		{
			continue; /* a documented opcode, or a JAM: the CPU deliberately spins */
		}
		m = c64_test_machine(t);
		if (m == NULL)
		{
			return;
		}
		m->st.raw_ram = true;
		m->st.cpu.pc = 0x1000;
		m->st.RAM[0x1000] = (uint8_t)op;
		c64_machine_exec(m, 1);
		all_match = all_match && m->st.cpu.pc == 0x1000 + c64_opcodes[op].length;
		c64_test_free(t, m);
	}
	(void)dd_test_expect(t, all_match, "undocumented opcodes advance the PC by their table length", __FILE__, __LINE__);
}

typedef struct disassembly_case
{
	uint8_t bytes[3];
	const char* text;
} disassembly_case;

/* Every addressing mode, formatted the way a 6502 monitor prints it. */
static void test_disassembles_every_mode(dd_test* t)
{
	static const disassembly_case cases[] = {
		{{0xEA, 0x00, 0x00}, "NOP"},         {{0x0A, 0x00, 0x00}, "ASL A"},
		{{0xA9, 0x42, 0x00}, "LDA #$42"},    {{0xA5, 0xFB, 0x00}, "LDA $FB"},
		{{0xB5, 0xFB, 0x00}, "LDA $FB,X"},   {{0xAD, 0x34, 0x12}, "LDA $1234"},
		{{0xBD, 0x34, 0x12}, "LDA $1234,X"}, {{0xB9, 0x34, 0x12}, "LDA $1234,Y"},
		{{0x6C, 0x14, 0x03}, "JMP ($0314)"}, {{0xA1, 0xFB, 0x00}, "LDA ($FB,X)"},
		{{0xB1, 0xFB, 0x00}, "LDA ($FB),Y"}, {{0xD0, 0xFE, 0x00}, "BNE $1000"}, /* relative, from $1000 */
	};
	bool all_match = true;
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
	{
		uint8_t text[20];
		memset(text, 0, sizeof text);
		(void)c64_disassemble(0x1000, dd_view_u8_make(cases[i].bytes, 3), dd_slice_u8_make(text, sizeof text));
		all_match = all_match && strcmp((const char*)text, cases[i].text) == 0;
	}
	(void)dd_test_expect(t, all_match, "disassembles every addressing mode", __FILE__, __LINE__);
	DD_EXPECT_EQ_U64(t, 3, c64_disassemble(0x1000, dd_view_u8_make(cases[5].bytes, 3), dd_slice_u8_make(NULL, 0)));
}

/* A capture of a running machine lines its disassembly window up on the PC and disturbs no I/O register. */
static void test_snapshot_perturbs_nothing(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_debug_snapshot snapshot;
	uint8_t before;
	if (m == NULL)
	{
		return;
	}
	c64_machine_exec(m, 3000000);
	before = m->st.cia1.icr_data;
	memset(&snapshot, 0, sizeof snapshot);
	c64_machine_capture_debug(m, &snapshot);
	(void)dd_test_expect(t, snapshot.pc == m->st.cpu.pc, "debug snapshot reports the PC", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     snapshot.disassembly_count == C64_DISASSEMBLY_LINES &&
	                         snapshot.disassembly[snapshot.current].address == snapshot.pc,
	                     "disassembly window lands on the PC", __FILE__, __LINE__);
	(void)dd_test_expect(t, m->st.cia1.icr_data == before, "debug snapshot leaves latched I/O untouched", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static c64_debug_snapshot debug_snapshot(const c64_machine* m)
{
	c64_debug_snapshot s;
	memset(&s, 0, sizeof s);
	c64_machine_capture_debug(m, &s);
	return s;
}

static uint16_t symbol_address(const c64_assembly* a, const char* name)
{
	const c64_assembler_symbol_list symbols = c64_assembly_symbols(a);
	for (size_t i = 0; i < symbols.len; ++i)
	{
		if (c64_test_string_is(dd_block_string(&a->block, symbols.p[i].name), name))
		{
			return symbols.p[i].address;
		}
	}
	return 0;
}

static c64_cpu_registers registers_at(uint16_t pc)
{
	c64_cpu_registers r;
	r.pc = pc;
	r.a = 0;
	r.x = 0;
	r.y = 0;
	r.sp = 0xFF;
	r.status = 0x24;
	return r;
}

/* Multi-space peek and poke, the sprite snapshot, breakpoints, watchpoints, stepping, the trace, the profiler and
   snapshots, on one program. */
static void test_debugger(dd_test* t)
{
	static const char source[] = "  ORG $0810\n"
								 "start:\n"
								 "  LDA #$01\n"
								 "  STA $0050\n"
								 "  JSR helper\n"
								 "after_jsr:\n"
								 "  STA $0051\n"
								 "  LDA #$02\n"
								 "  STA $0050\n"
								 "  BRK\n"
								 "helper:\n"
								 "  CLC\n"
								 "  ADC #$09\n"
								 "  RTS\n";
	const c64_assembly* prog = c64_test_assemble(t, source, NULL);
	c64_machine* m = c64_test_machine(t);
	c64_machine* m2 = c64_test_machine(t);
	c64_test_bytes saved = {NULL, 0};
	c64_debug_snapshot snap;
	c64_debug_event ev_bp;
	c64_debug_event ev_out;
	c64_debug_event ev_wp;
	c64_debug_event ev_brk;
	c64_debug_event ev_jam;
	c64_debug_event ev_r;
	c64_profile_data prof;
	uint64_t* cycles = NULL;
	uint64_t* hits = NULL;
	uint16_t after_jsr;
	uint16_t helper;
	uint32_t bp_id = 0;
	uint32_t wp_id = 0;
	size_t written = 0;
	if (prog == NULL || m == NULL || m2 == NULL)
	{
		c64_test_assembly_free(t, prog);
		c64_test_free(t, m);
		c64_test_free(t, m2);
		return;
	}
	m->st.raw_ram = true;
	c64_machine_load_ram(m, prog->origin, c64_assembly_bytes(prog));
	c64_machine_set_registers(m, registers_at(prog->origin));

	/* Colour RAM and the VIC's sprite registers, poked and read back. */
	c64_machine_poke(m, C64_MEMORY_COLOR, 0x0005, 0x07);
	c64_machine_poke(m, C64_MEMORY_VIC, 0x00, 0x40); /* sprite 0's X */
	c64_machine_poke(m, C64_MEMORY_VIC, 0x10, 0x01); /* its X MSB: $140 */
	c64_machine_poke(m, C64_MEMORY_VIC, 0x01, 0x80); /* its Y */
	c64_machine_poke(m, C64_MEMORY_VIC, 0x15, 0x01); /* enabled */
	c64_machine_poke(m, C64_MEMORY_VIC, 0x27, 0x0E); /* its colour */
	snap = debug_snapshot(m);
	(void)dd_test_expect(t,
	                     c64_machine_peek_space(m, C64_MEMORY_COLOR, 0x0005) == 0x07 && snap.sprites[0].enabled &&
	                         snap.sprites[0].x == 0x140 && snap.sprites[0].y == 0x80 && snap.sprites[0].color == 0x0E,
	                     "debug: multi-space colour poke/peek and 9-bit VIC sprite snapshot", __FILE__, __LINE__);

	/* A snapshot before stepping. */
	saved = c64_test_bytes_alloc(t, c64_machine_snapshot_size(m));
	if (saved.p == NULL || !DD_EXPECT_OK(t, c64_machine_save(m, dd_slice_u8_make(saved.p, saved.len), &written)))
	{
		c64_test_bytes_free(t, &saved);
		c64_test_assembly_free(t, prog);
		c64_test_free(t, m);
		c64_test_free(t, m2);
		return;
	}

	/* A breakpoint, the trace, step over, step out, a watchpoint and break on BRK. */
	DD_EXPECT_OK(t, c64_machine_set_trace_enabled(m, true, 64));
	after_jsr = symbol_address(prog, "AFTER_JSR");
	helper = symbol_address(prog, "HELPER");
	DD_EXPECT_OK(t, c64_machine_add_breakpoint(m, helper, false, 0, &bp_id));
	DD_EXPECT_OK(t, c64_machine_add_watchpoint(m, 0x0050, 0x0050, C64_WATCH_CHANGE, true, 0x02, &wp_id));
	c64_machine_set_break_on_brk(m, true);

	/* Two instructions, LDA #$01 and STA $50; then stepping over JSR helper meets the breakpoint in helper first. */
	(void)c64_machine_step_instruction(m);
	(void)c64_machine_step_instruction(m);
	ev_bp = c64_machine_step_over(m, C64_PAL_CYCLES_PER_FRAME * 10);
	(void)dd_test_expect(t, ev_bp.reason == C64_STOP_BREAKPOINT && ev_bp.id == bp_id && ev_bp.pc == helper,
	                     "debug: breakpoint fires inside subroutine during step_over", __FILE__, __LINE__);

	/* Stepping out of helper returns to after_jsr with A $0A. */
	ev_out = c64_machine_step_out(m, C64_PAL_CYCLES_PER_FRAME * 10);
	(void)dd_test_expect(t,
	                     ev_out.reason == C64_STOP_STEP_DONE && c64_machine_registers(m).pc == after_jsr &&
	                         c64_machine_registers(m).a == 0x0A,
	                     "debug: step_out unwinds JSR cleanly to caller", __FILE__, __LINE__);

	/* Running on meets the change watchpoint as $50 goes from 1 to 2. */
	ev_wp = c64_machine_exec_debug(m, 1000, true);
	(void)dd_test_expect(t,
	                     ev_wp.reason == C64_STOP_WATCHPOINT && ev_wp.id == wp_id && ev_wp.address == 0x0050 &&
	                         ev_wp.old_value == 0x01 && ev_wp.new_value == 0x02,
	                     "debug: change watchpoint with value filter reports old and new values", __FILE__, __LINE__);

	/* And then break on BRK, just before the BRK. */
	ev_brk = c64_machine_exec_debug(m, 1000, true);
	(void)dd_test_expect(t,
	                     ev_brk.reason == C64_STOP_BRK && c64_machine_peek(m, ev_brk.pc) == 0x00 &&
	                         c64_machine_trace_count(m) != 0,
	                     "debug: break_on_brk stops before BRK and trace ring buffer records instructions", __FILE__,
	                     __LINE__);

	/* Restoring the snapshot resets the RAM and the PC and keeps the traps. */
	DD_EXPECT_OK(t, c64_machine_restore(m, c64_test_bytes_view(saved)));
	(void)dd_test_expect(t,
	                     c64_machine_registers(m).pc == prog->origin &&
	                         c64_machine_peek_space(m, C64_MEMORY_RAM, 0x0050) == 0x00 &&
	                         c64_machine_breakpoint_count(m) == 1,
	                     "debug: save_snapshot/restore_snapshot restores state without losing breakpoints", __FILE__,
	                     __LINE__);

	/* The JAM trap, the cycle profiler and run_to_raster. */
	c64_machine_clear_breakpoints(m);
	c64_machine_clear_watchpoints(m);
	c64_machine_set_break_on_brk(m, false);
	c64_machine_poke(m, C64_MEMORY_RAM, 0x0900, 0x02); /* JAM */
	c64_machine_set_registers(m, registers_at(0x0900));
	ev_jam = c64_machine_exec_debug(m, 100, true);
	(void)dd_test_expect(t, ev_jam.reason == C64_STOP_JAM && debug_snapshot(m).halted,
	                     "debug: JAM opcode sets halted and triggers jam trap", __FILE__, __LINE__);

	c64_machine_exec(m2, 3000000);
	DD_EXPECT_OK(t, c64_machine_start_profile(m2, false, 0, 0));
	ev_r = c64_machine_run_to_raster(m2, 120, C64_PAL_CYCLES_PER_FRAME * 2);
	cycles = (uint64_t*)dd_alloc(t->alloc, C64_PROFILE_PCS * sizeof(uint64_t));
	hits = (uint64_t*)dd_alloc(t->alloc, C64_PROFILE_PCS * sizeof(uint64_t));
	memset(&prof, 0, sizeof prof);
	if (DD_EXPECT(t, cycles != NULL && hits != NULL))
	{
		DD_EXPECT_OK(t, c64_machine_stop_profile(m2, (dd_slice_u64){cycles, C64_PROFILE_PCS},
		                                         (dd_slice_u64){hits, C64_PROFILE_PCS}, &prof));
		(void)dd_test_expect(t,
		                     ev_r.reason == C64_STOP_RASTER && debug_snapshot(m2).raster == 120 &&
		                         prof.total_cycles > 0 && prof.total_instructions > 0,
		                     "debug: run_to_raster lands on target scanline and profiler records cycles", __FILE__,
		                     __LINE__);
	}
	dd_free(t->alloc, cycles, C64_PROFILE_PCS * sizeof(uint64_t));
	dd_free(t->alloc, hits, C64_PROFILE_PCS * sizeof(uint64_t));
	c64_test_bytes_free(t, &saved);
	c64_test_assembly_free(t, prog);
	c64_test_free(t, m);
	c64_test_free(t, m2);
}

/* The tables are fixed: past them an add is DD_LIMIT, and a listing into too little room DD_TOO_SMALL. */
static void test_tables_and_lists(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_breakpoint breakpoints[2];
	c64_watchpoint watchpoints[1];
	c64_trace_entry trace[4];
	size_t count = 99;
	uint32_t id = 0;
	bool all_added = true;
	if (m == NULL)
	{
		return;
	}
	for (uint32_t i = 0; i < C64_MAX_BREAKPOINTS; ++i)
	{
		all_added = all_added && c64_machine_add_breakpoint(m, (uint16_t)i, false, 0, &id) == DD_OK;
	}
	(void)DD_EXPECT(t, all_added);
	DD_EXPECT_STATUS(t, DD_LIMIT, c64_machine_add_breakpoint(m, 0x1234, false, 0, &id));
	DD_EXPECT_EQ_U64(t, C64_MAX_BREAKPOINTS, c64_machine_breakpoint_count(m));
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_machine_breakpoints(m, (c64_slice_breakpoint){breakpoints, 2}, &count));
	c64_machine_clear_breakpoints(m);
	DD_EXPECT_OK(t, c64_machine_add_breakpoint(m, 0x0810, true, 2, &id));
	DD_EXPECT_OK(t, c64_machine_breakpoints(m, (c64_slice_breakpoint){breakpoints, 2}, &count));
	(void)DD_EXPECT(t, count == 1 && breakpoints[0].id == id && breakpoints[0].address == 0x0810 &&
	                       breakpoints[0].temporary && breakpoints[0].ignore_count == 2);
	(void)DD_EXPECT(t, c64_machine_remove_breakpoint(m, id) && !c64_machine_remove_breakpoint(m, id));

	DD_EXPECT_OK(t, c64_machine_add_watchpoint(m, 0x0400, 0x0300, C64_WATCH_WRITE, false, 0, &id));
	DD_EXPECT_OK(t, c64_machine_watchpoints(m, (c64_slice_watchpoint){watchpoints, 1}, &count));
	(void)DD_EXPECT(t, count == 1 && watchpoints[0].start == 0x0300 && watchpoints[0].end == 0x0400);
	(void)DD_EXPECT(t, c64_machine_remove_watchpoint(m, id) && c64_machine_watchpoint_count(m) == 0);

	DD_EXPECT_OK(t, c64_machine_set_trace_enabled(m, true, C64_TRACE_MAX_CAPACITY + 1)); /* held at the most */
	DD_EXPECT_OK(t, c64_machine_set_trace_enabled(m, true, C64_TRACE_MIN_CAPACITY));
	c64_machine_exec(m, 1000);
	(void)c64_machine_exec_debug(m, 1000, false);
	(void)DD_EXPECT(t, c64_machine_trace_count(m) == C64_TRACE_MIN_CAPACITY);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_machine_trace(m, (c64_slice_trace_entry){trace, 4}, &count));
	c64_machine_clear_trace(m);
	DD_EXPECT_EQ_U64(t, 0, c64_machine_trace_count(m));
	c64_test_free(t, m);
}

/* A machine made without a profiler or a trace ring has neither. */
static void test_without_profiler(dd_test* t)
{
	c64_config config = c64_test_config();
	c64_machine* m;
	c64_profile_data prof;
	uint64_t one[1];
	config.trace_capacity = 0;
	config.profiler = false;
	m = c64_test_machine_with(t, &config);
	if (m == NULL)
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_UNSUPPORTED, c64_machine_start_profile(m, false, 0, 0));
	DD_EXPECT_STATUS(t, DD_LIMIT, c64_machine_set_trace_enabled(m, true, C64_TRACE_MIN_CAPACITY));
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 c64_machine_stop_profile(m, (dd_slice_u64){one, 1}, (dd_slice_u64){one, 1}, &prof));
	c64_test_free(t, m);
}

/* A run of no cycles runs nothing, whether or not the debugger is watching. */
static void test_exec_nothing_under_debugger(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	int64_t before;
	if (m == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, c64_machine_set_trace_enabled(m, true, 64));
	before = m->st.clock_ticks;
	c64_machine_exec(m, 0);
	(void)dd_test_expect(t, m->st.clock_ticks == before && c64_machine_trace_count(m) == 0,
	                     "debug: exec of no cycles with the trace on runs nothing", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static const dd_test_case cases[] = {
	{"opcode_lengths_match_cpu", test_opcode_lengths_match_cpu},
	{"disassembles_every_mode", test_disassembles_every_mode},
	{"snapshot_perturbs_nothing", test_snapshot_perturbs_nothing},
	{"debugger", test_debugger},
	{"tables_and_lists", test_tables_and_lists},
	{"without_profiler", test_without_profiler},
	{"exec_nothing_under_debugger", test_exec_nothing_under_debugger},
};

const dd_test_suite c64_debug_suite = {"debug", cases, sizeof cases / sizeof cases[0]};
