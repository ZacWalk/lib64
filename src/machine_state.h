#pragma once

// lib64 by Zac Walker
//
// The machine behind lib64::machine, as plain data: memory banking through $01,
// the 6502 memory bus, the CIA timers, keyboard matrix and joysticks, and the
// CPU, VIC-II, SID, cartridge, drive and tune player they work with. Internal:
// lib64's sources and its test suite include it, a host never does.

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "cartridge.h"
#include "lib64/debug.h"
#include "lib64/machine.h"
#include "sid.h"
#include "vic.h"

// The ROM images in src/rom-*.cpp, which are kept byte for byte as they were
// dumped, global names and all.
extern uint8_t rom_kernal[8192];
extern uint8_t rom_basic[8192];
extern uint8_t rom_chars[4096];

namespace lib64
{

	constexpr uint8_t FLAG_CARRY = 0x01;
	constexpr uint8_t FLAG_ZERO = 0x02;
	constexpr uint8_t FLAG_INTERRUPT = 0x04;
	constexpr uint8_t FLAG_DECIMAL = 0x08;
	constexpr uint8_t FLAG_BREAK = 0x10;
	constexpr uint8_t FLAG_CONSTANT = 0x20;
	constexpr uint8_t FLAG_OVERFLOW = 0x40;
	constexpr uint8_t FLAG_SIGN = 0x80;

	// Memory map https://sta.c64.org/cbm64mem.html
	// Kernal disasm https://www.pagetable.com/c64ref/c64disasm/

	constexpr uint32_t mem_length_of_keyboard_buffer = 0x00C6; // 0: Buffer is empty.1-10: Buffer length.
	constexpr uint32_t mem_keyboard_buffer = 0x0277;           // Keyboard buffer (10 bytes)
	constexpr uint32_t text_video_mem_offset = 1024;

	struct CPUSTATUS
	{
		uint16_t pc;
		uint8_t sp;
		uint8_t a;
		uint8_t x;
		uint8_t y;
		uint8_t status;

		void set_carry() { status |= FLAG_CARRY; }
		void clear_carry() { status &= (~FLAG_CARRY); }
		void set_zero() { status |= FLAG_ZERO; }
		void clear_zero() { status &= (~FLAG_ZERO); }
		void set_interrupt() { status |= FLAG_INTERRUPT; }
		void clear_interrupt() { status &= (~FLAG_INTERRUPT); }
		void set_decimal() { status |= FLAG_DECIMAL; }
		void clear_decimal() { status &= (~FLAG_DECIMAL); }
		void set_overflow() { status |= FLAG_OVERFLOW; }
		void clear_overflow() { status &= (~FLAG_OVERFLOW); }
		void set_sign() { status |= FLAG_SIGN; }
		void clear_sign() { status &= (~FLAG_SIGN); }

		void calc_zero(const uint16_t n)
		{
			if ((n) & 0x00FF) clear_zero();
			else set_zero();
		}

		void calc_sign(const uint16_t n)
		{
			if ((n) & 0x0080) set_sign();
			else clear_sign();
		}

		void calc_carry(const uint16_t n)
		{
			if ((n) & 0xFF00) set_carry();
			else clear_carry();
		}

		void calc_overflow(const uint16_t n, const uint16_t m, const uint16_t o)
		{
			if (((n) ^ static_cast<uint16_t>(m)) & ((n) ^ (o)) & 0x0080) set_overflow();
			else clear_overflow();
		}
	};

