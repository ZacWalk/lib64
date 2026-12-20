#ifndef LIB64_ASSEMBLER_H
#define LIB64_ASSEMBLER_H

/* lib64 by Zac Walker
 *
 * Two-pass 6502 assembler built on the emulator's shared opcode table. Platform independent: the caller supplies source
 * text, and a reader for the files INCLUDE and INCBIN name, and receives machine code, segments, symbols, source-line
 * locations and diagnostics. No call makes a system call.
 *
 * An assembly is a packed result (dd.h): made into the caller's dd_pack, returned const, and freed with dd_block_free
 * when the pack says it was allocated. A program in .prg form is written into the caller's slice, after a size query.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* The magic number and layout version of a packed assembly (dd_block). */
enum
{
	C64_ASSEMBLY_MAGIC = 0x43363405,
	C64_ASSEMBLY_VERSION = 2
};

/* An emitted ORG segment: its origin and its bytes, which lie in the assembly's block. */
typedef struct c64_assembled_segment
{
	dd_ref bytes;
	uint16_t origin;
	uint16_t pad; /* zero */
} c64_assembled_segment;

typedef struct c64_assembled_segment_list
{
	const c64_assembled_segment* p;
	size_t len;
} c64_assembled_segment_list;

/* A label or an equate. */
typedef struct c64_assembler_symbol
{
	dd_ref name; /* normalised upper-case symbol name */
	dd_ref file;
	int32_t line; /* 1-based source line where defined */
	uint16_t address;
	uint8_t is_equate; /* 1 for NAME = expr / EQU, 0 for address labels */
	uint8_t pad;       /* zero */
} c64_assembler_symbol;

typedef struct c64_assembler_symbol_list
{
	const c64_assembler_symbol* p;
	size_t len;
} c64_assembler_symbol_list;

/* An emitted address range and the source line it came from. */
typedef struct c64_source_location
{
	dd_ref file;
	int32_t line; /* 1-based source line */
	uint16_t address;
	uint16_t length; /* bytes emitted by this source line */
} c64_source_location;

typedef struct c64_source_location_list
{
	const c64_source_location* p;
	size_t len;
} c64_source_location_list;

/* A diagnostic. */
typedef struct c64_assembler_error
{
	dd_ref file;
	dd_ref message;
	int32_t line; /* 1-based source line */
} c64_assembler_error;

typedef struct c64_assembler_error_list
{
	const c64_assembler_error* p;
	size_t len;
} c64_assembler_error_list;

/* The result of an assembly. When ok is 0, errors holds every diagnostic and error_message the first. Every text in the
   block is followed by a zero byte. */
typedef struct c64_assembly
{
	dd_block block;
	dd_ref bytes;          /* contiguous output from origin (ORG gaps zero-filled) */
	dd_span segments;      /* c64_assembled_segment records: the emitted ORG segments, without gap padding */
	dd_span symbols;       /* c64_assembler_symbol records: labels and equates */
	dd_span source_map;    /* c64_source_location records: emitted address ranges and their source lines */
	dd_span errors;        /* c64_assembler_error records: every error, when ok is 0 */
	dd_ref error_message;  /* the first error's message; empty when ok */
	uint32_t error_status; /* a dd_status: DD_OK when ok, DD_MALFORMED when not */
	int32_t error_line;    /* 1-based source line of the first error */
	uint16_t origin;       /* load address of the first emitted byte */
	uint8_t ok;            /* 1 when the source assembled */
	uint8_t pad;           /* zero */
} c64_assembly;

/* The result's parts, which lie in its block. */
dd_view_u8 c64_assembly_bytes(const c64_assembly* assembly);
c64_assembled_segment_list c64_assembly_segments(const c64_assembly* assembly);
c64_assembler_symbol_list c64_assembly_symbols(const c64_assembly* assembly);
c64_source_location_list c64_assembly_source_map(const c64_assembly* assembly);
c64_assembler_error_list c64_assembly_errors(const c64_assembly* assembly);
/* The first error, as a status and its message (at most 255 bytes of it): DD_MALFORMED and the message when ok is 0,
   DD_OK and no text otherwise. */
dd_error c64_assembly_error(const c64_assembly* assembly);

/* Where the files INCLUDE and INCBIN name come from: the caller's, filled in by it. */
typedef struct c64_assembler_files
{
	/* Reads the file name names into *out: DD_OK with its bytes, which need only live until the call returns - the
	   assembler copies what it keeps - or another status, DD_NOT_FOUND for no such file, which the assembly reports as an
	   error of the line that named it. */
	dd_status (*read)(void* ctx, dd_string name, dd_view_u8* out);
	void* ctx;
} c64_assembler_files;

/* What c64_assemble may be told: the file name for diagnostics and the source map, and where included files come from. */
typedef struct c64_assembler_options
{
	dd_string filename;
	c64_assembler_files files; /* read null: INCLUDE and INCBIN fail */
} c64_assembler_options;

/* Assembles 6502 source text into pack, and the result to *out. options may be null. scratch holds the call's drafts,
   and is restored before it returns: DD_NO_MEMORY when it refuses, or as dd_pack says for the result. A source error is
   ok 0 in the result, not a status.

   Supported syntax (case-insensitive for mnemonics, directives and symbols):
     * Labels:      name:  or  bare name starting in column 1
     * Equates:     name = expr  |  name EQU expr  (also .equ / !equ)
     * Origin:      ORG expr  |  .org expr  |  !org expr  |  * = expr
     * Data:        BYTE/BYT/DB/DFB, WORD/DW, TEXT/ASC/ASCII, ASCIIZ, FILL/DS/RES
                    (bare, dot-prefixed or ACME bang-prefixed; strings encode to PETSCII)
     * Includes:    INCLUDE "file" (.include / !include), INCBIN/BINARY "file" (through options->files)
     * Comments:    ; to end of line
     * Numbers:     $hex, 0xhex, %binary, decimal, 'c' (PETSCII), * (line address)
     * Expressions: parentheses, unary + - ~ < >, binary * / % + - << >> & ^ |,
                    leading < (low byte) and > (high byte)

   Constant equates are resolved before instruction sizing, so zero-page equates assemble to 2-byte zero-page instructions
   when the opcode supports that mode. */
dd_status c64_assemble(dd_string source, const c64_assembler_options* options, dd_arena* scratch, dd_pack* pack,
                       const c64_assembly** out);

/* The size of the .prg c64_make_prg makes of length bytes from origin. */
size_t c64_prg_size(uint16_t origin, size_t length, bool basic_stub);
/* Writes bytes in .prg form - a 2-byte little-endian load address, then the payload - into out, and its size to
   *written: DD_TOO_SMALL, writing nothing, when out holds fewer than c64_prg_size bytes. When basic_stub is true and
   origin is $0810 or above, a tokenized "10 SYS <origin>" BASIC stub at $0801 goes before it, padded out to origin, so
   LOAD"NAME",8,1 and RUN starts the program directly. */
dd_status c64_make_prg(uint16_t origin, dd_view_u8 bytes, bool basic_stub, dd_slice_u8 out, size_t* written);

#ifdef __cplusplus
}
#endif

#endif
