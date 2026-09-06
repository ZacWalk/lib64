#pragma once

// lib64 by Zac Walker
//
// What a monitor, debugger or profiler sees of a running machine: passive chip
// snapshots (CPU, banking, VIC-II with sprites, CIA, SID, vectors and
// disassembly), execution traps (breakpoints, memory watchpoints, BRK/JAM),
// an instruction trace ring buffer, and a cycle profiler.
//
// Taking a debug_snapshot perturbs nothing. Registers that latch or clear on a
// real read, such as CIA $DC0D and VIC $D019/$D01E/$D01F, are taken from the
// emulated chips rather than read through the bus.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace lib64
{
	inline constexpr int disassembly_lines = 12;

	struct disassembly_line
	{
		std::uint16_t address = 0;
		std::uint8_t length = 1; // 1-3
		std::uint8_t bytes[3] = {};
		char text[20] = {}; // such as "LDA ($FB),Y"
	};

	struct sprite_snapshot
	{
		std::uint16_t x = 0;      // 9-bit X ($D000+2i plus bit i of $D010)
		std::uint8_t y = 0;       // $D001+2i
		std::uint8_t pointer = 0; // byte at screen_base + $03F8 + i (in VIC RAM)
		std::uint8_t color = 0;   // $D027+i (low 4 bits)
		bool enabled = false;
		bool multicolor = false;
		bool expand_x = false;
		bool expand_y = false;
		bool behind_bg = false;
	};

	struct debug_snapshot
	{
		// --- CPU ---------------------------------------------------------------
		std::uint16_t pc = 0;
		std::uint8_t a = 0, x = 0, y = 0, sp = 0, status = 0;
		std::int64_t cycles = 0, instructions = 0;
		bool irq_pending = false, nmi_pending = false;
		bool halted = false; // true after executing an illegal JAM opcode

		// --- Banking (the processor port at $01) --------------------------------
		std::uint8_t port = 0;
		bool basic_on = false, kernal_on = false, io_on = false, char_on = false;
		bool cart_inserted = false;

		// --- Interrupt vectors (passive peek of RAM) ----------------------------
		std::uint16_t irq_vector = 0;    // KERNAL IRQ vector at $0314/$0315
		std::uint16_t nmi_vector = 0;    // KERNAL NMI vector at $0318/$0319
		std::uint16_t hw_irq_vector = 0; // hardware IRQ vector in RAM at $FFFE/$FFFF
		std::uint16_t hw_nmi_vector = 0; // hardware NMI vector in RAM at $FFFA/$FFFB

		// --- VIC-II -------------------------------------------------------------
		std::uint8_t ctrl1 = 0, ctrl2 = 0, mem_ptr = 0; // $D011, $D016, $D018
		std::uint8_t border = 0, background = 0;        // $D020, $D021
		std::uint8_t bg_colors[3] = {};                 // $D022-$D024 (low 4 bits)
		std::uint8_t sprite_mc[2] = {};                 // $D025-$D026 (low 4 bits)
		std::uint16_t raster = 0, raster_compare = 0;
		std::uint8_t vic_irq_enable = 0, vic_irq_status = 0;
		std::uint8_t sprite_enable = 0, sprite_sprite_hit = 0, sprite_bg_hit = 0;
		std::uint16_t vic_bank = 0, screen_base = 0, char_base = 0, bitmap_base = 0;
		const char* mode = ""; // the graphics mode's name
		sprite_snapshot sprites[8] = {};

		// --- CIA1 and CIA2 ------------------------------------------------------
		// Index 0 is CIA1's timer A, 1 its timer B, 2 CIA2's timer A, 3 its timer B.
		std::uint16_t timer[4] = {};
		std::uint8_t timer_ctrl[4] = {};
		bool timer_running[4] = {};
		std::uint8_t cia_icr[2] = {}, cia_mask[2] = {};

		// --- SID ----------------------------------------------------------------
		// The last value written to each write-only register ($D400-$D41E), and
		// each voice's live envelope level, which is what says whether it sounds.
		std::uint8_t sid[32] = {};
		std::uint8_t sid_env[3] = {};

		// --- Disassembly window -------------------------------------------------
		disassembly_line disassembly[disassembly_lines];
		int disassembly_count = 0;
		int current = 0; // the index in disassembly of the line at pc
	};

	// Which address space peek/poke targets.
	enum class memory_space : std::uint8_t
	{
		cpu,   // through current $01 banking (I/O returns RAM beneath on peek, side-effect free)
		ram,   // raw 64 KiB physical RAM (sees RAM beneath ROMs and I/O)
		color, // 1 KiB VIC-II colour RAM ($0000-$03FF or $D800-$DBFF)
		vic,   // 64 VIC-II registers ($00-$3F, passive on peek without clearing latches)
		cia1,  // 16 CIA1 registers ($00-$0F, passive on peek without clearing ICR)
		cia2,  // 16 CIA2 registers ($00-$0F, passive on peek without clearing ICR)
		sid,   // 32 SID write-shadow registers ($00-$1F)
	};

	struct cpu_registers
	{
		std::uint16_t pc = 0;
		std::uint8_t a = 0, x = 0, y = 0, sp = 0, status = 0;
	};

	// Bitmask of accesses that trip a memory watchpoint.
	namespace watch_kind
	{
		inline constexpr std::uint8_t read = 0x01;
		inline constexpr std::uint8_t write = 0x02;
		inline constexpr std::uint8_t change = 0x04; // fires on write only when new_value != old_value
	}

	enum class stop_reason : std::uint8_t
	{
		none = 0,    // completed the requested step, frames or cycles
		breakpoint,  // PC hit an execution breakpoint
		watchpoint,  // memory access hit a watchpoint
		brk,         // reached BRK ($00) with break_on_brk enabled
		jam,         // executed an illegal JAM opcode (CPU halted)
		raster,      // reached the requested raster line
		step_done,   // step_over or step_out reached its target
		cycle_limit, // hit the safety cycle cap during step_over, step_out or run_to_raster
	};

	struct debug_event
	{
		stop_reason reason = stop_reason::none;
		int id = 0; // breakpoint or watchpoint id when applicable
		std::uint16_t pc = 0;
		std::uint16_t address = 0; // accessed address for watchpoint
		std::uint8_t old_value = 0;
		std::uint8_t new_value = 0;
		bool is_write = false;
		std::uint16_t raster = 0;
		std::int64_t cycles = 0;

		bool stopped() const noexcept { return reason != stop_reason::none; }
	};

	struct breakpoint
	{
		int id = 0;
		std::uint16_t address = 0;
		bool enabled = true;
		bool temporary = false; // auto-removed when hit
		int ignore_count = 0;   // skip this many hits before stopping
		int hits = 0;
	};

	struct watchpoint
	{
		int id = 0;
		std::uint16_t start = 0; // inclusive
		std::uint16_t end = 0;   // inclusive
		std::uint8_t kind = 0;   // watch_kind bitmask
		bool enabled = true;
		std::optional<std::uint8_t> match_value; // fire only when value equals this
		int hits = 0;
	};

	struct trace_entry
	{
		std::uint16_t pc = 0;
		std::uint8_t bytes[3] = {};
		std::uint8_t length = 1;
		std::uint8_t a = 0, x = 0, y = 0, sp = 0, status = 0;
		std::uint16_t raster = 0;
		std::int64_t cycles = 0;
	};

	struct span_profile
	{
		bool active = false;
		std::uint16_t start_pc = 0;
		std::uint16_t end_pc = 0;
		std::uint64_t count = 0;
		std::uint64_t total_cycles = 0;
		std::uint64_t min_cycles = 0;
		std::uint64_t max_cycles = 0;
		std::uint64_t over_budget = 0; // spans exceeding one PAL frame (19656 cycles)
	};

	struct profile_data
	{
		std::uint64_t total_cycles = 0;
		std::uint64_t total_instructions = 0;
		std::uint64_t irq_count = 0;
		std::uint64_t irq_cycles = 0;
		std::uint64_t max_irq_cycles = 0;
		std::uint64_t nmi_count = 0;
		std::vector<std::uint64_t> pc_cycles; // 65536 entries indexed by PC when captured
		std::vector<std::uint64_t> pc_hits;   // 65536 entries indexed by PC when captured
		span_profile span;
	};

	// Disassembles a single 6502 instruction at `address` from up to 3 bytes into
	// `out`, returning its length in bytes (1-3; 1 for a JAM opcode).
	int disassemble(std::uint16_t address, const std::uint8_t bytes[3], char* out, std::size_t out_size) noexcept;
}