	// A MOS 6526 (CIA) timer/interrupt block. Both CIA1 (IRQ source) and CIA2 (NMI
	// source) share this state; the only difference is which CPU interrupt line an
	// underflow drives, handled by the owner in step_hardware.
	struct cia_chip
	{
		// Timer A
		uint16_t timer_a_latch = 0xFFFF;
		int32_t timer_a_counter = 0xFFFF; // signed so underflow (<= 0) is detectable
		bool timer_a_running = false;
		bool timer_a_int_enabled = false; // ICR bit 0 (IRQ for CIA1, NMI for CIA2)
		// Timer B
		uint16_t timer_b_latch = 0xFFFF;
		int32_t timer_b_counter = 0xFFFF;
		bool timer_b_running = false;
		bool timer_b_int_enabled = false; // ICR bit 1
		// Control registers (force-load strobe bit 4 is not stored)
		uint8_t cra = 0;
		uint8_t crb = 0;
		// Interrupt state
		uint8_t icr_data = 0; // interrupt flags; bit 7 = "an enabled interrupt fired"
		uint8_t icr_mask = 0; // interrupt enable mask
		bool nmi_line = true; // CIA2 only: NMI line level (true = high/inactive)
		// The registers that are plain storage, as last written: the port latches
		// and data direction registers at 0-3 and the serial data register at $C.
		uint8_t regs[16] = {};
		// Time of day, in BCD: tenths, seconds, minutes, hours (bit 7 = PM). It
		// counts the 50 Hz mains, dividing by 5 or 6 as CRA bit 7 says. Writing the
		// hours stops it until the tenths are written; reading the hours freezes the
		// read-out until the tenths are read. It is stopped from reset.
		uint8_t tod[4] = {0, 0, 0, 0x01};
		uint8_t tod_alarm[4] = {};
		uint8_t tod_latch[4] = {};
		bool tod_latched = false;
		bool tod_running = false;
		int32_t tod_cycles = 0; // toward the next mains tick
		uint8_t tod_ticks = 0;  // mains ticks toward the next tenth
	};

	// VIC-II register file plus raster / interrupt state. Full framebuffer
	// rendering lives in vic.cpp; this block tracks the raster position, the
	// raster-compare interrupt, the bad lines and the counters they drive, and
	// the sprites' DMA, as tick_vic steps them through each line.
	struct vic_chip
	{
		uint8_t regs[0x40] = {};     // $D000-$D03F as written; read_vic applies read semantics
		uint16_t raster_compare = 0; // raster line that raises the raster IRQ
		uint8_t irq_enable = 0;      // $D01A interrupt enable mask
		uint8_t irq_status = 0;      // $D019 interrupt status (bit 7 = active)
		int32_t raster_line = 0;     // current raster line (0 .. RASTER_LINES_PER_FRAME-1)
		int32_t line_cycle = 0;      // cycle position within the current raster line
		bool bad_lines = false;      // DEN was set on raster $30, so this frame has bad lines
		bool raster_matched = false; // the compare matches this line and has raised its interrupt

		// The character display: VC, VCBASE and RC count the video matrix and the
		// pixel rows as the bad lines direct them, and the 40 cells a bad line
		// fetched are drawn until the next one (vic.cpp).
		bool bad_line = false; // this line is one, as decided where the fetches begin
		bool display = false;  // display state; idle state draws the byte at $3FFF
		uint16_t vc = 0;
		uint16_t vcbase = 0;
		uint8_t rc = 0;
		uint8_t matrix[40] = {};        // screen codes
		uint8_t matrix_colour[40] = {}; // colour RAM nybbles

		// The sprites, a bit each: DMA fetching their data, shown on the line being
		// drawn, and the flip-flop that holds an expanded sprite's row for two lines.
		uint8_t sprite_dma = 0;
		uint8_t sprite_shown = 0;
		uint8_t sprite_advance = 0;
		uint8_t sprite_mc[8] = {};
		uint8_t sprite_mcbase[8] = {};
		uint8_t sprite_data[8][3] = {}; // the row each one shows on the line being drawn
		// The sprites still to fetch their row for the next line, each in its own
		// cycles, and the cycles their fetches still take the bus for, bit k the
		// k-th from where sprite DMA is decided (tick_vic).
		uint8_t sprite_fetch = 0;
		uint32_t sprite_bus = 0;

