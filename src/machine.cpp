// lib64 by Zac Walker
//
// Core C64 machine implementation: reset, memory banking, the memory bus,
// CIA timers and keyboard, and the top-level exec/step orchestration that
// drives the CPU, VIC-II and SID each frame, behind lib64::machine.
//
// http://forum.arduino.cc/index.php?topic=193216.msg1793065#msg1793065

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "cpu.h"
#include "debug.h"
#include "lib64/keyboard.h"
#include "lib64/media.h"
#include "machine_state.h"
#include "opcodes.h"

using namespace lib64;

struct machine_snapshot::impl
{
	machine_state state;
};

// What lib64::machine holds: the machine's state, debugger/profiler hooks, and
// the key changes queued for the next exec(), which are host state rather than
// chip state.
struct machine::impl
{
	struct queued_key
	{
		uint8_t row;
		uint8_t col;
		bool pressed;
	};

	// More than any typist or paste could queue between two frames; past this a
	// host that has stopped calling exec() gets its changes applied at once.
	static constexpr size_t max_queued_keys = 512;
	static constexpr uint8_t restore_row = 0xFF; // a queued RESTORE press, not a matrix key

	machine_state state;
	debug_controller dbg;
	std::vector<queued_key> key_queue;

	void sync_debugger_ptr() noexcept { state.debugger = dbg.needs_debug_exec() ? &dbg : nullptr; }

	void set_key(int row, int col, bool pressed);
	void clear_keys();
	void push_key(const queued_key& key);
	void apply_key(const queued_key& key);
	void flush_keys();
	void apply_queued_keys();
};

void debug_controller::rebuild_masks() noexcept
{
	bp_bits.fill(0);
	has_breakpoints = false;
	for (const auto& bp : breakpoints)
	{
		if (!bp.enabled) continue;
		bp_bits[bp.address >> 3] |= static_cast<uint8_t>(1u << (bp.address & 7));
		has_breakpoints = true;
	}

	std::memset(wp_read_pages, 0, sizeof(wp_read_pages));
	std::memset(wp_write_pages, 0, sizeof(wp_write_pages));
	has_read_watch = false;
	has_write_watch = false;
	for (const auto& wp : watchpoints)
	{
		if (!wp.enabled) continue;
		const uint32_t first_page = wp.start >> 8;
		const uint32_t last_page = wp.end >> 8;
		if (wp.kind & watch_kind::read)
		{
			has_read_watch = true;
			for (uint32_t p = first_page; p <= last_page; ++p) wp_read_pages[p >> 6] |= (uint64_t{1} << (p & 63));
		}
		if (wp.kind & (watch_kind::write | watch_kind::change))
		{
			has_write_watch = true;
			for (uint32_t p = first_page; p <= last_page; ++p) wp_write_pages[p >> 6] |= (uint64_t{1} << (p & 63));
		}
	}
}

void debug_controller::on_read(const machine_state* s, const uint16_t addr, const uint8_t value) noexcept
{
	if (imm_addr == static_cast<int32_t>(addr)) return;
	const uint32_t page = addr >> 8;
	if ((wp_read_pages[page >> 6] & (uint64_t{1} << (page & 63))) == 0) return;

	for (auto& wp : watchpoints)
	{
		if (!wp.enabled || (wp.kind & watch_kind::read) == 0) continue;
		if (addr < wp.start || addr > wp.end) continue;
		if (wp.match_value && *wp.match_value != value) continue;
		++wp.hits;
		if (!wp_triggered)
		{
			wp_triggered = true;
			pending_event = {stop_reason::watchpoint,
			                 wp.id,
			                 current_pc,
			                 addr,
			                 value,
			                 value,
			                 false,
			                 static_cast<uint16_t>(s->vic.raster_line),
			                 s->clock_ticks};
		}
	}
}

void debug_controller::on_write(const machine_state* s, const uint16_t addr, const uint8_t old_val,
                                const uint8_t new_val) noexcept
{
	const uint32_t page = addr >> 8;
	if ((wp_write_pages[page >> 6] & (uint64_t{1} << (page & 63))) == 0) return;

	for (auto& wp : watchpoints)
	{
		if (!wp.enabled) continue;
		if (addr < wp.start || addr > wp.end) continue;
		const bool match_write = (wp.kind & watch_kind::write) != 0;
		const bool match_change = (wp.kind & watch_kind::change) != 0 && old_val != new_val;
		if (!match_write && !match_change) continue;
		if (wp.match_value && *wp.match_value != new_val) continue;
		++wp.hits;
		if (!wp_triggered)
		{
			wp_triggered = true;
			pending_event = {stop_reason::watchpoint,
			                 wp.id,
			                 current_pc,
			                 addr,
			                 old_val,
			                 new_val,
			                 true,
			                 static_cast<uint16_t>(s->vic.raster_line),
			                 s->clock_ticks};
		}
	}
}

void debug_controller::record_trace(const machine_state* s, const uint16_t pc) noexcept
{
	if (trace_ring.empty()) return;
	trace_entry& e = trace_ring[trace_head];
	e.pc = pc;
	e.bytes[0] = debug_peek(s, pc);
	e.bytes[1] = debug_peek(s, static_cast<uint16_t>(pc + 1));
	e.bytes[2] = debug_peek(s, static_cast<uint16_t>(pc + 2));
	const int len = opcodes[e.bytes[0]].length;
	e.length = static_cast<uint8_t>(len > 0 ? len : 1);
	e.a = s->cpu.a;
	e.x = s->cpu.x;
	e.y = s->cpu.y;
	e.sp = s->cpu.sp;
	e.status = s->cpu.status;
	e.raster = static_cast<uint16_t>(s->vic.raster_line);
	e.cycles = s->clock_ticks;

	trace_head = (trace_head + 1) % trace_ring.size();
	if (trace_count < trace_ring.size()) ++trace_count;
}

machine_state& detail::machine_access::state(machine& m) noexcept
{
	return m._impl->state;
}

const machine_state& detail::machine_access::state(const machine& m) noexcept
{
	return m._impl->state;
}

namespace
{
	// PAL VIC-II raster timing.
	constexpr int32_t CYCLES_PER_RASTER_LINE = 63;
	constexpr int32_t RASTER_LINES_PER_FRAME = 312;

	// The .sid front end, defined with the rest of the player at the end of this
	// file: repaints the text screen and services its keys, once per exec().
	void sid_player_step(machine& m);
}

// ===========================================================================
// machine_state: reset, memory banking and the memory bus
// ===========================================================================

void machine_state::reset()
{
	std::memset(RAM, 0, RAM_SIZE);
	std::memset(color_ram, 0, sizeof(color_ram));

	// Processor port: 0x2F direction, 0x07 data => BASIC + KERNAL + I/O all
	// visible at power-on, exactly as the C64 comes up before the kernal runs.
	RAM[0x0000] = 0x2F;
	RAM[0x0001] = 0x07;

	std::memset(read_map, 0, sizeof(read_map));
	std::memset(write_map, 0, sizeof(write_map));
	memory_map_key = 0xFFFFFFFF;
	update_memory_map();

	irq_pending = false;
	nmi_pending = false;
	ext_irq = false;

	instruction_count = 0;
	clock_ticks = 0;

	cia1 = cia_chip{};
	cia2 = cia_chip{};
	vic = vic_chip{};
	sid.reset();
	// The machine is PAL; only an NTSC tune runs the chip at the NTSC clock.
	sid.set_sampling_parameters(pal_clock_hz, sid.sample_rate());
	sid.audio_cycle = 0;
	std::memset(sid_regs, 0, sizeof(sid_regs));
	sid_player = sid_player_state{}; // any reset leaves the tune front end
	typing.clear();
	pending_prg.clear();
	typing_deadline = 0;
	autostart_entry.clear();

	// Reset the cartridge before reading the reset vector so an Ultimax cart can
	// supply $FFFC/$FFFD.
	cart.reset();

	joystick1 = 0xFF;
	joystick2 = 0xFF;
	for (auto& row : key_matrix) row = 0xFF;

	// The 6502 loads PC from the reset vector and comes up with interrupts
	// masked; the kernal reset routine sets everything else up from there.
	cpu.pc = static_cast<uint16_t>(ram_read_fetch(0xFFFC)) | (static_cast<uint16_t>(ram_read_fetch(0xFFFD)) << 8);
	cpu.a = 0;
	cpu.x = 0;
	cpu.y = 0;
	cpu.sp = 0xFD;
	cpu.status = FLAG_CONSTANT | FLAG_INTERRUPT;
	cpu_halted = false;
}

void machine_state::update_memory_map()
{
	// Model the processor port the same way ram_read does: bits configured as
	// inputs (or not connected) float high rather than reading the stale latch.
	const uint8_t ddr = RAM[0];
	const uint8_t bank = static_cast<uint8_t>((RAM[1] & ddr) | (0x17 & ~ddr));

	const uint32_t key = static_cast<uint32_t>(bank & 0x07) | (cart.enabled ? 0x08u : 0u) |
	                     (cart.exrom != 0 ? 0x10u : 0u) | (cart.game != 0 ? 0x20u : 0u) |
	                     (cart.has_roml() ? 0x40u : 0u) | (cart.has_romh() ? 0x80u : 0u);
	if (key == memory_map_key) return;
	memory_map_key = key;

	// Bit 0 (LORAM): BASIC ROM at $A000-$BFFF
	// Bit 1 (HIRAM): KERNAL ROM at $E000-$FFFF
	// Bit 2 (CHAREN): 0 = Char ROM at $D000-$DFFF, 1 = I/O
	is_basic_on = (bank & 3) == 3;
	is_kernal_on = (bank & 2) != 0;
	is_io_on = (bank & 4) != 0 && (bank & 3) != 0;
	is_char_on = (bank & 4) == 0 && (bank & 3) != 0;

	std::memset(read_map, 0, sizeof(read_map));
	if (is_basic_on) std::memset(read_map + 0xA0, 1, 0x20);  // $A000-$BFFF
	if (is_kernal_on) std::memset(read_map + 0xE0, 2, 0x20); // $E000-$FFFF

	if (is_io_on)
	{
		std::memset(read_map + 0xD0, 4, 0x10);  // I/O reads
		std::memset(write_map + 0xD0, 1, 0x10); // I/O writes
	}
	else
	{
		std::memset(write_map + 0xD0, 0, 0x10);                // RAM writes under $D000-$DFFF
		if (is_char_on) std::memset(read_map + 0xD0, 3, 0x10); // Char ROM reads
	}

	// Cartridge ROML/ROMH overrides. cart.exrom/game are active-low lines
	// (0 = asserted). The PLA also needs the processor port to be asking for ROM:
	// a cartridge that writes $34 to $01 reaches the RAM under its own ROM.
	if (cart.enabled)
	{
		const bool exrom_low = cart.exrom == 0;
		const bool game_low = cart.game == 0;
		const bool loram = (bank & 1) != 0;
		const bool hiram = (bank & 2) != 0;

		if (game_low && !exrom_low)
		{
			// Ultimax: the cartridge owns the map. Only $0000-$0FFF is RAM, I/O is
			// always visible, and there is no BASIC, KERNAL or character ROM.
			is_basic_on = false;
			is_kernal_on = false;
			is_char_on = false;
			is_io_on = true;
			std::memset(read_map + 0x10, 0, 0xF0);
			std::memset(read_map + 0xD0, 4, 0x10);
			std::memset(write_map + 0xD0, 1, 0x10);
			if (cart.has_roml()) std::memset(read_map + 0x80, 5, 0x20); // $8000-$9FFF
			if (cart.has_romh()) std::memset(read_map + 0xE0, 6, 0x20); // $E000-$FFFF
		}
		else if (exrom_low)
		{
			if (cart.has_roml() && loram && hiram) std::memset(read_map + 0x80, 5, 0x20); // $8000-$9FFF ROML
			if (cart.has_romh() && game_low && hiram)
			{
				is_basic_on = false;                   // ROMH replaces BASIC
				std::memset(read_map + 0xA0, 6, 0x20); // 16K: ROMH at $A000-$BFFF
			}
		}
	}
}

