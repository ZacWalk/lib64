#pragma once

// lib64 by Zac Walker
//
// Machine introspection behind lib64::machine::capture_debug and peek: a
// side-effect-free snapshot of the CPU, banking, VIC-II, CIA and SID state plus
// a disassembly window around the program counter (lib64/debug.h).
//
// Nothing here perturbs the machine. Registers that would latch or clear on a
// real read (CIA $DC0D, VIC $D019, ...) are taken from the emulated chip state
// rather than by reading the bus.

#include <cstddef>
#include <cstdint>

#include "lib64/debug.h"

namespace lib64
{
	struct machine_state;

	// Format the instruction whose opcode and operand bytes are in `bytes[3]`, as
	// it would read at `address` (branch targets are resolved). Returns the
	// instruction length in bytes (1-3).
	int disassemble_6502(uint16_t address, const uint8_t bytes[3], char* out, size_t out_size);

	// Read a byte through the current banking map without any I/O side effects.
	// Addresses that select an I/O register return the RAM hidden underneath.
	uint8_t debug_peek(const machine_state* s, uint16_t address);

	// Side-effect-free peek from any named address space.
	uint8_t debug_peek_space(const machine_state* s, memory_space space, uint16_t address);

	void debug_capture(const machine_state* s, debug_snapshot& out);
}
