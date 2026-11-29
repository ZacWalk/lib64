#pragma once

// lib64 by Zac Walker
//
// What a monitor or debug overlay shows of a running machine: the CPU, banking,
// VIC-II, CIA and SID state, and a disassembly window around the program
// counter, as lib64::machine::capture_debug (machine.h) takes them.
//
// Taking one perturbs nothing. Registers that latch or clear on a real read,
// such as CIA $DC0D and VIC $D019, are taken from the emulated chips rather
// than read through the bus.

#include <cstdint>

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

	struct debug_snapshot
	{
		// --- CPU ---------------------------------------------------------------
		std::uint16_t pc = 0;
		std::uint8_t a = 0, x = 0, y = 0, sp = 0, status = 0;
		std::int64_t cycles = 0, instructions = 0;
		bool irq_pending = false, nmi_pending = false;

		// --- Banking (the processor port at $01) --------------------------------
		std::uint8_t port = 0;
		bool basic_on = false, kernal_on = false, io_on = false, char_on = false;
		bool cart_inserted = false;

		// --- VIC-II -------------------------------------------------------------
		std::uint8_t ctrl1 = 0, ctrl2 = 0, mem_ptr = 0; // $D011, $D016, $D018
		std::uint8_t border = 0, background = 0;        // $D020, $D021
		std::uint16_t raster = 0, raster_compare = 0;
		std::uint8_t vic_irq_enable = 0, vic_irq_status = 0;
		std::uint8_t sprite_enable = 0, sprite_sprite_hit = 0, sprite_bg_hit = 0;
		std::uint16_t vic_bank = 0, screen_base = 0, char_base = 0, bitmap_base = 0;
		const char* mode = ""; // the graphics mode's name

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
}