uint8_t machine_state::ram_read_fetch(const uint16_t address)
{
	if (raw_ram) return RAM[address]; // bare 6502 + flat RAM (CPU test vectors)

	const uint8_t type = read_map[address >> 8];

	if (type == 0) // RAM
	{
		if (address == 1)
		{
			// Reading the processor port returns latch bits for outputs and the
			// (pulled-up) pin level 0x17 for inputs.
			const uint8_t ddr = RAM[0];
			return static_cast<uint8_t>((RAM[1] & ddr) | (0x17 & ~ddr));
		}
		return RAM[address];
	}

	if (type == 1) return rom_basic[address & 0x1FFF];
	if (type == 2) return rom_kernal[address & 0x1FFF];
	if (type == 3) return rom_chars[address & 0x0FFF];

	if (type == 4) // I/O
	{
		if (address < 0xD400) return read_vic(address);
		if (address < 0xD800) return sid_read(address & 0x1F);
		if (address < 0xDC00) return color_ram[address & 0x3FF] & 0x0F; // 4-bit cells
		if (address < 0xDD00) return read_cia1(address);
		if (address < 0xDE00) return read_cia2(address);
		// $DE00-$DFFF I/O expansion: some cartridges bank-switch on read.
		if (cart.enabled)
		{
			uint8_t out = 0;
			const bool served = cart.read_io(address, out);
			update_memory_map();
			if (served) return out;
		}
		return 0xFF; // nothing drives the bus there
	}

	if (type == 5 || type == 6) // cartridge ROML / ROMH
	{
		uint8_t out = 0;
		if (type == 5) cart.touch_roml(address);
		if (cart.enabled && cart.read(address, out)) return out;
		if (type == 6 && is_basic_on && address >= 0xA000 && address < 0xC000) return rom_basic[address & 0x1FFF];
		if (type == 6 && is_kernal_on && address >= 0xE000) return rom_kernal[address & 0x1FFF];
		return RAM[address];
	}

	return RAM[address];
}

uint8_t machine_state::ram_read(const uint16_t address)
{
	const uint8_t value = ram_read_fetch(address);
	if (debugger && debugger->has_read_watch) [[unlikely]]
		debugger->on_read(this, address, value);
	return value;
}

void machine_state::ram_write(const uint16_t address, const uint8_t value)
{
	if (debugger && debugger->has_write_watch) [[unlikely]]
	{
		uint8_t old_val = RAM[address];
		if (!raw_ram && write_map[address >> 8] != 0 && is_io_on)
		{
			if (address < 0xD400) old_val = debug_peek_space(this, memory_space::vic, address);
			else if (address < 0xD800) old_val = debug_peek_space(this, memory_space::sid, address);
			else if (address < 0xDC00) old_val = debug_peek_space(this, memory_space::color, address);
			else if (address < 0xDD00) old_val = debug_peek_space(this, memory_space::cia1, address);
			else if (address < 0xDE00) old_val = debug_peek_space(this, memory_space::cia2, address);
		}
		debugger->on_write(this, address, old_val, value);
	}

	if (raw_ram)
	{
		RAM[address] = value;
		return;
	} // bare 6502 + flat RAM

	if (write_map[address >> 8] == 0) // RAM
	{
		if (address > 1)
		{
			RAM[address] = value;
			return;
		}
		if (address == 0)
		{
			RAM[0] = value;
			update_memory_map();
			return;
		}
		// address == 1: store the full latch and re-evaluate banking.
		RAM[1] = value;
		update_memory_map();
		return;
	}

	// I/O write (write_map == 1). If the CPU banked I/O out mid-access fall back
	// to RAM underneath.
	if (!is_io_on)
	{
		RAM[address] = value;
		return;
	}

	// clang-format off
	if (address < 0xD400) { vic_bus_write(address, value); return; }
	if (address < 0xD800) { sid_write(address & 0x1F, value); return; }
	if (address < 0xDC00) { color_ram[address & 0x3FF] = value & 0x0F; return; }
	if (address < 0xDD00) { write_cia1(address, value); return; }
	if (address < 0xDE00) { write_cia2(address, value); return; }
	// clang-format on
	// $DE00-$DFFF I/O expansion: cartridge bank switching. Nothing is stored
	// there without a cartridge.
	if (cart.enabled)
	{
		cart.write_io(address, value);
		update_memory_map();
	}
}

// ===========================================================================
// VIC-II registers (raster + raster interrupt)
// ===========================================================================

uint8_t machine_state::read_vic(const uint16_t address)
{
	// The VIC-II has 47 registers at $D000-$D02E and mirrors its 64-byte block
	// every 64 bytes through $D3FF.
	const int reg = address & 0x3F;
	uint8_t* const regs = vic.regs;

	// The raster as the instruction's read cycle finds it, which may be in the
	// next line.
	int32_t raster_line = vic.raster_line;
	if (vic.line_cycle + bus_delay >= CYCLES_PER_RASTER_LINE && ++raster_line >= RASTER_LINES_PER_FRAME)
		raster_line = 0;

	switch (reg)
	{
	case 0x12: // raster counter low 8 bits
		return static_cast<uint8_t>(raster_line & 0xFF);
	case 0x11: // control register 1: bit 7 is raster bit 8
		return static_cast<uint8_t>((regs[0x11] & 0x7F) | ((raster_line & 0x100) >> 1));
	case 0x16: // control register 2: bits 6-7 are unused (read as 1)
		return static_cast<uint8_t>(regs[0x16] | 0xC0);
	case 0x18: // memory pointers: bit 0 is unused (read as 1)
		return static_cast<uint8_t>(regs[0x18] | 0x01);
	case 0x19: // interrupt status: bits 4-6 are unused (read as 1)
		return static_cast<uint8_t>(vic.irq_status | 0x70);
	case 0x1A: // interrupt enable: bits 4-7 are unused (read as 1)
		return static_cast<uint8_t>(vic.irq_enable | 0xF0);
	case 0x1E: // sprite-sprite collision (cleared on read)
	case 0x1F: // sprite-background collision (cleared on read)
	{
		const uint8_t v = regs[reg];
		regs[reg] = 0;
		return v;
	}
	default:
		// Colour registers $D020-$D02E only use the low nibble; the high nibble
		// reads back as 1. Registers $D02F-$D03F do not exist and read as $FF.
		if (reg >= 0x20 && reg <= 0x2E) return static_cast<uint8_t>(regs[reg] | 0xF0);
		if (reg >= 0x2F) return 0xFF;
		return regs[reg];
	}
}

void machine_state::write_vic(const uint16_t address, const uint8_t value)
{
	const int reg = address & 0x3F;
	uint8_t* const regs = vic.regs;
	switch (reg)
	{
	case 0x11:
		regs[reg] = value;
		vic.raster_compare = static_cast<uint16_t>(regs[0x12] | ((value & 0x80) << 1));
		if (vic.raster_line == 0x30 && (value & 0x10)) vic.bad_lines = true;
		check_raster_compare();
		return;
	case 0x12:
		regs[reg] = value;
		vic.raster_compare = static_cast<uint16_t>(((regs[0x11] & 0x80) << 1) | value);
		check_raster_compare();
		return;
	case 0x19:
		// Acknowledge interrupts: writing 1s clears the matching status bits.
		vic.irq_status &= ~(value & 0x0F);
		update_vic_irq();
		return;
	case 0x1A:
		vic.irq_enable = value & 0x0F;
		regs[reg] = value;
		update_vic_irq();
		return;
	case 0x1E: // collision registers are read-only
	case 0x1F: return;
	default:
		if (reg < 0x2F) regs[reg] = value;
		return;
	}
}

void machine_state::vic_bus_write(const uint16_t address, const uint8_t value)
{
	// The chip runs an instruction's cycles only once it has executed, so a write
	// in its last cycle waits for tick_vic to reach that cycle, and lands after
	// whatever the chip does before it.
	if (bus_delay > 0 && vic.pending_count < static_cast<int>(std::size(vic.pending)))
	{
		vic.pending[vic.pending_count++] = {bus_delay, static_cast<uint8_t>(address & 0x3F), value};
		return;
	}
	write_vic(address, value);
}

// ===========================================================================
// CIA1 (keyboard / joystick / system IRQ timer)
// ===========================================================================

uint8_t machine_state::read_cia1(const uint16_t address)
{
	// The CIA has 16 registers mirrored every 16 bytes through its $DC00-$DCFF page.
	const int reg = address & 0x0F;
	const uint8_t* const regs = cia1.regs;

	switch (reg)
	{
	case 0x00: // Port A - joystick 2 + keyboard rows when columns are driven
	{
		// Pins configured as inputs float high; only output bits read back the latch.
		const uint8_t ddra = regs[2];
		uint8_t result = static_cast<uint8_t>(((regs[0] & ddra) | ~ddra) & joystick2);
		// Reverse scan: a game driving columns low on Port B (DDRB output) and
		// reading Port A sees a row bit pulled low where a key is pressed.
		const uint8_t ddrb = regs[3];
		const uint8_t col_out = regs[1];
		for (int c = 0; c < 8; ++c)
		{
			if ((ddrb & (1u << c)) && (col_out & (1u << c)) == 0)
				for (int r = 0; r < 8; ++r)
					if ((key_matrix[r] & (1u << c)) == 0) result &= ~(1u << r);
		}
		return result;
	}
	case 0x01: // Port B - joystick 1 + keyboard columns for the selected rows
	{
		const uint8_t ddrb = regs[3];
		uint8_t result = static_cast<uint8_t>(((regs[1] & ddrb) | ~ddrb) & joystick1);
		// Rows are the Port A outputs (DDRA bit set, latch bit low = row selected).
		const uint8_t ddra = regs[2];
		const uint8_t row_out = regs[0];
		for (int r = 0; r < 8; ++r)
			if ((ddra & (1u << r)) && (row_out & (1u << r)) == 0) result &= key_matrix[r];
		return result;
	}
	case 0x04: return static_cast<uint8_t>(cia1.timer_a_counter & 0xFF);
	case 0x05: return static_cast<uint8_t>((cia1.timer_a_counter >> 8) & 0xFF);
	case 0x06: return static_cast<uint8_t>(cia1.timer_b_counter & 0xFF);
	case 0x07: return static_cast<uint8_t>((cia1.timer_b_counter >> 8) & 0xFF);
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: return read_tod(cia1, reg - 8);
	case 0x0D: // ICR - reading returns and clears the flags
	{
		const uint8_t v = cia1.icr_data;
		cia1.icr_data = 0;
		update_irq_line();
		return v;
	}
	case 0x0E: return cia1.cra;
	case 0x0F: return cia1.crb;
	default: return regs[reg];
	}
}

void machine_state::write_cia1(const uint16_t address, const uint8_t value)
{
	const int reg = address & 0x0F;

	switch (reg)
	{
	case 0x04: cia1.timer_a_latch = static_cast<uint16_t>((cia1.timer_a_latch & 0xFF00) | value); break;
	case 0x05:
		cia1.timer_a_latch = static_cast<uint16_t>((cia1.timer_a_latch & 0x00FF) | (value << 8));
		if (!cia1.timer_a_running) cia1.timer_a_counter = cia1.timer_a_latch;
		break;
	case 0x06: cia1.timer_b_latch = static_cast<uint16_t>((cia1.timer_b_latch & 0xFF00) | value); break;
	case 0x07:
		cia1.timer_b_latch = static_cast<uint16_t>((cia1.timer_b_latch & 0x00FF) | (value << 8));
		if (!cia1.timer_b_running) cia1.timer_b_counter = cia1.timer_b_latch;
		break;
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: write_tod(cia1, reg - 8, value); break;
	case 0x0D:
		if (value & 0x80) cia1.icr_mask |= (value & 0x1F);
		else cia1.icr_mask &= ~(value & 0x1F);
		cia1.timer_a_int_enabled = (cia1.icr_mask & 0x01) != 0;
		cia1.timer_b_int_enabled = (cia1.icr_mask & 0x02) != 0;
		if (cia1.icr_data & cia1.icr_mask & 0x1F) cia1.icr_data |= 0x80;
		else cia1.icr_data &= 0x7F;
		update_irq_line();
		break;
	case 0x0E:
		cia1.cra = value & ~0x10;
		cia1.timer_a_running = (value & 0x01) != 0;
		if (value & 0x10) cia1.timer_a_counter = cia1.timer_a_latch;
		break;
	case 0x0F:
		cia1.crb = value & ~0x10;
		cia1.timer_b_running = (value & 0x01) != 0;
		if (value & 0x10) cia1.timer_b_counter = cia1.timer_b_latch;
		break;
	default: cia1.regs[reg] = value; break;
	}
}

// ===========================================================================
// CIA2 (VIC bank select / NMI timer)
// ===========================================================================

uint8_t machine_state::read_cia2(const uint16_t address)
{
	const int reg = address & 0x0F;
	const uint8_t* const regs = cia2.regs;

	switch (reg)
	{
	case 0x00:
		// Port A drives the VIC bank on bits 0-1; lines set to input float high.
		return static_cast<uint8_t>((regs[0] & regs[2]) | (0xFF & ~regs[2]));
	case 0x04: return static_cast<uint8_t>(cia2.timer_a_counter & 0xFF);
	case 0x05: return static_cast<uint8_t>((cia2.timer_a_counter >> 8) & 0xFF);
	case 0x06: return static_cast<uint8_t>(cia2.timer_b_counter & 0xFF);
	case 0x07: return static_cast<uint8_t>((cia2.timer_b_counter >> 8) & 0xFF);
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: return read_tod(cia2, reg - 8);
	case 0x0D:
	{
		const uint8_t v = cia2.icr_data;
		cia2.icr_data = 0;
		update_nmi();
		return v;
	}
	case 0x0E: return cia2.cra;
	case 0x0F: return cia2.crb;
	default: return regs[reg];
	}
}