		// CPU writes made in an instruction's last cycle, which tick_vic applies
		// as it reaches that cycle: delay counts the cycles still to come.
		struct pending_write
		{
			int32_t delay;
			uint8_t reg;
			uint8_t value;
		};
		pending_write pending[4] = {};
		int pending_count = 0;
	};

	// The on-screen front end for a playing PSID/RSID tune: the tune's metadata,
	// the sub-tune list and the level meters are painted into the emulated text
	// screen once per exec(), and the number keys and X are read straight from the
	// keyboard matrix. Everything here is host independent — a host only has to
	// feed keys and show the frame buffer, exactly as for any other program.
	struct sid_player_state
	{
		bool active = false;
		std::vector<uint8_t> file; // the tune image, so another sub-tune can be started
		char title[33] = {};
		char author[33] = {};
		char released[33] = {};
		bool chip_8580 = false;    // the SID model the header asks for
		bool timed_by_cia = false; // play routine driven by a CIA timer, not the raster
		int songs = 1;
		int song = 1; // 1-based, the sub-tune now playing
		uint16_t screen_base = 0x0400;
		int64_t start_ticks = 0; // clock_ticks when this sub-tune started
		uint32_t clock_hz = 985248;
		uint8_t prev_keys[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
		uint8_t peak[3] = {}; // decaying peak-hold marker per voice
	};

	struct machine_state;

	// Debugger, watchpoint, trace ring buffer and cycle profiler state owned by
	// machine::impl (kept outside machine_state so save/restore snapshots never
	// disturb active breakpoints or profiler configuration).
	struct debug_controller
	{
		std::array<uint8_t, 8192> bp_bits{}; // 1 bit per 64 KiB address
		uint64_t wp_read_pages[4] = {};      // 1 bit per 256-byte page
		uint64_t wp_write_pages[4] = {};     // 1 bit per 256-byte page
		bool has_breakpoints = false;
		bool has_read_watch = false;
		bool has_write_watch = false;
		bool break_on_brk = false;
		bool break_on_jam = true;
		bool trace_enabled = false;
		bool profiling = false;

		int next_id = 1;
		std::vector<breakpoint> breakpoints;
		std::vector<watchpoint> watchpoints;

		// Flight-recorder ring buffer of recently executed instructions.
		std::vector<trace_entry> trace_ring;
		size_t trace_head = 0;
		size_t trace_count = 0;

		// Cycle profiler accumulators.
		profile_data profile;
		int irq_depth = 0;
		int64_t irq_start_cycles = 0;
		bool span_running = false;
		int64_t span_start_cycles = 0;

		// Per-instruction transient state during debug-enabled execution.
		int32_t imm_addr = -1;
		uint16_t current_pc = 0;
		bool wp_triggered = false;
		debug_event pending_event{};

		bool needs_debug_exec() const noexcept
		{
			return has_breakpoints || has_read_watch || has_write_watch || break_on_brk || trace_enabled || profiling;
		}

		bool has_traps() const noexcept
		{
			return has_breakpoints || has_read_watch || has_write_watch || break_on_brk || break_on_jam;
		}

		void rebuild_masks() noexcept;
		void on_read(const machine_state* s, uint16_t addr, uint8_t value) noexcept;
		void on_write(const machine_state* s, uint16_t addr, uint8_t old_val, uint8_t new_val) noexcept;
		void record_trace(const machine_state* s, uint16_t pc) noexcept;
	};

	struct machine_state
	{
		static constexpr size_t RAM_SIZE = 1024 * 64;

		// 6502 CPU registers
		CPUSTATUS cpu;
		bool cpu_halted = false; // set on illegal JAM opcode; cleared on reset / set_registers
		// Non-owning pointer to machine::impl's debug_controller while debug hooks
		// are active (nullptr on the normal fast path).
		debug_controller* debugger = nullptr;

