#ifndef LIB64_BASIC_H
#define LIB64_BASIC_H

/* lib64 by Zac Walker
 *
 * Commodore BASIC V2 tokenizer: turns plain-text numbered BASIC listings (including {CLR}, {RED}, {3 DOWN}, {147} PETSCII
 * control codes) into a ready-to-load $0801 .prg image. Platform independent.
 *
 * A tokenization is written into the caller's memory, whose size the call says first: c64_tokenize_basic_size measures
 * the program, and c64_tokenize_basic writes it into a slice at least that long.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct c64_basic_result
{
	size_t prg_size; /* when ok: the .prg's size; c64_tokenize_basic's slice must hold at least this many bytes */
	uint32_t line_count;
	int32_t error_line; /* 1-based source line of the error */
	bool ok;
	dd_error error; /* the error when ok is false: DD_MALFORMED and its message */
} c64_basic_result;

/* Measures the tokenization of a numbered Commodore BASIC V2 program into *out: its size, its line count, and any error.
   Follows C64 editing rules: lines are ordered by line number, a repeated line number replaces the previous line, and a
   bare line number removes it. Letters outside quotes map to unshifted PETSCII keywords and identifiers; inside quotes,
   {NAME}, {N NAME}, {NAME*N} and {code} expand to PETSCII control bytes. scratch holds the call's drafts, and is restored
   before it returns: DD_NO_MEMORY when it refuses. A source error is ok false in *out, not a status. */
dd_status c64_tokenize_basic_size(dd_string source, dd_arena* scratch, c64_basic_result* out);

/* Tokenizes the same program into prg - a $0801 PRG: its 2-byte load address, the tokenized lines, and $00 $00 - which
   must hold out->prg_size bytes, as c64_tokenize_basic_size gave: DD_TOO_SMALL, writing nothing, when it does not. */
dd_status c64_tokenize_basic(dd_string source, dd_arena* scratch, dd_slice_u8 prg, c64_basic_result* out);

#ifdef __cplusplus
}
#endif

#endif