void machine_state::write_cia2(const uint16_t address, const uint8_t value)
{
	const int reg = address & 0x0F;

	switch (reg)
	{
	case 0x04: cia2.timer_a_latch = static_cast<uint16_t>((cia2.timer_a_latch & 0xFF00) | value); break;
	case 0x05:
		cia2.timer_a_latch = static_cast<uint16_t>((cia2.timer_a_latch & 0x00FF) | (value << 8));
		if (!cia2.timer_a_running) cia2.timer_a_counter = cia2.timer_a_latch;
		break;
	case 0x06: cia2.timer_b_latch = static_cast<uint16_t>((cia2.timer_b_latch & 0xFF00) | value); break;
	case 0x07:
		cia2.timer_b_latch = static_cast<uint16_t>((cia2.timer_b_latch & 0x00FF) | (value << 8));
		if (!cia2.timer_b_running) cia2.timer_b_counter = cia2.timer_b_latch;
		break;
	case 0x08:
	case 0x09:
	case 0x0A:
	case 0x0B: write_tod(cia2, reg - 8, value); break;
	case 0x0D:
		if (value & 0x80) cia2.icr_mask |= (value & 0x1F);
		else cia2.icr_mask &= ~(value & 0x1F);
		cia2.timer_a_int_enabled = (cia2.icr_mask & 0x01) != 0;
		cia2.timer_b_int_enabled = (cia2.icr_mask & 0x02) != 0;
		update_nmi();
		break;
	case 0x0E:
		cia2.cra = value & ~0x10;
		cia2.timer_a_running = (value & 0x01) != 0;
		if (value & 0x10) cia2.timer_a_counter = cia2.timer_a_latch;
		break;
	case 0x0F:
		cia2.crb = value & ~0x10;
		cia2.timer_b_running = (value & 0x01) != 0;
		if (value & 0x10) cia2.timer_b_counter = cia2.timer_b_latch;
		break;
	default:
		cia2.regs[reg] = value; // port A bits 0-1 select the VIC bank
		break;
	}
}

// ===========================================================================
// CIA time-of-day clocks
// ===========================================================================

namespace
{
	// PAL mains, 50 Hz, in CPU cycles.
	constexpr int32_t TOD_TICK_CYCLES = 985248 / 50;

	uint8_t bcd_increment(const uint8_t v)
	{
		return (v & 0x0F) == 9 ? static_cast<uint8_t>((v & 0xF0) + 0x10) : static_cast<uint8_t>(v + 1);
	}
}

uint8_t machine_state::read_tod(cia_chip& c, const int reg)
{
	// Reading the hours freezes the read-out, so the four registers read as one
	// time; reading the tenths lets it run on.
	if (reg == 3 && !c.tod_latched)
	{
		std::memcpy(c.tod_latch, c.tod, sizeof(c.tod));
		c.tod_latched = true;
	}
	const uint8_t value = c.tod_latched ? c.tod_latch[reg] : c.tod[reg];
	if (reg == 0) c.tod_latched = false;
	return value;
}

void machine_state::write_tod(cia_chip& c, const int reg, uint8_t value)
{
	constexpr uint8_t masks[4] = {0x0F, 0x7F, 0x7F, 0x9F};
	value &= masks[reg];

	// CRB bit 7 points writes at the alarm rather than the clock.
	if (c.crb & 0x80)
	{
		c.tod_alarm[reg] = value;
		return;
	}

	c.tod[reg] = value;
	if (reg == 3) c.tod_running = false;
	if (reg == 0)
	{
		c.tod_running = true;
		c.tod_ticks = 0;
	}
}

void machine_state::tick_tod(cia_chip& c, const int32_t cycles, const bool is_cia2)
{
	if (!c.tod_running) return;

	c.tod_cycles += cycles;
	while (c.tod_cycles >= TOD_TICK_CYCLES)
	{
		c.tod_cycles -= TOD_TICK_CYCLES;
		// CRA bit 7 says the mains is 50 Hz, so five ticks make a tenth; clear,
		// the chip expects 60 Hz and counts six.
		if (++c.tod_ticks < ((c.cra & 0x80) ? 5 : 6)) continue;
		c.tod_ticks = 0;

		c.tod[0] = static_cast<uint8_t>((c.tod[0] + 1) % 10);
		if (c.tod[0] == 0)
		{
			c.tod[1] = bcd_increment(c.tod[1]);
			if (c.tod[1] == 0x60)
			{
				c.tod[1] = 0;
				c.tod[2] = bcd_increment(c.tod[2]);
				if (c.tod[2] == 0x60)
				{
					c.tod[2] = 0;
					const uint8_t pm = c.tod[3] & 0x80;
					const uint8_t hours = c.tod[3] & 0x1F;
					if (hours == 0x11) c.tod[3] = static_cast<uint8_t>(0x12 | (pm ^ 0x80));
					else if (hours == 0x12) c.tod[3] = static_cast<uint8_t>(0x01 | pm);
					else c.tod[3] = static_cast<uint8_t>(bcd_increment(hours) | pm);
				}
			}
		}

		if (std::memcmp(c.tod, c.tod_alarm, sizeof(c.tod)) == 0)
		{
			c.icr_data |= 0x04;
			if (c.icr_mask & 0x04)
			{
				c.icr_data |= 0x80;
				if (is_cia2) update_nmi();
				else update_irq_line();
			}
		}
	}
}

uint8_t machine_state::sid_read(const uint16_t reg)
{
	return sid.read(reg & 0x1F);
}

void machine_state::sid_write(const uint16_t reg, const uint8_t value)
{
	sid_regs[reg & 0x1F] = value;
	++sid_writes[reg & 0x1F];
	if (audio_enabled) sid.write(reg & 0x1F, value, clock_ticks);
	else sid.write_now(reg & 0x1F, value);
}

// ===========================================================================
// Interrupt line aggregation and per-instruction hardware clocking
// ===========================================================================

void machine_state::update_vic_irq()
{
	// $D019 bit 7 is set while any latched source is also enabled in $D01A.
	if (vic.irq_status & vic.irq_enable & 0x0F) vic.irq_status |= 0x80;
	else vic.irq_status &= 0x7F;
	vic.regs[0x19] = vic.irq_status;
	update_irq_line();
}

void machine_state::check_raster_compare()
{
	// The compare coming to match the line raises the interrupt, whether the line
	// moved on or the compare was written, but a line raises it only once.
	const bool matched = vic.raster_line == vic.raster_compare;
	if (matched && !vic.raster_matched)
	{
		vic.irq_status |= 0x01;
		update_vic_irq();
	}
	vic.raster_matched = matched;
}

void machine_state::update_irq_line()
{
	const bool vic_irq = (vic.irq_status & 0x80) != 0;
	const bool cia_irq = (cia1.icr_data & 0x80) != 0;
	irq_pending = vic_irq || cia_irq || ext_irq;
}

void machine_state::update_nmi()
{
	// Any enabled CIA2 source (both timers, serial, flag) drives NMI, edge triggered.
	const bool nmi_active = (cia2.icr_data & cia2.icr_mask & 0x1F) != 0;

	if (nmi_active && cia2.nmi_line)
	{
		cia2.nmi_line = false; // high -> low transition raises the NMI
		nmi_pending = true;
	}
	else if (!nmi_active)
	{
		cia2.nmi_line = true; // release the line
	}
}

void machine_state::tick_cia(cia_chip& c, const int32_t cycles, const bool is_cia2)
{
	const auto raise = [&](const uint8_t flag, const bool enabled)
	{
		c.icr_data |= flag;
		if (enabled)
		{
			c.icr_data |= 0x80;
			if (is_cia2) update_nmi();
			else update_irq_line();
		}
	};

	int32_t timer_a_underflows = 0;

	// CRA bit 5 counts transitions on the CNT pin, which nothing on a C64 drives.
	if (c.timer_a_running && (c.cra & 0x20) == 0)
	{
		c.timer_a_counter -= cycles;
		// A single call can span several periods when the latch is smaller than the
		// instruction's cycle count, so keep reloading until the counter is positive.
		while (c.timer_a_counter <= 0)
		{
			++timer_a_underflows;
			if (c.cra & 0x08) // one-shot
			{
				c.timer_a_counter = c.timer_a_latch;
				c.timer_a_running = false;
				c.cra &= ~0x01;
				break;
			}
			c.timer_a_counter += c.timer_a_latch ? c.timer_a_latch : 0x10000;
		}

		if (timer_a_underflows > 0)
		{
			raise(0x01, c.timer_a_int_enabled);

			// Timer B counting Timer A underflows (CRB bits 5-6 = 10 or 11).
			if (c.timer_b_running && (c.crb & 0x60) >= 0x40)
			{
				c.timer_b_counter -= timer_a_underflows;
				bool underflowed = false;
				while (c.timer_b_counter < 0)
				{
					underflowed = true;
					if (c.crb & 0x08)
					{
						c.timer_b_counter = c.timer_b_latch;
						c.timer_b_running = false;
						c.crb &= ~0x01;
						break;
					}
					c.timer_b_counter += c.timer_b_latch ? c.timer_b_latch : 0x10000;
				}
				if (underflowed) raise(0x02, c.timer_b_int_enabled);
			}
		}
	}

	// Timer B counting the system clock (CRB bits 5-6 = 00).
	if (c.timer_b_running && (c.crb & 0x60) == 0x00)
	{
		c.timer_b_counter -= cycles;
		bool underflowed = false;
		while (c.timer_b_counter <= 0)
		{
			underflowed = true;
			if (c.crb & 0x08)
			{
				c.timer_b_counter = c.timer_b_latch;
				c.timer_b_running = false;
				c.crb &= ~0x01;
				break;
			}
			c.timer_b_counter += c.timer_b_latch ? c.timer_b_latch : 0x10000;
		}
		if (underflowed) raise(0x02, c.timer_b_int_enabled);
	}

	tick_tod(c, cycles, is_cia2);
}

namespace
{
	// Where the parts of a raster line come, in cycles from its start, where
	// RASTER moves on and is compared for the raster interrupt.
	constexpr int32_t BAD_LINE_CYCLE = 11;       // BA falls for the character fetches; VC is loaded, RC cleared
	constexpr int32_t SPRITE_ADVANCE_CYCLE = 15; // each sprite's MCBASE takes its next row
	constexpr int32_t DRAW_CYCLE = 35;           // halfway through the 40 character fetches, the line is drawn
	constexpr int32_t SPRITE_DMA_CYCLE = 54;     // sprite DMA turns on at Y; BA falls for sprite 0's fetch
	constexpr int32_t ROW_CYCLE = 57;            // RC moves on or the display idles; sprites for the next line

	// Each sprite fetches its pointer and row in two cycles of its own: sprites
	// 0-2 from ROW_CYCLE to the end of the line, 3-7 as the next line begins.
	constexpr int32_t sprite_fetch_cycle(const int sprite)
	{
		return sprite < 3 ? ROW_CYCLE + sprite * 2 : (sprite - 3) * 2;
	}

	// The cycles sprite fetches take the bus for, bit k the k-th from
	// SPRITE_DMA_CYCLE: a sprite's two, and three before them as BA falls, shared
	// where the VIC fetches sprites back to back, so all eight take 19. The first
	// nine are the line's, the rest the next line's from its start.
	constexpr int SPRITE_BUS_IN_LINE = CYCLES_PER_RASTER_LINE - SPRITE_DMA_CYCLE;
	constexpr std::array<uint32_t, 256> make_sprite_bus_cycles()
	{
		std::array<uint32_t, 256> bus{};
		for (int sprites = 0; sprites < 256; ++sprites)
			for (int sprite = 0; sprite < 8; ++sprite)
				if (sprites & (1 << sprite)) bus[sprites] |= 0x1Fu << (sprite * 2);
		return bus;
	}
	constexpr std::array<uint32_t, 256> sprite_bus_cycles = make_sprite_bus_cycles();

	constexpr int32_t sprite_bus_cycle(const int bit)
	{
		return bit < SPRITE_BUS_IN_LINE ? SPRITE_DMA_CYCLE + bit : bit - SPRITE_BUS_IN_LINE;
	}
}