		// helper variables
		int64_t instruction_count = 0; // keep track of total instructions executed
		int64_t clock_ticks = 0;
		uint8_t penalty_addr = 0; // set by indexed addressing when a page is crossed
		// Cycles from the start of the instruction executing to its last, where it
		// reads or writes its operand; 0 between instructions. A VIC register
		// access is timed by it, as the chip has not yet run those cycles.
		int32_t bus_delay = 0;
		// When true the machine behaves as a bare 6502 + flat 64K RAM (no banking,
		// no I/O, no processor port at $00/$01). Used for headless CPU test vectors
		// such as Klaus Dormann's 6502 functional test.
		bool raw_ram = false;

		uint8_t RAM[RAM_SIZE];
		// Colour RAM, $D800-$DBFF: 1 KB of 4-bit cells, apart from the RAM beneath.
		// The I/O registers have their own storage too (vic_chip, cia_chip, sid_regs),
		// so a program keeping data under $D000-$DFFF never disturbs the chips.
		uint8_t color_ram[0x400];

		// --- Memory banking (driven by the processor port at $0001) -------------
		// Per-page (256-byte) source tables. read_map: 0=RAM, 1=BASIC, 2=KERNAL,
		// 3=CHAR ROM, 4=I/O, 5=cart ROML, 6=cart ROMH. write_map: 0=RAM, 1=I/O.
		uint8_t read_map[256] = {};
		uint8_t write_map[256] = {};
		bool is_basic_on = true;
		bool is_kernal_on = true;
		bool is_io_on = true;
		bool is_char_on = false;
		// Configuration the page tables were last built for; update_memory_map() is on
		// hot paths (every $00/$01 and $DE00-$DFFF access) so it early-outs on a match.
		uint32_t memory_map_key = 0xFFFFFFFF;

		// --- CPU interrupt lines ------------------------------------------------
		bool irq_pending = false; // level-triggered: asserted while any IRQ source active
		bool nmi_pending = false; // edge-triggered: set on the high->low NMI transition
		bool ext_irq = false;     // the expansion port's IRQ line (machine::irq), released when taken

		// --- Chips --------------------------------------------------------------
		cia_chip cia1;  // keyboard / joystick / system 60 Hz IRQ timer
		cia_chip cia2;  // VIC bank select / NMI timer
		vic_chip vic;   // raster + raster interrupt
		sid_chip sid;   // MOS6581/8580 sound chip
		cartridge cart; // optional .CRT cartridge (ROML/ROMH + bank switching)
		// The SID registers are write-only, so keep the last value written to each
		// for monitors to display, and count the writes so a monitor can show which
		// registers a tune is driving. The counts run for the machine's lifetime.
		uint8_t sid_regs[32] = {};
		uint32_t sid_writes[32] = {};

		// --- Disk drive (device 8) ----------------------------------------------
		// A mounted .d64/.d71/.d81 image, empty when the drive is empty. It survives
		// reset, exactly as a disk left in a real drive does.
		std::vector<uint8_t> disk;

		// --- SID tune front end -------------------------------------------------
		// Only meaningful while a .sid tune is playing; reset() clears it.
		sid_player_state sid_player;

		// --- Autostart ------------------------------------------------------------
		// PETSCII waiting to be typed, fed into the KERNAL's keyboard buffer a line
		// at a time whenever the screen editor waits for a key, and a program
		// waiting to be put in RAM before the first of it. Text not taken by
		// typing_deadline is dropped. reset() clears both.
		std::vector<uint8_t> typing;
		std::vector<uint8_t> pending_prg;
		int64_t typing_deadline = 0;
		// The entry autostart_disk starts, by its name as the directory stores it,
		// for the LOAD it types to read: the typed name loses what cannot be typed,
		// and a drive takes its '*' and '?' as a pattern another file may match
		// first. That LOAD takes it; reset() and a change of disk clear it.
		std::vector<uint8_t> autostart_entry;
		// The CPU has reached the screen editor's wait for a key ($E5CD).
		void editor_waiting();

