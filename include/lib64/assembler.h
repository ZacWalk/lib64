#pragma once

// lib64 by Zac Walker
//
// Two-pass 6502 assembler built on the emulator's shared opcode table.
// Platform independent: the caller supplies source text (and an optional file
// reader for INCLUDE / INCBIN) and receives machine code, segments, symbols,
// source-line locations and diagnostics. Nothing throws but allocation.

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lib64
{
	struct assembler_error
	{
		int line = 0;     // 1-based source line
		std::string file; // filename supplied in options or via INCLUDE
		std::string message;
	};

	struct assembler_symbol
	{
		std::string name; // normalised upper-case symbol name
		std::uint16_t address = 0;
		bool is_equate = false; // true for NAME = expr / EQU, false for address labels
		int line = 0;           // 1-based source line where defined
		std::string file;
	};

	struct source_location
	{
		std::uint16_t address = 0;
		std::uint16_t length = 0; // bytes emitted by this source line
		int line = 0;             // 1-based source line
		std::string file;
	};

	struct assembled_segment
	{
		std::uint16_t origin = 0;
		std::vector<std::uint8_t> bytes;
	};

	// Optional context for assemble(): file name for diagnostics/source map, and a
	// callback that loads files named by INCLUDE or INCBIN (empty optional if not found).
	struct assembler_options
	{
		std::string filename;
		std::function<std::optional<std::vector<std::uint8_t>>(std::string_view)> read_file;
	};

	struct assembler_result
	{
		bool ok = false;
		std::uint16_t origin = 0;                // load address of the first emitted byte
		std::vector<std::uint8_t> bytes;         // contiguous output from origin (ORG gaps zero-filled)
		std::vector<assembled_segment> segments; // emitted ORG segments without gap padding
		std::vector<assembler_symbol> symbols;   // labels and equates
		std::vector<source_location> source_map; // emitted address ranges -> source file:line
		std::vector<assembler_error> errors;     // all errors when !ok
		std::string error;                       // first error message when !ok
		int error_line = 0;                      // 1-based source line of first error
	};

	// Assembles 6502 source text into machine code.
	//
	// Supported syntax (case-insensitive for mnemonics, directives and symbols):
	//   * Labels:      name:  or  bare name starting in column 1
	//   * Equates:     name = expr  |  name EQU expr  (also .equ / !equ)
	//   * Origin:      ORG expr  |  .org expr  |  !org expr  |  * = expr
	//   * Data:        BYTE/BYT/DB/DFB, WORD/DW, TEXT/ASC/ASCII, ASCIIZ, FILL/DS/RES
	//                  (bare, dot-prefixed or ACME bang-prefixed; strings encode to PETSCII)
	//   * Includes:    INCLUDE "file" (.include / !include), INCBIN/BINARY "file" (via options.read_file)
	//   * Comments:    ; to end of line
	//   * Numbers:     $hex, 0xhex, %binary, decimal, 'c' (PETSCII), * (line address)
	//   * Expressions: parentheses, unary + - ~ < >, binary * / % + - << >> & ^ |,
	//                  leading < (low byte) and > (high byte)
	//
	// Constant equates are resolved before instruction sizing, so zero-page equates
	// assemble to 2-byte zero-page instructions when the opcode supports that mode.
	assembler_result assemble(std::string_view source, const assembler_options& options = {});

	// Wraps assembled bytes in C64 .prg form (2-byte little-endian load address
	// followed by payload). When basic_stub is true and origin >= $0810, prepends
	// a tokenized "10 SYS <origin>" BASIC stub at $0801 padded out to origin so
	// LOAD"NAME",8,1 and RUN starts the program directly.
	std::vector<std::uint8_t> make_prg(std::uint16_t origin, std::span<const std::uint8_t> bytes,
	                                   bool basic_stub = false);
}