int32_t machine_state::tick_vic(int32_t cycles)
{
	// DEN set on raster $30 gives a frame bad lines: those of $30-$F7 whose low
	// three bits are YSCROLL.
	const auto bad_line_condition = [this]
	{
		const int32_t line = vic.raster_line;
		return vic.bad_lines && line >= 0x30 && line <= 0xF7 && (line & 7) == (vic.regs[0x11] & 7);
	};

	// The CPU stands still while the VIC holds the bus, so the writes its
	// instruction has still to make come that much later.
	int32_t stolen = 0;
	const auto steal = [&](const int32_t taken)
	{
		stolen += taken;
		for (int i = 0; i < vic.pending_count; ++i)
			if (vic.pending[i].delay > 0) vic.pending[i].delay += taken;
	};

	// The sprites' fetches, each in its own cycles, and the runs of cycles they
	// take the bus for, each from where BA falls for it: from SPRITE_DMA_CYCLE to
	// the start of the next line. The next of them to come in this line:
	const auto next_sprite_cycle = [this](const int32_t at)
	{
		int32_t due = CYCLES_PER_RASTER_LINE;
		if (vic.sprite_fetch)
		{
			const int32_t c = sprite_fetch_cycle(std::countr_zero(vic.sprite_fetch));
			if (c >= at) due = c;
		}
		if (vic.sprite_bus)
		{
			const int32_t c = sprite_bus_cycle(std::countr_zero(vic.sprite_bus));
			if (c >= at) due = std::min(due, c);
		}
		return due;
	};
	const auto sprite_events = [&]
	{
		const int32_t at = vic.line_cycle;
		if (vic.sprite_fetch && sprite_fetch_cycle(std::countr_zero(vic.sprite_fetch)) == at)
		{
			const int sprite = std::countr_zero(vic.sprite_fetch);
			if (render_enabled) vic_fetch_sprite(this, sprite);
			vic.sprite_mc[sprite] = static_cast<uint8_t>((vic.sprite_mc[sprite] + 3) & 63);
			vic.sprite_fetch = static_cast<uint8_t>(vic.sprite_fetch & (vic.sprite_fetch - 1));
		}
		if (vic.sprite_bus && sprite_bus_cycle(std::countr_zero(vic.sprite_bus)) == at)
		{
			const int first = std::countr_zero(vic.sprite_bus);
			const int run = std::countr_one(vic.sprite_bus >> first);
			steal(run);
			vic.sprite_bus &= ~(((1u << run) - 1) << first);
		}
	};

	while (cycles > 0)
	{
		const int32_t at = vic.line_cycle;
		const int32_t next = at < BAD_LINE_CYCLE         ? BAD_LINE_CYCLE
		                     : at < SPRITE_ADVANCE_CYCLE ? SPRITE_ADVANCE_CYCLE
		                     : at < DRAW_CYCLE           ? DRAW_CYCLE
		                     : at < SPRITE_DMA_CYCLE     ? SPRITE_DMA_CYCLE
		                     : at < ROW_CYCLE            ? ROW_CYCLE
		                                                 : CYCLES_PER_RASTER_LINE;
		int32_t step = std::min({cycles, next - at, next_sprite_cycle(at) - at});
		for (int i = 0; i < vic.pending_count; ++i) step = std::min(step, vic.pending[i].delay);
		vic.line_cycle += step;
		cycles -= step;
		for (int i = 0; i < vic.pending_count; ++i) vic.pending[i].delay -= step;

		// What the VIC does in a cycle comes in its first half, before the CPU's
		// access in the second.
		if (vic.line_cycle == next)
		{
			const uint8_t* const regs = vic.regs;
			switch (next)
			{
			case BAD_LINE_CYCLE:
				if (vic.raster_line == 0x30 && (regs[0x11] & 0x10)) vic.bad_lines = true;
				vic.bad_line = bad_line_condition();
				vic.vc = vic.vcbase;
				if (vic.bad_line)
				{
					vic.rc = 0;
					vic.display = true;
					steal(40);
				}
				break;

			case SPRITE_ADVANCE_CYCLE:
				for (int sprite = 0; sprite < 8 && vic.sprite_dma; ++sprite)
				{
					const auto bit = static_cast<uint8_t>(1 << sprite);
					if (!(vic.sprite_advance & bit)) continue;
					vic.sprite_mcbase[sprite] = vic.sprite_mc[sprite];
					if (vic.sprite_mcbase[sprite] == 63) vic.sprite_dma &= static_cast<uint8_t>(~bit);
				}
				break;

			case DRAW_CYCLE:
				if (render_enabled) vic_render_scanline(this, vic.raster_line);
				break;

			case SPRITE_DMA_CYCLE:
			{
				// A sprite's DMA starts only on the line its Y names, so one moved to
				// a line already passed waits for the next frame. The flip-flop is set
				// while a sprite is not expanded; an expanded one's holds each row
				// for two lines.
				const uint8_t enabled = regs[0x15];
				const uint8_t expanded = regs[0x17];
				const auto y = static_cast<uint8_t>(vic.raster_line);
				for (int sprite = 0; sprite < 8 && (enabled | vic.sprite_dma); ++sprite)
				{
					const auto bit = static_cast<uint8_t>(1 << sprite);
					if ((enabled & bit) && regs[1 + sprite * 2] == y && !(vic.sprite_dma & bit))
					{
						vic.sprite_dma |= bit;
						vic.sprite_mcbase[sprite] = 0;
						vic.sprite_advance |= bit;
					}
					if (!(expanded & bit)) vic.sprite_advance |= bit;
					else if (vic.sprite_dma & bit) vic.sprite_advance ^= bit;
				}
				vic.sprite_bus = sprite_bus_cycles[vic.sprite_dma];
				break;
			}

			case ROW_CYCLE:
			{
				// A sprite whose DMA is on is shown from the line after its Y, from
				// the rows it fetches at the end of each line or the start of the
				// next, until it has fetched 21. Without DMA, MC already holds MCBASE.
				if (vic.sprite_dma)
				{
					const uint8_t enabled = regs[0x15];
					const auto y = static_cast<uint8_t>(vic.raster_line);
					for (int sprite = 0; sprite < 8; ++sprite)
					{
						const auto bit = static_cast<uint8_t>(1 << sprite);
						vic.sprite_mc[sprite] = vic.sprite_mcbase[sprite];
						if (!(vic.sprite_dma & bit)) vic.sprite_shown &= static_cast<uint8_t>(~bit);
						else if ((enabled & bit) && regs[1 + sprite * 2] == y) vic.sprite_shown |= bit;
					}
					vic.sprite_fetch = vic.sprite_dma;
				}
				else vic.sprite_shown = 0;

				// The line's 40 fetches moved VC on in display state. After a row's
				// eighth line the display idles, unless a bad line follows at once.
				if (vic.display) vic.vc = static_cast<uint16_t>((vic.vc + 40) & 0x3FF);
				if (vic.rc == 7)
				{
					vic.vcbase = vic.vc;
					vic.display = false;
				}
				if (vic.display || bad_line_condition())
				{
					vic.rc = static_cast<uint8_t>((vic.rc + 1) & 7);
					vic.display = true;
				}
				break;
			}

			default: // the line ends, and the next begins
				vic.line_cycle = 0;
				if (++vic.raster_line >= RASTER_LINES_PER_FRAME)
				{
					vic.raster_line = 0;
					vic.bad_lines = false;
					vic.vcbase = 0;
				}
				check_raster_compare();
				break;
			}
		}

		// The sprites' fetches and bus cycles that come in this cycle.
		sprite_events();

		// Then the CPU's writes made in this cycle.
		while (vic.pending_count > 0 && vic.pending[0].delay == 0)
		{
			const auto write = vic.pending[0];
			for (int i = 1; i < vic.pending_count; ++i) vic.pending[i - 1] = vic.pending[i];
			--vic.pending_count;
			write_vic(static_cast<uint16_t>(0xD000 | write.reg), write.value);
		}
	}
	return stolen;
}

void machine_state::step_hardware(int32_t cycles)
{
	// The cycles the VIC takes the bus for pass for every chip but the CPU,
	// which waits through them.
	while (cycles > 0)
	{
		tick_cia(cia1, cycles, false);
		tick_cia(cia2, cycles, true);
		const int32_t stolen = tick_vic(cycles);
		clock_ticks += stolen;
		cycles = stolen;
	}
}

machine::machine() : _impl(std::make_unique<impl>())
{
}

machine::~machine() = default;

void machine::exec(const int32_t cycles)
{
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	if (_impl->state.sid_player.active) sid_player_step(*this);
	if (_impl->state.debugger)
	{
		cpu_run_options opts;
		opts.max_cycles = cycles;
		opts.stop_on_traps = false;
		(void)cpu_exec_debug(&_impl->state, opts);
		return;
	}
	cpu_exec(&_impl->state, cycles);
}

void machine::exec_frame()
{
	// The VIC runs every cycle the clock counts, so RASTER comes round to line 0
	// as the clock reaches the end of the frame.
	const auto& vic = _impl->state.vic;
	exec((RASTER_LINES_PER_FRAME - vic.raster_line) * CYCLES_PER_RASTER_LINE - vic.line_cycle);
}

int64_t machine::cycles() const noexcept
{
	return _impl->state.clock_ticks;
}

void machine::reset()
{
	_impl->clear_keys();
	_impl->state.reset();
}

// On PAL systems, the CIA1 timer will count 16, 421 CPU cycles before doing another interrupt.
// On NTSC systems, the CIA1 timer will count 17, 045 CPU cycles before doing an interrupt.
// This is because the PAL CPU clock runs at 0.985248 MHz and the NTSC CPU at 1.02273 MHz.
//
// PAL: 60 * 16, 421 / 985, 248 ≈ 1
// NTSC : 60 * 17, 045 / 1, 022, 730 ≈ 1

void machine::irq()
{
	_impl->state.ext_irq = true;
	_impl->state.update_irq_line();
}

result<> machine::check_prg(const std::span<const uint8_t> program) noexcept
{
	if (program.empty()) return error::empty;
	if (program.size() < 3) return error::truncated;
	const size_t load_addr = static_cast<size_t>(program[0]) | (static_cast<size_t>(program[1]) << 8);
	if (load_addr + (program.size() - 2) > machine_state::RAM_SIZE) return error::malformed;
	return {};
}

result<> machine::load_prg(const std::span<const uint8_t> program)
{
	if (const auto checked = check_prg(program); !checked) return checked;

	auto& s = _impl->state;
	const uint16_t load_addr = static_cast<uint16_t>(program[0]) | (static_cast<uint16_t>(program[1]) << 8);
	const size_t payload = program.size() - 2;

	std::memcpy(s.RAM + load_addr, program.data() + 2, payload);
	// A program loading over $00/$01 changes the processor port latch/DDR.
	s.update_memory_map();

	// If this is a BASIC program (load address $0801), fix up the
	// BASIC end-of-program / variable / array / string pointers and
	// inject "RUN\n" so it autostarts.
	if (load_addr == 0x0801)
	{
		const uint16_t end = static_cast<uint16_t>(load_addr + payload);
		s.RAM[0x2D] = end & 0xFF; // start of variables (=end of BASIC)
		s.RAM[0x2E] = (end >> 8) & 0xFF;
		s.RAM[0x2F] = end & 0xFF; // start of arrays
		s.RAM[0x30] = (end >> 8) & 0xFF;
		s.RAM[0x31] = end & 0xFF; // end of arrays
		s.RAM[0x32] = (end >> 8) & 0xFF;

		// Clear the keyboard buffer and inject RUN<RETURN>.
		constexpr char run[] = {'R', 'U', 'N', 13};
		for (int i = 0; i < 4; i++) s.RAM[mem_keyboard_buffer + i] = static_cast<uint8_t>(run[i]);
		s.RAM[mem_length_of_keyboard_buffer] = 4;
	}

	return {};
}

void machine::set_render_enabled(const bool enabled)
{
	_impl->state.render_enabled = enabled;
}

std::span<const uint32_t, frame_width * frame_height> machine::framebuffer() const noexcept
{
	return std::span<const uint32_t, frame_width * frame_height>(_impl->state.framebuffer);
}

uint8_t machine::peek(const uint16_t address) const noexcept
{
	return debug_peek(&_impl->state, address);
}

uint8_t machine::peek(const memory_space space, const uint16_t address) const noexcept
{
	return debug_peek_space(&_impl->state, space, address);
}

void machine::poke(const memory_space space, const uint16_t address, const uint8_t value)
{
	auto& s = _impl->state;
	// Host-initiated pokes should not falsely trigger CPU watchpoints.
	auto* const saved_dbg = s.debugger;
	s.debugger = nullptr;
	switch (space)
	{
	case memory_space::cpu: s.ram_write(address, value); break;
	case memory_space::ram:
		s.RAM[address] = value;
		if (address <= 1) s.update_memory_map();
		break;
	case memory_space::color: s.color_ram[address & 0x03FF] = value & 0x0F; break;
	case memory_space::vic: s.write_vic(static_cast<uint16_t>(0xD000 | (address & 0x3F)), value); break;
	case memory_space::cia1: s.write_cia1(static_cast<uint16_t>(0xDC00 | (address & 0x0F)), value); break;
	case memory_space::cia2: s.write_cia2(static_cast<uint16_t>(0xDD00 | (address & 0x0F)), value); break;
	case memory_space::sid: s.sid_write(address & 0x1F, value); break;
	}
	s.debugger = saved_dbg;
}