		// --- Input --------------------------------------------------------------
		uint8_t joystick1 = 0xFF; // CIA1 Port B ($DC01), bits active low
		uint8_t joystick2 = 0xFF; // CIA1 Port A ($DC00), bits active low
		// C64 keyboard matrix: 8 rows (PA0-PA7) x 8 columns (PB0-PB7). A pressed key
		// clears its column bit (active low); 0xFF rows = nothing pressed. The kernal
		// (and games) scan it through CIA1 Port A/Port B.
		uint8_t key_matrix[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

		// --- Video output -------------------------------------------------------
		// Packed-RGB frame buffer filled by the VIC-II renderer, one raster line at
		// a time as the CPU runs (only when render_enabled). The app blits this.
		uint32_t framebuffer[VIC_FB_WIDTH * VIC_FB_HEIGHT] = {};
		int8_t sprite_collision[VIC_FB_WIDTH] = {}; // scratch buffer for sprite collisions
		uint8_t fg_mask[VIC_FB_WIDTH] = {};         // per-scanline foreground flags (sprite-bg collision)
		bool render_enabled = false;

		// --- Audio output -------------------------------------------------------
		// When enabled, SID register writes are timestamped so generate_audio() can
		// replay them at cycle accuracy; when disabled they apply immediately and no
		// audio is produced (keeping exec() cheap for headless/text use).
		bool audio_enabled = false;

		machine_state()
		{
			std::memset(RAM, 0, RAM_SIZE);
			std::memset(color_ram, 0, sizeof(color_ram));
			reset();
		}

		// Memory bus (implements C64 banking + I/O dispatch); defined in machine.cpp.
		uint8_t ram_read_fetch(uint16_t address);
		uint8_t ram_read(uint16_t address);
		void ram_write(uint16_t address, uint8_t value);

		void reset();
		void update_memory_map();

		// I/O register handlers.
		uint8_t read_vic(uint16_t address);
		// A write to a VIC register, applied at once; vic_bus_write is the CPU's,
		// which waits for the cycle the instruction makes it in.
		void write_vic(uint16_t address, uint8_t value);
		void vic_bus_write(uint16_t address, uint8_t value);
		uint8_t read_cia1(uint16_t address);
		void write_cia1(uint16_t address, uint8_t value);
		uint8_t read_cia2(uint16_t address);
		void write_cia2(uint16_t address, uint8_t value);
		uint8_t sid_read(uint16_t reg);
		void sid_write(uint16_t reg, uint8_t value);

		// Interrupt line aggregation.
		void update_vic_irq();
		void update_irq_line();
		void update_nmi();
		// Raises the raster interrupt when the compare comes to match the line, as
		// the line begins or the compare is written, once for each line.
		void check_raster_compare();

		// Per-instruction hardware clocking (advances CIA timers + VIC raster).
		// tick_vic answers the cycles the VIC took the bus for in that span - bad
		// lines and sprite fetches - which step_hardware charges to the CPU.
		void tick_cia(cia_chip& c, int32_t cycles, bool is_cia2);
		void tick_tod(cia_chip& c, int32_t cycles, bool is_cia2);
		int32_t tick_vic(int32_t cycles);
		void step_hardware(int32_t cycles);
		uint8_t read_tod(cia_chip& c, int reg);
		void write_tod(cia_chip& c, int reg, uint8_t value);

		// Service the KERNAL LOAD routine from the mounted disk image and return
		// through a simulated RTS. Returns false when the request is not ours (no
		// disk, not device 8, a verify, or no filename), leaving the ROM to run.
		bool kernal_load();
	};

	// The state behind a machine, for lib64's own sources and its test suite, which
	// drive the chips directly. A host cannot name it: this header is not public.
	namespace detail
	{
		struct machine_access
		{
			static machine_state& state(machine& m) noexcept;
			static const machine_state& state(const machine& m) noexcept;
		};
	}

}
