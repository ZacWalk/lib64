#pragma once

// lib64 by Zac Walker
//
// Commodore BASIC V2 tokenizer: turns plain-text numbered BASIC listings
// (including {CLR}, {RED}, {3 DOWN}, {147} PETSCII control codes) into a
// ready-to-load $0801 .prg image. Platform independent; nothing throws but
// allocation.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lib64
{
	struct basic_result
	{
		bool ok = false;
		std::vector<std::uint8_t> prg; // 2-byte $0801 load address + tokenized BASIC lines + $00 $00
		int line_count = 0;
		std::string error;
		int error_line = 0; // 1-based source line of the error
	};

	// Tokenizes a numbered Commodore BASIC V2 program into a $0801 PRG.
	// Follows C64 editing rules: lines are ordered by line number, a repeated line
	// number replaces the previous line, and a bare line number removes it.
	// Letters outside quotes map to unshifted PETSCII keywords/identifiers; inside
	// quotes, {NAME}, {N NAME}, {NAME*N} and {code} expand to PETSCII control bytes.
	basic_result tokenize_basic(std::string_view source);
}