void machine::load_ram(const uint16_t address, const std::span<const uint8_t> data)
{
	auto& s = _impl->state;
	bool touched_port = false;
	for (size_t i = 0; i < data.size(); ++i)
	{
		const auto dst = static_cast<uint16_t>(address + i);
		s.RAM[dst] = data[i];
		if (dst <= 1) touched_port = true;
	}
	if (touched_port) s.update_memory_map();
}

cpu_registers machine::registers() const noexcept
{
	const auto& c = _impl->state.cpu;
	return {c.pc, c.a, c.x, c.y, c.sp, c.status};
}

void machine::set_registers(const cpu_registers& regs) noexcept
{
	auto& c = _impl->state.cpu;
	c.pc = regs.pc;
	c.a = regs.a;
	c.x = regs.x;
	c.y = regs.y;
	c.sp = regs.sp;
	c.status = static_cast<uint8_t>(regs.status | FLAG_CONSTANT);
	_impl->state.cpu_halted = false;
}

debug_snapshot machine::capture_debug() const
{
	debug_snapshot out;
	debug_capture(&_impl->state, out);
	return out;
}

int machine::add_breakpoint(const uint16_t address, const bool temporary, const int ignore_count)
{
	auto& dbg = _impl->dbg;
	const int id = dbg.next_id++;
	dbg.breakpoints.push_back({id, address, true, temporary, std::max(0, ignore_count), 0});
	dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
	return id;
}

bool machine::remove_breakpoint(const int id)
{
	auto& bps = _impl->dbg.breakpoints;
	const auto it = std::find_if(bps.begin(), bps.end(), [id](const breakpoint& b) { return b.id == id; });
	if (it == bps.end()) return false;
	bps.erase(it);
	_impl->dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
	return true;
}

void machine::clear_breakpoints()
{
	_impl->dbg.breakpoints.clear();
	_impl->dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
}

std::vector<breakpoint> machine::breakpoints() const
{
	return _impl->dbg.breakpoints;
}

int machine::add_watchpoint(const uint16_t start, const uint16_t end, const uint8_t kind,
                            const std::optional<uint8_t> match_value)
{
	auto& dbg = _impl->dbg;
	const int id = dbg.next_id++;
	const uint16_t lo = std::min(start, end);
	const uint16_t hi = std::max(start, end);
	dbg.watchpoints.push_back({id, lo, hi, kind, true, match_value, 0});
	dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
	return id;
}

bool machine::remove_watchpoint(const int id)
{
	auto& wps = _impl->dbg.watchpoints;
	const auto it = std::find_if(wps.begin(), wps.end(), [id](const watchpoint& w) { return w.id == id; });
	if (it == wps.end()) return false;
	wps.erase(it);
	_impl->dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
	return true;
}

void machine::clear_watchpoints()
{
	_impl->dbg.watchpoints.clear();
	_impl->dbg.rebuild_masks();
	_impl->sync_debugger_ptr();
}

std::vector<watchpoint> machine::watchpoints() const
{
	return _impl->dbg.watchpoints;
}

void machine::set_break_on_brk(const bool enabled)
{
	_impl->dbg.break_on_brk = enabled;
	_impl->sync_debugger_ptr();
}

bool machine::break_on_brk() const noexcept
{
	return _impl->dbg.break_on_brk;
}

void machine::set_break_on_jam(const bool enabled)
{
	_impl->dbg.break_on_jam = enabled;
}

bool machine::break_on_jam() const noexcept
{
	return _impl->dbg.break_on_jam;
}

bool machine::has_debug_traps() const noexcept
{
	return _impl->dbg.has_traps();
}

void machine::set_trace_enabled(const bool enabled, const size_t capacity)
{
	auto& dbg = _impl->dbg;
	dbg.trace_enabled = enabled;
	if (enabled)
	{
		const size_t cap = std::clamp<size_t>(capacity, 16, 16384);
		if (dbg.trace_ring.size() != cap)
		{
			dbg.trace_ring.assign(cap, {});
			dbg.trace_head = 0;
			dbg.trace_count = 0;
		}
	}
	_impl->sync_debugger_ptr();
}

bool machine::trace_enabled() const noexcept
{
	return _impl->dbg.trace_enabled;
}

std::vector<trace_entry> machine::trace() const
{
	const auto& dbg = _impl->dbg;
	std::vector<trace_entry> out;
	if (dbg.trace_ring.empty() || dbg.trace_count == 0) return out;
	out.reserve(dbg.trace_count);
	const size_t cap = dbg.trace_ring.size();
	const size_t oldest = (dbg.trace_head + cap - dbg.trace_count) % cap;
	for (size_t i = 0; i < dbg.trace_count; ++i) out.push_back(dbg.trace_ring[(oldest + i) % cap]);
	return out;
}

void machine::clear_trace()
{
	_impl->dbg.trace_head = 0;
	_impl->dbg.trace_count = 0;
}

debug_event machine::step_instruction()
{
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	_impl->state.debugger = &_impl->dbg;
	cpu_run_options opts;
	opts.max_instructions = 1;
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	const auto ev = cpu_exec_debug(&_impl->state, opts);
	_impl->sync_debugger_ptr();
	return ev;
}

debug_event machine::step_over(const int32_t max_cycles)
{
	if (debug_peek(&_impl->state, _impl->state.cpu.pc) != 0x20) return step_instruction();
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	_impl->state.debugger = &_impl->dbg;
	cpu_run_options opts;
	opts.max_cycles = std::max(1, max_cycles);
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.initial_depth = 0;
	opts.stop_depth = 0;
	opts.wait_for_call = true;
	const auto ev = cpu_exec_debug(&_impl->state, opts);
	_impl->sync_debugger_ptr();
	return ev;
}

debug_event machine::step_out(const int32_t max_cycles)
{
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	_impl->state.debugger = &_impl->dbg;
	cpu_run_options opts;
	opts.max_cycles = std::max(1, max_cycles);
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.initial_depth = 1;
	opts.stop_depth = 0;
	const auto ev = cpu_exec_debug(&_impl->state, opts);
	_impl->sync_debugger_ptr();
	return ev;
}

debug_event machine::exec_debug(const int32_t cycles, const bool skip_first_bp)
{
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	if (_impl->state.sid_player.active) sid_player_step(*this);
	_impl->state.debugger = &_impl->dbg;
	cpu_run_options opts;
	opts.max_cycles = std::max(1, cycles);
	opts.stop_on_traps = true;
	opts.skip_first_bp = skip_first_bp;
	const auto ev = cpu_exec_debug(&_impl->state, opts);
	_impl->sync_debugger_ptr();
	return ev;
}

debug_event machine::exec_frame_debug(const bool skip_first_bp)
{
	const auto& vic = _impl->state.vic;
	return exec_debug((RASTER_LINES_PER_FRAME - vic.raster_line) * CYCLES_PER_RASTER_LINE - vic.line_cycle,
	                  skip_first_bp);
}

debug_event machine::run_to_raster(const uint16_t line, const int32_t max_cycles)
{
	if (!_impl->key_queue.empty()) _impl->apply_queued_keys();
	_impl->state.debugger = &_impl->dbg;
	cpu_run_options opts;
	opts.max_cycles = std::max(1, max_cycles);
	opts.stop_on_traps = true;
	opts.skip_first_bp = true;
	opts.target_raster = static_cast<int>(line % static_cast<uint16_t>(RASTER_LINES_PER_FRAME));
	const auto ev = cpu_exec_debug(&_impl->state, opts);
	_impl->sync_debugger_ptr();
	return ev;
}

void machine::start_profile(const std::optional<uint16_t> span_start, const std::optional<uint16_t> span_end)
{
	auto& dbg = _impl->dbg;
	dbg.profile = profile_data{};
	dbg.profile.pc_cycles.assign(65536, 0);
	dbg.profile.pc_hits.assign(65536, 0);
	if (span_start)
	{
		dbg.profile.span.active = true;
		dbg.profile.span.start_pc = *span_start;
		dbg.profile.span.end_pc = span_end.value_or(*span_start);
	}
	dbg.irq_depth = 0;
	dbg.irq_start_cycles = 0;
	dbg.span_running = false;
	dbg.span_start_cycles = 0;
	dbg.profiling = true;
	_impl->sync_debugger_ptr();
}

profile_data machine::stop_profile()
{
	auto& dbg = _impl->dbg;
	dbg.profiling = false;
	dbg.span_running = false;
	_impl->sync_debugger_ptr();
	profile_data out = std::move(dbg.profile);
	dbg.profile = profile_data{};
	return out;
}

bool machine::profiling() const noexcept
{
	return _impl->dbg.profiling;
}

machine_snapshot machine::save_snapshot() const
{
	auto snap = std::make_shared<machine_snapshot::impl>();
	snap->state = _impl->state;
	snap->state.debugger = nullptr;
	return {std::move(snap)};
}

void machine::restore_snapshot(const machine_snapshot& snapshot)
{
	if (!snapshot) return;
	_impl->clear_keys();
	_impl->state = snapshot.data->state;
	_impl->sync_debugger_ptr();
}

void machine::set_joystick(const int port, const uint8_t pressed)
{
	// The CIA reads the lines active low.
	const auto lines = static_cast<uint8_t>(~(pressed & 0x1F));
	if (port == 1) _impl->state.joystick1 = lines;
	else if (port == 2) _impl->state.joystick2 = lines;
}

uint8_t machine::joystick(const int port) const noexcept
{
	const auto& s = _impl->state;
	const uint8_t lines = port == 1 ? s.joystick1 : port == 2 ? s.joystick2 : 0xFF;
	return static_cast<uint8_t>(~lines & 0x1F);
}

void machine::impl::set_key(const int row, const int col, const bool pressed)
{
	if (row < 0 || row > 7 || col < 0 || col > 7) return;
	if (pressed) state.key_matrix[row] &= static_cast<uint8_t>(~(1u << col));
	else state.key_matrix[row] |= static_cast<uint8_t>(1u << col);
}

void machine::impl::clear_keys()
{
	for (auto& row : state.key_matrix) row = 0xFF;
	key_queue.clear();
}

void machine::impl::push_key(const queued_key& key)
{
	if (key_queue.size() >= max_queued_keys) flush_keys();
	key_queue.push_back(key);
}

void machine::impl::apply_key(const queued_key& key)
{
	if (key.row != restore_row) set_key(key.row, key.col, key.pressed);
	else if (state.cia2.nmi_line) state.nmi_pending = true; // the RESTORE edge
}

void machine::impl::flush_keys()
{
	for (const auto& key : key_queue) apply_key(key);
	key_queue.clear();
}

// Stops at the first change for a key that has already changed in this call, so
// that change, and everything queued after it, waits for the next exec().
void machine::impl::apply_queued_keys()
{
	uint64_t changed = 0;
	bool restored = false;
	size_t used = 0;
	for (; used < key_queue.size(); ++used)
	{
		const auto& key = key_queue[used];
		if (key.row == restore_row)
		{
			if (restored) break;
			restored = true;
		}
		else
		{
			const uint64_t bit = uint64_t{1} << (key.row * 8 + key.col);
			if (changed & bit) break;
			changed |= bit;
		}
		apply_key(key);
	}
	key_queue.erase(key_queue.begin(), key_queue.begin() + static_cast<std::ptrdiff_t>(used));
}

void machine::set_key(const int row, const int col, const bool pressed)
{
	_impl->set_key(row, col, pressed);
}

void machine::queue_key(const int row, const int col, const bool pressed)
{
	if (row < 0 || row > 7 || col < 0 || col > 7) return;
	_impl->push_key({static_cast<uint8_t>(row), static_cast<uint8_t>(col), pressed});
}

void machine::flush_keys()
{
	_impl->flush_keys();
}

void machine::clear_keys()
{
	_impl->clear_keys();
}

bool machine::key_held(const int row, const int col) const noexcept
{
	if (row < 0 || row > 7 || col < 0 || col > 7) return false;
	return (_impl->state.key_matrix[row] & (1u << col)) == 0;
}

void machine::press_restore()
{
	_impl->push_key({impl::restore_row, 0, true});
}

result<> machine::load_crt(const std::span<const uint8_t> image)
{
	if (const auto loaded = _impl->state.cart.load(image); !loaded) return loaded;
	_impl->state.reset(); // cold-start so the machine boots from the cartridge
	return {};
}

void machine::eject_crt()
{
	_impl->state.cart.eject();
	_impl->state.reset();
}

// ===========================================================================
// Disk drive (device 8)
//
// Rather than emulate the IEC bus and a 1541, the KERNAL LOAD routine is
// serviced directly from the mounted image. The trap sits at $F4A5, the
// default target of the LOAD vector at $0330, so a program that installs its
// own fastloader over that vector is left alone.
// ===========================================================================

namespace
{
	// Zero page, as SETNAM/SETLFS and the LOAD routine leave it.
	constexpr uint16_t ZP_STATUS = 0x90; // ST, the serial status byte
	constexpr uint16_t ZP_VERIFY = 0x93; // 0 = load, non-zero = verify
	constexpr uint16_t ZP_NAME_LEN = 0xB7;
	constexpr uint16_t ZP_SECONDARY = 0xB9;
	constexpr uint16_t ZP_DEVICE = 0xBA;
	constexpr uint16_t ZP_NAME_PTR = 0xBB;  // and $BC
	constexpr uint16_t ZP_END_ADDR = 0xAE;  // and $AF
	constexpr uint16_t ZP_LOAD_ADDR = 0xC3; // and $C4, the X/Y passed to LOAD

	constexpr uint8_t KERNAL_FILE_NOT_FOUND = 4;

	std::string pad_to(std::string text, const size_t width)
	{
		if (text.size() > width) text.resize(width);
		text.append(width - text.size(), ' ');
		return text;
	}

	// Render a directory as a BASIC program at $0801, which is what a real drive
	// sends for LOAD"$",8 and what makes the following LIST readable.
	std::vector<uint8_t> directory_listing(const disk_directory& dir)
	{
		std::vector<uint8_t> prg{0x01, 0x08};
		uint16_t address = 0x0801;

		const auto add_line = [&](const uint16_t number, const std::string& text)
		{
			address = static_cast<uint16_t>(address + 4 + text.size() + 1);
			prg.push_back(address & 0xFF);
			prg.push_back(static_cast<uint8_t>(address >> 8));
			prg.push_back(number & 0xFF);
			prg.push_back(static_cast<uint8_t>(number >> 8));
			for (const auto c : text) prg.push_back(static_cast<uint8_t>(c));
			prg.push_back(0);
		};

		add_line(0, "\x12\"" + pad_to(dir.name, 16) + "\" " + pad_to(dir.id, 2) + " 2A");

		for (const auto& entry : dir.entries)
		{
			const size_t digits = entry.blocks >= 100 ? 3 : entry.blocks >= 10 ? 2 : 1;
			std::string text(4 - digits, ' ');
			text += '"';
			text.append(entry.name.begin(), entry.name.end());
			text += '"';
			text.append(16 - std::min<size_t>(16, entry.name.size()), ' ');
			text += entry.closed() ? ' ' : '*';
			text += entry.type_name();
			if (entry.locked()) text += '<';
			add_line(entry.blocks, text);
		}

		add_line(dir.free_blocks, "BLOCKS FREE.");
		prg.push_back(0);
		prg.push_back(0);
		return prg;
	}

	// "@0:NAME,P" and friends: strip the drive prefix and the type/mode suffix.
	// The bytes stay PETSCII, as the drive compares them.
	std::string load_file_name(const machine_state* s)
	{
		const uint8_t length = s->RAM[ZP_NAME_LEN];
		const auto pointer = static_cast<uint16_t>(s->RAM[ZP_NAME_PTR] | s->RAM[ZP_NAME_PTR + 1] << 8);
		std::string name;
		for (int i = 0; i < length; ++i) name.push_back(static_cast<char>(s->RAM[static_cast<uint16_t>(pointer + i)]));

		const auto colon = name.find(':');
		if (colon != std::string::npos) name.erase(0, colon + 1);
		const auto comma = name.find(',');
		if (comma != std::string::npos) name.erase(comma);
		return name;
	}

	// The name autostart_disk types between LOAD's quotes for one a directory
	// stores. Between quotes the editor stores what it is given as screen codes
	// and BASIC reads back the PETSCII each one stands for, so only the bytes that
	// survive the trip, and that the drive does not take as punctuation, are typed
	// as themselves; the rest are typed as '?', which a drive matches with any one.
	std::string typed_load_name(const std::span<const uint8_t> name)
	{
		std::string typed;
		for (const uint8_t c : name)
		{
			const bool typeable = ((c >= 0x20 && c <= 0x5F) || (c >= 0xA1 && c <= 0xDF)) && c != '"' && c != ',' &&
			                      c != ':';
			typed.push_back(static_cast<char>(typeable ? c : '?'));
		}
		return typed;
	}

	std::span<const uint8_t> bytes_of(const std::string_view text)
	{
		return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
	}
}

bool machine_state::kernal_load()
{
	// Decline anything the ROM should still handle itself.
	if (cpu.a != 0) return false;            // VERIFY
	if (RAM[ZP_DEVICE] != 8) return false;   // tape, or a drive we are not modelling
	if (RAM[ZP_NAME_LEN] == 0) return false; // MISSING FILE NAME

	RAM[ZP_VERIFY] = 0;
	RAM[ZP_STATUS] = 0;

	const auto name = load_file_name(this);
	std::vector<uint8_t> prg;

	if (!autostart_entry.empty() && name == typed_load_name(autostart_entry))
	{
		// The LOAD autostart_disk typed reads the entry it was typed for, where a
		// drive would take the typed name as a pattern another file may match
		// first, or a leading '$' as the directory.
		prg = read_disk_file(disk, autostart_entry, name_match::exact).value();
		autostart_entry.clear();
	}
	else if (name.starts_with("$"))
	{
		if (const auto dir = read_disk_directory(disk)) prg = directory_listing(*dir);
	}
	else
	{
		prg = read_disk_file(disk, bytes_of(name)).value();
	}

	// Return through the RTS that the caller of LOAD is waiting on either way.
	const auto stack = [&](const uint8_t offset)
	{
		return RAM[0x0100 + ((cpu.sp + offset) & 0xFF)];
	};
	const auto ret = static_cast<uint16_t>(stack(1) | stack(2) << 8);
	cpu.sp = static_cast<uint8_t>(cpu.sp + 2);
	cpu.pc = static_cast<uint16_t>(ret + 1);

	if (prg.size() < 3)
	{
		cpu.a = KERNAL_FILE_NOT_FOUND;
		cpu.set_carry();
		return true;
	}

	// A secondary address of 0 is a relocating load: BASIC's own start address
	// wins over the one stored in the file.
	const auto file_addr = static_cast<uint16_t>(prg[0] | prg[1] << 8);
	const auto load_addr = RAM[ZP_SECONDARY] != 0
	                           ? file_addr
	                           : static_cast<uint16_t>(RAM[ZP_LOAD_ADDR] | RAM[ZP_LOAD_ADDR + 1] << 8);

	// Write straight to RAM: a load can never be diverted into the I/O area.
	const size_t payload = prg.size() - 2;
	for (size_t i = 0; i < payload; ++i) RAM[static_cast<uint16_t>(load_addr + i)] = prg[i + 2];
	update_memory_map(); // the program may have loaded over $00/$01

	const auto end = static_cast<uint16_t>(load_addr + payload);
	RAM[ZP_END_ADDR] = end & 0xFF;
	RAM[ZP_END_ADDR + 1] = static_cast<uint8_t>(end >> 8);
	RAM[ZP_STATUS] = 0x40; // EOI, which is what a completed transfer leaves
	cpu.a = 0;
	cpu.x = end & 0xFF;
	cpu.y = static_cast<uint8_t>(end >> 8);
	cpu.clear_carry();
	return true;
}

result<> machine::insert_disk(const std::span<const uint8_t> image)
{
	if (const auto probe = read_disk_directory(image); !probe) return probe.error();
	_impl->state.disk.assign(image.begin(), image.end());
	_impl->state.autostart_entry.clear();
	return {};
}

void machine::eject_disk()
{
	_impl->state.disk.clear();
	_impl->state.autostart_entry.clear();
}

bool machine::has_disk() const noexcept
{
	return !_impl->state.disk.empty();
}

// ===========================================================================
// Autostart: what a user types to start a program, typed for them
// ===========================================================================

namespace
{
	constexpr uint16_t ZP_KEYS_WAITING = 0xC6;
	constexpr uint16_t KEYBOARD_BUFFER = 0x0277;
	constexpr int KEYBOARD_BUFFER_SIZE = 10;
	constexpr uint16_t BASIC_START = 0x0801;
	// Long enough for the KERNAL's cold start; the autostart is abandoned after.
	constexpr int64_t BOOT_CYCLES = 10 * 985248;
	// How long typed text waits for the editor once it has taken a line.
	constexpr int64_t TYPING_CYCLES = 5 * 985248;

	void append(std::vector<uint8_t>& out, const std::string_view text)
	{
		for (const char c : text) out.push_back(static_cast<uint8_t>(c));
	}

	// RUN for a program that loads over BASIC's start, SYS to its address for one
	// that loads above it.
	void append_start_command(std::vector<uint8_t>& out, const uint16_t load, const size_t length)
	{
		if (load > BASIC_START) append(out, "SYS" + std::to_string(load));
		else if (load + length > BASIC_START) append(out, "RUN");
		else return; // under BASIC: a loader that starts itself, or data
		out.push_back(0x0D);
	}

	// A .p00 is a 26-byte "C64File" header in front of a .prg.
	std::span<const uint8_t> strip_p00(const std::span<const uint8_t> file)
	{
		constexpr size_t header = 26;
		if (file.size() > header + 2 && std::memcmp(file.data(), "C64File", 7) == 0) return file.subspan(header);
		return file;
	}
}

void machine_state::editor_waiting()
{
	if (!pending_prg.empty())
	{
		// Placed as LOAD"",8,1 places it, with BASIC's pointers set for a program
		// at its start, so RUN finds it and its variables start after it.
		const auto load = static_cast<uint16_t>(pending_prg[0] | pending_prg[1] << 8);
		const size_t length = pending_prg.size() - 2;
		std::memcpy(RAM + load, pending_prg.data() + 2, length);
		update_memory_map();
		if (load == BASIC_START)
		{
			const auto end = static_cast<uint16_t>(load + length);
			for (const int pointer : {0x2D, 0x2F, 0x31})
			{
				RAM[pointer] = end & 0xFF;
				RAM[pointer + 1] = static_cast<uint8_t>(end >> 8);
			}
		}
		append_start_command(typing, load, length);
		pending_prg.clear();
		typing_deadline = clock_ticks + TYPING_CYCLES;
	}

	if (typing.empty() || RAM[ZP_KEYS_WAITING] != 0) return;
	if (clock_ticks > typing_deadline)
	{
		typing.clear();
		return;
	}

	// One line at a time: the rest waits for the editor to ask again, after the
	// line has run.
	size_t count = 0;
	while (count < typing.size() && count < KEYBOARD_BUFFER_SIZE)
		if (typing[count++] == 0x0D) break;
	std::memcpy(RAM + KEYBOARD_BUFFER, typing.data(), count);
	RAM[ZP_KEYS_WAITING] = static_cast<uint8_t>(count);
	typing.erase(typing.begin(), typing.begin() + static_cast<std::ptrdiff_t>(count));
	typing_deadline = clock_ticks + TYPING_CYCLES;
}

void machine::type_text(const std::span<const uint8_t> petscii)
{
	if (petscii.empty()) return;
	auto& s = _impl->state;
	s.typing.insert(s.typing.end(), petscii.begin(), petscii.end());
	s.typing_deadline = std::max(s.typing_deadline, s.clock_ticks + TYPING_CYCLES);
}

result<> machine::autostart_disk(const std::span<const uint8_t> image, const std::span<const uint8_t> name)
{
	if (const auto probe = read_disk_directory(image); !probe) return probe.error();

	// A name an entry has, exactly as the directory stores it, starts that entry;
	// any other is a pattern, as LOAD takes one, and none is the first program.
	auto file = name.empty() ? result<std::vector<uint8_t>>(error::not_found)
	                         : read_disk_file(image, name, name_match::exact);
	const bool entry = file.has_value();
	if (!entry) file = read_disk_file(image, name);
	if (!file) return file.error();
	if (file->size() < 3) return error::malformed;
	if (const auto inserted = insert_disk(image); !inserted) return inserted;

	reset();
	auto& s = _impl->state;
	if (entry) s.autostart_entry.assign(name.begin(), name.end());

	append(s.typing, "LOAD\"");
	append(s.typing, name.empty() ? std::string("*") : typed_load_name(name));
	append(s.typing, "\",8,1");
	s.typing.push_back(0x0D);
	append_start_command(s.typing, static_cast<uint16_t>((*file)[0] | (*file)[1] << 8), file->size() - 2);
	s.typing_deadline = s.clock_ticks + BOOT_CYCLES;
	return {};
}

result<> machine::autostart_prg(const std::span<const uint8_t> program)
{
	const auto stripped = strip_p00(program);
	if (const auto checked = check_prg(stripped); !checked) return checked;

	reset();
	auto& s = _impl->state;
	s.pending_prg.assign(stripped.begin(), stripped.end());
	s.typing_deadline = s.clock_ticks + BOOT_CYCLES;
	return {};
}

result<> machine::autostart(const std::span<const uint8_t> file, const std::span<const uint8_t> entry)
{
	switch (identify(file))
	{
	case media_kind::disk: return autostart_disk(file, entry);
	case media_kind::tape:
	{
		// As for a disk: the entry stored under the name, else the name as a pattern.
		auto program = entry.empty() ? result<std::vector<uint8_t>>(error::not_found)
		                             : read_tape_file(file, entry, name_match::exact);
		if (!program) program = read_tape_file(file, entry);
		if (!program) return program.error();
		return autostart_prg(*program);
	}
	case media_kind::cartridge: return load_crt(file);
	case media_kind::program: return autostart_prg(file);
	case media_kind::sid: return load_sid(file);
	case media_kind::unknown: break;
	}
	return file.empty() ? error::empty : error::unrecognised;
}

bool machine::autostarting() const noexcept
{
	const auto& s = _impl->state;
	const bool pending = !s.pending_prg.empty() || !s.typing.empty();
	return pending && s.clock_ticks <= s.typing_deadline;
}

void machine::set_audio_enabled(const bool enabled)
{
	auto& s = _impl->state;
	s.audio_enabled = enabled;
	// Sync the SID's audio clock to the current CPU cycle so the first
	// generate_audio() call only renders one frame's worth of samples.
	s.sid.audio_cycle = s.clock_ticks;
}

void machine::set_sid_model(const sid_model model)
{
	_impl->state.sid.set_chip_model(model);
}

void machine::set_audio_sample_rate(const uint32_t hz)
{
	_impl->state.sid.set_sampling_parameters(_impl->state.sid.clock_rate(), hz);
}

uint32_t machine::audio_sample_rate() const noexcept
{
	return static_cast<uint32_t>(_impl->state.sid.sample_rate());
}

size_t machine::generate_audio(const std::span<int16_t> out)
{
	auto& s = _impl->state;
	if (!s.audio_enabled || out.empty()) return 0;

	const int64_t now = s.clock_ticks;
	const int64_t start = s.sid.audio_cycle;
	int64_t cycles = now - start;
	s.sid.audio_cycle = now;
	if (cycles <= 0) return 0;
	// Guard against a huge span (e.g. after a reset) narrowing badly and stalling.
	constexpr int64_t max_cycles = 1'000'000;
	if (cycles > max_cycles) cycles = max_cycles;

	// More than a run of a million cycles ever makes at the highest rate.
	const auto room = static_cast<int>(std::min<size_t>(out.size(), 1u << 20));
	s.sid.begin_frame();
	return static_cast<size_t>(std::max(0, s.sid.clock(static_cast<int>(cycles), out.data(), start, room)));
}

sid_snapshot machine::capture_sid() const noexcept
{
	const auto& s = _impl->state;
	sid_snapshot out;
	std::memcpy(out.regs, s.sid_regs, sizeof(out.regs));
	std::memcpy(out.writes, s.sid_writes, sizeof(out.writes));
	for (int v = 0; v < 3; ++v) out.envelope[v] = s.sid.envelope_level(v);
	return out;
}

void machine::set_sid_voice_muted(const int voice, const bool muted)
{
	_impl->state.sid.set_voice_muted(voice, muted);
}

bool machine::sid_voice_muted(const int voice) const noexcept
{
	return _impl->state.sid.voice_muted(voice);
}

namespace
{
	// PSID/RSID player driver memory layout. Everything lives in the cassette
	// buffer and the free bytes around it so that the text screen at $0400 stays
	// available for the player's own display.
	constexpr uint16_t SID_NMI_HANDLER = 0x0334;
	constexpr uint16_t SID_IRQ_HANDLER = 0x0340; // simple handler (regs saved by kernal)
	constexpr uint16_t SID_IRQ_FULL = 0x0360;    // full handler (saves its own regs)
	constexpr uint16_t SID_DRIVER = 0x0390;      // main driver

	uint16_t sid_be16(const uint8_t* p)
	{
		return static_cast<uint16_t>((p[0] << 8) | p[1]);
	}
	uint32_t sid_be32(const uint8_t* p)
	{
		return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) | p[3];
	}

	// Select the $0001 memory configuration a routine at `addr` needs so that the
	// right ROMs/I/O are banked in when it runs.
	uint8_t sid_io_map(uint16_t addr, bool is_rsid)
	{
		if (is_rsid || addr == 0) return 0x37;
		if (addr < 0xA000) return 0x37;
		if (addr < 0xD000) return 0x36;
		if (addr >= 0xE000) return 0x35;
		return 0x34;
	}

	// --- The player's text front end ----------------------------------------

	// One of the header's 32-byte fields as text: up to its NUL, anything
	// unprintable as a space, and the padding trimmed.
	std::string sid_header_text(const uint8_t* src)
	{
		std::string text;
		for (int i = 0; i < 32 && src[i] != 0; ++i)
			text.push_back(src[i] >= 0x20 && src[i] < 0x7F ? static_cast<char>(src[i]) : ' ');
		while (!text.empty() && text.back() == ' ') text.pop_back();
		return text;
	}

	// The player paints its fields from NUL-terminated copies.
	void copy_text(char (&out)[33], const std::string& text)
	{
		const auto length = std::min<size_t>(text.size(), 32);
		std::memcpy(out, text.data(), length);
		out[length] = '\0';
	}

	// A validated PSID/RSID image: the header as read_sid_tune() reports it, plus
	// where the C64 program sits in the file and the header's speed word.
	struct sid_image
	{
		sid_tune info;
		std::span<const uint8_t> program;
		uint32_t speed = 0;
	};

	error read_sid_image(const std::span<const uint8_t> file, sid_image& out)
	{
		const auto* const data = file.data();
		const auto size = file.size();
		if (size == 0) return error::empty;

		constexpr uint32_t PSID = 0x50534944; // "PSID"
		constexpr uint32_t RSID = 0x52534944; // "RSID"
		const uint32_t magic = size >= 4 ? sid_be32(data) : 0;
		if (magic != PSID && magic != RSID) return error::unrecognised;
		if (size < 0x7C) return error::truncated;

		sid_tune& info = out.info;
		info.rsid = magic == RSID;
		info.version = sid_be16(data + 4);
		const uint16_t data_offset = sid_be16(data + 6);
		if (data_offset < 0x76) return error::malformed;
		if (data_offset >= size) return error::truncated;

		const uint16_t load_address = sid_be16(data + 8);
		uint16_t init_address = sid_be16(data + 10);
		const uint16_t songs = sid_be16(data + 14);
		const uint16_t start_song = sid_be16(data + 16);
		const uint16_t flags = info.version >= 2 ? sid_be16(data + 118) : 0;

		auto program = file.subspan(data_offset);
		uint16_t actual_load = load_address;
		if (load_address == 0)
		{
			if (program.size() < 2) return error::truncated;
			actual_load = static_cast<uint16_t>(program[0] | (program[1] << 8));
			program = program.subspan(2);
		}
		if (init_address == 0) init_address = actual_load;
		if (static_cast<size_t>(actual_load) + program.size() > machine_state::RAM_SIZE) return error::malformed;

		// The header fields are untrusted, so clamp the tune count into a range
		// the driver's LDA #song can encode.
		info.songs = songs > 0 ? (songs < 256 ? songs : 256) : 1;
		info.start_song = start_song ? start_song : 1;
		if (info.start_song > info.songs) info.start_song = info.songs;
		info.chip_8580 = ((flags >> 4) & 0x03) == 2;
		info.ntsc = ((flags >> 2) & 0x03) == 2;
		info.load_address = actual_load;
		info.init_address = init_address;
		info.play_address = sid_be16(data + 12);
		info.title = sid_header_text(data + 0x16);
		info.author = sid_header_text(data + 0x36);
		info.released = sid_header_text(data + 0x56);

		out.program = program;
		out.speed = sid_be32(data + 18);
		return error::none;
	}

	// A 1 KB page in VIC bank 0 for the player's text screen that the tune image
	// does not sit in. $0400 is the usual answer; a tune loading there pushes the
	// screen out of its way.
	uint16_t sid_player_screen_base(uint16_t load, size_t len)
	{
		constexpr uint16_t candidates[] = {0x0400, 0x0800, 0x0C00, 0x3C00, 0x3800};
		const uint32_t end = load + static_cast<uint32_t>(len);
		for (const uint16_t base : candidates)
			if (end <= base || load >= base + 0x0400u) return base;
		return 0x0400;
	}

	// Text mode, screen at the player's page, characters from the ROM at $1000,
	// black border and background. Re-asserted every frame so the display
	// survives a tune that programs VIC registers of its own.
	void sid_player_setup_video(machine_state& s)
	{
		s.vic.regs[0x11] = 0x1B;
		s.vic.regs[0x16] = 0x08;
		s.vic.regs[0x18] = static_cast<uint8_t>(((s.sid_player.screen_base >> 10) << 4) | 0x04);
		s.vic.regs[0x20] = 0;
		s.vic.regs[0x21] = 0;
		s.cia2.regs[0] = 0x03; // VIC bank 0
		s.cia2.regs[2] = 0x3F;
	}

	uint8_t sid_screen_code(char c)
	{
		const auto u = static_cast<unsigned char>(c);
		if (u >= 'a' && u <= 'z') return static_cast<uint8_t>(u - 'a' + 1);
		if (u >= 'A' && u <= 'Z') return static_cast<uint8_t>(u - 'A' + 1);
		if (u >= 0x20 && u <= 0x3F) return u; // space through '?' share their codes
		if (u == '[') return 27;
		if (u == ']') return 29;
		return 32;
	}

	// Writes screen codes and colour nybbles straight into the memory the VIC
	// reads, clipping at the edges of the 40x25 display.
	struct sid_screen
	{
		uint8_t* ram;
		uint8_t* colour;
		uint16_t base;

		void put(int x, int y, uint8_t code, uint8_t colour_index) const
		{
			if (x < 0 || x >= 40 || y < 0 || y >= 25) return;
			const int i = y * 40 + x;
			ram[base + i] = code;
			colour[i] = colour_index;
		}

		void text(int x, int y, const char* s, uint8_t colour_index) const
		{
			for (int i = 0; s[i]; ++i) put(x + i, y, sid_screen_code(s[i]), colour_index);
		}
	};

	constexpr uint8_t SID_UI_BLOCK = 0xA0;  // reversed space: a solid block
	constexpr uint8_t SID_UI_TROUGH = 0x40; // horizontal line: the empty meter

	void sid_player_paint(machine_state& s)
	{
		sid_player_state& p = s.sid_player;
		sid_player_setup_video(s);

		const sid_screen w{s.RAM, s.color_ram, p.screen_base};
		for (int i = 0; i < 1000; ++i)
		{
			s.RAM[p.screen_base + i] = 32;
			s.color_ram[i] = 14;
		}

		w.text(7, 1, "*** LIB64 SID PLAYER ***", 7);

		w.text(2, 3, "NAME", 12);
		w.text(11, 3, p.title, 1);
		w.text(2, 4, "AUTHOR", 12);
		w.text(11, 4, p.author, 1);
		w.text(2, 5, "RELEASED", 12);
		w.text(11, 5, p.released, 1);

		char field[16];
		const int64_t elapsed = (s.clock_ticks - p.start_ticks) / p.clock_hz;
		w.text(2, 7, "CHIP", 12);
		w.text(11, 7, p.chip_8580 ? "8580" : "6581", 3);
		w.text(20, 7, "TIMING", 12);
		w.text(29, 7, p.timed_by_cia ? "CIA" : "VBLANK", 3);
		w.text(2, 8, "TIME", 12);
		std::snprintf(field, sizeof(field), "%02d:%02d", static_cast<int>((elapsed / 60) % 100),
		              static_cast<int>(elapsed % 60));
		w.text(11, 8, field, 3);

		// Sub-tunes. Nine fit the number keys, which is more than almost every
		// tune uses; any beyond that are shown as a count.
		w.text(2, 10, "TRACK", 12);
		const int shown = p.songs < 9 ? p.songs : 9;
		for (int i = 0; i < shown; ++i)
		{
			const bool selected = i + 1 == p.song;
			const uint8_t reverse = selected ? 0x80 : 0;
			const uint8_t colour = selected ? 1 : 12;
			const int x = 10 + i * 3;
			w.put(x, 10, static_cast<uint8_t>(32 | reverse), colour);
			w.put(x + 1, 10, static_cast<uint8_t>((0x31 + i) | reverse), colour);
			w.put(x + 2, 10, static_cast<uint8_t>(32 | reverse), colour);
		}
		if (p.songs > shown)
		{
			std::snprintf(field, sizeof(field), "+%d", p.songs - shown);
			w.text(10 + shown * 3, 10, field, 11);
		}

		// Live voice meters. The registers are write-only, so the envelope level
		// comes from the chip itself; it is what makes a voice audible.
		for (int v = 0; v < 3; ++v)
		{
			const int y = 12 + v;
			const uint8_t env = s.sid.envelope_level(v);
			const uint8_t ctrl = s.sid_regs[v * 7 + 4];
			p.peak[v] = env > p.peak[v] ? env : static_cast<uint8_t>(p.peak[v] > 6 ? p.peak[v] - 6 : 0);

			const int filled = env * 16 / 256;
			const int peak = p.peak[v] * 16 / 256;
			std::snprintf(field, sizeof(field), "V%d", v + 1);
			w.text(2, y, field, 12);
			w.put(5, y, sid_screen_code('['), 11);
			for (int i = 0; i < 16; ++i)
			{
				const uint8_t colour = i < 9 ? 5 : i < 13 ? 7 : 2;
				if (i < filled) w.put(6 + i, y, SID_UI_BLOCK, colour);
				else if (i == peak) w.put(6 + i, y, SID_UI_BLOCK, 1);
				else w.put(6 + i, y, SID_UI_TROUGH, 11);
			}
			w.put(22, y, sid_screen_code(']'), 11);

			const char* wave = (ctrl & 0x80)   ? "NOISE"
			                   : (ctrl & 0x40) ? "PULSE"
			                   : (ctrl & 0x20) ? "SAW"
			                   : (ctrl & 0x10) ? "TRI"
			                                   : "OFF";
			w.text(24, y, wave, (ctrl & 0x01) ? 7 : 11);
			std::snprintf(field, sizeof(field), "%04X",
			              static_cast<unsigned>(s.sid_regs[v * 7] | (s.sid_regs[v * 7 + 1] << 8)));
			w.text(31, y, field, 11);
		}

		w.text(2, 16, "VOLUME", 12);
		const int volume = s.sid_regs[0x18] & 0x0F;
		for (int i = 0; i < 15; ++i) w.put(11 + i, 16, i < volume ? SID_UI_BLOCK : SID_UI_TROUGH, i < volume ? 3 : 11);

		w.text(2, 22, "1-9", 7);
		w.text(6, 22, "SELECT TRACK", 12);
		w.text(2, 23, "X", 7);
		w.text(6, 23, "STOP AND RETURN TO BASIC", 12);
	}

	// The player's only controls: 1-9 pick a sub-tune and X stops it.
	constexpr key sid_song_keys[] = {key::digit_1, key::digit_2, key::digit_3, key::digit_4, key::digit_5,
	                                 key::digit_6, key::digit_7, key::digit_8, key::digit_9};

	bool sid_key_pressed_now(const machine_state& s, const key k)
	{
		const key_position at = key_positions(k).positions[0];
		const uint8_t mask = static_cast<uint8_t>(1 << at.col); // matrix bits are active low
		return (s.key_matrix[at.row] & mask) == 0 && (s.sid_player.prev_keys[at.row] & mask) != 0;
	}

	void sid_player_step(machine& m)
	{
		machine_state& s = detail::machine_access::state(m);
		sid_player_state& p = s.sid_player;

		int select = 0;
		for (int i = 0; i < 9 && i < p.songs; ++i)
			if (sid_key_pressed_now(s, sid_song_keys[i])) select = i + 1;
		const bool stop = sid_key_pressed_now(s, key::x);
		std::memcpy(p.prev_keys, s.key_matrix, sizeof(p.prev_keys));

		// The tune was read once already, so another of its sub-tunes plays.
		if (stop) m.stop_sid();
		else if (select && select != p.song) (void)m.sid_select_song(select);
		else sid_player_paint(s);
	}
}

result<sid_tune> lib64::read_sid_tune(const std::span<const uint8_t> file)
{
	sid_image image;
	if (const auto failure = read_sid_image(file, image); failure != error::none) return failure;
	return std::move(image.info);
}

result<> machine::load_sid(const std::span<const uint8_t> file, const int song)
{
	sid_image image;
	if (const auto failure = read_sid_image(file, image); failure != error::none) return failure;

	const sid_tune& info = image.info;
	const bool is_rsid = info.rsid;
	const bool is_ntsc = info.ntsc;
	const uint16_t actual_load = info.load_address;
	const uint16_t init_address = info.init_address;
	const uint16_t play_address = info.play_address;
	const uint32_t speed = image.speed;

	// 1-based song selection; fall back to the file's default.
	int song_number = song > 0 ? song : info.start_song;
	if (song_number > info.songs) song_number = info.songs;
	if (song_number < 1) song_number = 1;
	const uint8_t song0 = static_cast<uint8_t>(song_number - 1);

	auto& s = _impl->state;

	// Fresh machine, then load the tune image and the player driver.
	s.reset();
	s.sid.set_chip_model(info.chip_8580 ? sid_model::mos8580 : sid_model::mos6581);
	// An NTSC tune's frequencies were written for the NTSC clock: run the chip
	// at it, so the pitch is right, and the play routine at NTSC rates below.
	s.sid.set_sampling_parameters(is_ntsc ? ntsc_clock_hz : pal_clock_hz, s.sid.sample_rate());

	std::memcpy(s.RAM + actual_load, image.program.data(), image.program.size());

	const bool use_cia = ((speed >> (song0 < 32 ? song0 : 31)) & 1) != 0;
	// The KERNAL's 60 Hz timer for a CIA-timed tune. The emulated VIC is PAL, so
	// an NTSC tune timed by the vertical blank gets a CIA timer at the NTSC frame
	// rate instead (263 lines of 65 cycles) rather than PAL's 50 Hz raster IRQ.
	const bool ntsc_vblank = is_ntsc && !use_cia;
	const uint16_t timer = ntsc_vblank ? 263 * 65 : is_ntsc ? 0x4295 : 0x4025;
	const uint8_t init_io = sid_io_map(init_address, is_rsid);
	const uint8_t play_io = sid_io_map(play_address, is_rsid);

	auto emit = [&](uint16_t addr, std::initializer_list<int> bytes)
	{
		uint16_t p = addr;
		for (const int b : bytes) s.RAM[p++] = static_cast<uint8_t>(b);
	};

	// NMI handler: RTI.
	emit(SID_NMI_HANDLER, {0x40});

	// Simple IRQ handler (entered via the kernal, which already saved A/X/Y).
	{
		uint16_t p = SID_IRQ_HANDLER;
		auto put = [&](std::initializer_list<int> b)
		{
			for (int v : b) s.RAM[p++] = static_cast<uint8_t>(v);
		};
		if (play_address != 0)
		{
			put({0xA5, 0x01, 0x48});                                      // LDA $01; PHA
			put({0xA9, play_io, 0x85, 0x01});                             // LDA #play_io; STA $01
			put({0xA9, 0x00});                                            // LDA #$00
			put({0x20, play_address & 0xFF, (play_address >> 8) & 0xFF}); // JSR play
			put({0x68, 0x85, 0x01});                                      // PLA; STA $01
		}
		put({0xA9, 0xFF, 0x8D, 0x19, 0xD0});       // LDA #$FF; STA $D019
		put({0xAD, 0x0D, 0xDC});                   // LDA $DC0D
		put({0x68, 0xA8, 0x68, 0xAA, 0x68, 0x40}); // PLA;TAY;PLA;TAX;PLA;RTI
	}

	// Full IRQ handler (saves its own registers; used via the hardware vector).
	{
		uint16_t p = SID_IRQ_FULL;
		auto put = [&](std::initializer_list<int> b)
		{
			for (int v : b) s.RAM[p++] = static_cast<uint8_t>(v);
		};
		put({0x48, 0x8A, 0x48, 0x98, 0x48}); // PHA;TXA;PHA;TYA;PHA
		if (play_address != 0)
		{
			put({0xA5, 0x01, 0x48});
			put({0xA9, play_io, 0x85, 0x01});
			put({0xA9, 0x00});
			put({0x20, play_address & 0xFF, (play_address >> 8) & 0xFF});
			put({0x68, 0x85, 0x01});
		}
		put({0xA9, 0xFF, 0x8D, 0x19, 0xD0});
		put({0xAD, 0x0D, 0xDC});
		put({0x68, 0xA8, 0x68, 0xAA, 0x68, 0x40});
	}

	// Main driver at $0400.
	{
		uint16_t p = SID_DRIVER;
		auto put = [&](std::initializer_list<int> b)
		{
			for (int v : b) s.RAM[p++] = static_cast<uint8_t>(v);
		};
		put({0x78});                                           // SEI
		put({0xA9, 0x00, 0x8D, 0x1A, 0xD0});                   // LDA #0; STA $D01A
		put({0xAD, 0x19, 0xD0, 0x8D, 0x19, 0xD0});             // LDA $D019; STA $D019
		put({0xA9, 0x7F, 0x8D, 0x0D, 0xDC, 0x8D, 0x0D, 0xDD}); // LDA #$7F; STA $DC0D; STA $DD0D
		put({0xAD, 0x0D, 0xDC, 0xAD, 0x0D, 0xDD});             // LDA $DC0D; LDA $DD0D
		put({0xA9, 0x0F, 0x8D, 0x18, 0xD4});                   // LDA #$0F; STA $D418 (max volume)
		put({0xA9, timer & 0xFF, 0x8D, 0x04, 0xDC});           // set CIA1 timer A latch
		put({0xA9, (timer >> 8) & 0xFF, 0x8D, 0x05, 0xDC});
		put({0xA9, init_io, 0x85, 0x01});                                          // LDA #init_io; STA $01
		put({0xA9, song0, 0x20, init_address & 0xFF, (init_address >> 8) & 0xFF}); // LDA #song; JSR init
		put({0xA9, 0x37, 0x85, 0x01});                                             // LDA #$37; STA $01
		if (play_address != 0)
		{
			if (use_cia || ntsc_vblank)
			{
				put({0xA9, 0x81, 0x8D, 0x0D, 0xDC}); // enable CIA1 timer A IRQ
				put({0xA9, 0x01, 0x8D, 0x0E, 0xDC}); // start CIA1 timer A
			}
			else
			{
				put({0xA9, 0x1B, 0x8D, 0x11, 0xD0}); // VIC raster IRQ setup
				put({0xA9, 0x00, 0x8D, 0x12, 0xD0});
				put({0xA9, 0x01, 0x8D, 0x1A, 0xD0});
			}
		}
		else
		{
			put({0xA9, 0x01, 0x8D, 0x0E, 0xDC}); // just start CIA1 timer A
		}
		put({0x58}); // CLI
		const uint16_t idle = p;
		put({0x4C, idle & 0xFF, (idle >> 8) & 0xFF}); // JMP * (idle loop)
	}

	// Hardware vectors ($FFFA-$FFFF) and software vectors ($0314-$0319).
	emit(0xFFFA, {SID_NMI_HANDLER & 0xFF, (SID_NMI_HANDLER >> 8) & 0xFF, SID_DRIVER & 0xFF, (SID_DRIVER >> 8) & 0xFF,
	              SID_IRQ_FULL & 0xFF, (SID_IRQ_FULL >> 8) & 0xFF});
	emit(0x0314, {SID_IRQ_HANDLER & 0xFF, (SID_IRQ_HANDLER >> 8) & 0xFF, SID_IRQ_HANDLER & 0xFF,
	              (SID_IRQ_HANDLER >> 8) & 0xFF, SID_NMI_HANDLER & 0xFF, (SID_NMI_HANDLER >> 8) & 0xFF});

	// Memory configuration + CPU state to enter the driver.
	s.RAM[0x0001] = 0x35;
	s.update_memory_map();
	s.cpu.pc = SID_DRIVER;
	s.cpu.a = song0;
	s.cpu.x = 0;
	s.cpu.y = 0;
	s.cpu.sp = 0xFF;
	s.cpu.status = FLAG_CONSTANT | FLAG_INTERRUPT;

	// Front end: remember the tune so another sub-tune can be started, copy the
	// header's metadata and put the screen somewhere the tune does not occupy.
	sid_player_state& p = s.sid_player;
	p.active = true;
	p.file.assign(file.begin(), file.end());
	copy_text(p.title, info.title);
	copy_text(p.author, info.author);
	copy_text(p.released, info.released);
	p.chip_8580 = info.chip_8580;
	p.timed_by_cia = use_cia;
	p.songs = info.songs;
	p.song = song_number;
	p.start_ticks = s.clock_ticks;
	p.clock_hz = is_ntsc ? ntsc_clock_hz : pal_clock_hz;
	p.screen_base = sid_player_screen_base(actual_load, image.program.size());
	sid_player_setup_video(s);
	sid_player_paint(s);

	set_audio_enabled(true);
	return {};
}

bool machine::sid_player_active() const noexcept
{
	return _impl->state.sid_player.active;
}

int machine::sid_song_count() const noexcept
{
	const auto& p = _impl->state.sid_player;
	return p.active ? p.songs : 0;
}

int machine::sid_song() const noexcept
{
	const auto& p = _impl->state.sid_player;
	return p.active ? p.song : 0;
}

result<> machine::sid_select_song(const int song)
{
	const sid_player_state& p = _impl->state.sid_player;
	if (!p.active) return error::no_media;
	if (song < 1 || song > p.songs) return error::out_of_range;
	// load_sid resets the machine, which clears the player state, so work from a
	// copy of the tune rather than from the member it is about to destroy.
	const std::vector<uint8_t> file = p.file;
	return load_sid(file, song);
}

void machine::stop_sid()
{
	_impl->state.reset(); // also clears the player state
	set_audio_enabled(true);
}
