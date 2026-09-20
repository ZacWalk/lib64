/* lib64 by Zac Walker
 *
 * The assembler and BASIC: encodings, directives, labels and diagnostics, a program assembled and run on the CPU, the
 * 64Ready dialect with included files read through the caller's table, .prg images with a BASIC stub, and BASIC V2
 * tokenized and run - each result taken every way a caller takes one.
 */

#include "c64_test.h"

#include <string.h>

static bool bytes_are(const c64_assembly* a, dd_view_u8 expect)
{
	return a != NULL && a->ok != 0 && dd_view_u8_eq(c64_assembly_bytes(a), expect);
}

static void test_encodings(dd_test* t)
{
	static const uint8_t immediate[] = {0xA9, 0x01, 0x8D, 0x00, 0x04};
	static const uint8_t zero_page[] = {0xA5, 0x10};
	static const uint8_t loop[] = {0xE8, 0xE0, 0x05, 0xD0, 0xFB, 0x8E, 0x00, 0x04};
	static const uint8_t data[] = {0x01, 0x02, 0x03, 0x04};
	const c64_assembly* a = c64_test_assemble(t, "LDA #$01\nSTA $0400", NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(immediate, sizeof immediate)), "ASM: immediate + absolute encode",
	                     __FILE__, __LINE__);
	c64_test_assembly_free(t, a);

	a = c64_test_assemble(t, ".org $0200\nLDA $10", NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(zero_page, sizeof zero_page)) && a->origin == 0x0200,
	                     "ASM: zero-page selected by value", __FILE__, __LINE__);
	c64_test_assembly_free(t, a);

	a = c64_test_assemble(t, "*=$0200\nloop: INX\n CPX #$05\n BNE loop\n STX $0400", NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(loop, sizeof loop)), "ASM: labels and relative branch", __FILE__,
	                     __LINE__);
	c64_test_assembly_free(t, a);

	a = c64_test_assemble(t, ".byte $01,$02\n.word $0403", NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(data, sizeof data)), "ASM: .byte and .word emit little-endian data",
	                     __FILE__, __LINE__);
	c64_test_assembly_free(t, a);
}

static void test_errors(dd_test* t)
{
	const c64_assembly* a = c64_test_assemble(t, "LDA #$01\nFOO $10", NULL);
	if (a == NULL)
	{
		return;
	}
	(void)dd_test_expect(t, a->ok == 0 && a->error_line == 2, "ASM: unknown mnemonic reports the error line", __FILE__,
	                     __LINE__);
	{
		const dd_error error = c64_assembly_error(a);
		const c64_assembler_error_list errors = c64_assembly_errors(a);
		(void)DD_EXPECT(t, error.status == DD_MALFORMED && error.text[0] != '\0');
		(void)DD_EXPECT(t, errors.len >= 1 && errors.p[0].line == 2);
		(void)DD_EXPECT(t, dd_status_from_u32(a->error_status) == DD_MALFORMED);
	}
	c64_test_assembly_free(t, a);

	a = c64_test_assemble(t, "LDA #$01", NULL);
	if (a != NULL)
	{
		const dd_error error = c64_assembly_error(a);
		(void)DD_EXPECT(t, a->ok != 0 && error.status == DD_OK && error.text[0] == '\0');
	}
	c64_test_assembly_free(t, a);
}

/* A small counting loop, assembled and run on the CPU: relative branches are position-independent, so loading at
   $0200 matches the *=$0200 origin. */
static void test_assembled_loop_runs(dd_test* t)
{
	const c64_assembly* a = c64_test_assemble(t, "*=$0200\n LDX #$00\nloop: INX\n CPX #$05\n BNE loop\n STX $0300",
	                                          NULL);
	c64_machine* m = c64_test_cpu_machine(t);
	if (a != NULL && m != NULL)
	{
		c64_test_cpu_run(m, c64_assembly_bytes(a));
		(void)dd_test_expect(t, a->ok != 0 && m->st.cpu.x == 0x05 && m->st.RAM[0x0300] == 0x05,
		                     "ASM: assembled loop runs on the CPU", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_assembly_free(t, a);
}

static dd_status read_included(void* ctx, dd_string name, dd_view_u8* out)
{
	static const char extra[] = "extra_lbl: !byte $55\n";
	static const uint8_t blob[] = {0xDE, 0xAD};
	uint32_t* reads = (uint32_t*)ctx;
	++*reads;
	if (c64_test_string_is(name, "extra.asm"))
	{
		*out = dd_view_u8_make((const uint8_t*)extra, sizeof extra - 1);
		return DD_OK;
	}
	if (c64_test_string_is(name, "blob.bin"))
	{
		*out = dd_view_u8_make(blob, sizeof blob);
		return DD_OK;
	}
	return DD_NOT_FOUND;
}

static const char dialect[] = "ZP_VAR = $10\n"
							  "BASE = $2000\n"
							  "SHAPES = BASE / 64\n"
							  "  ORG $0810\n"
							  "start\n"
							  "  LDA #SHAPES\n"
							  "  STA ZP_VAR\n"
							  "  LDA #<(msg+1)\n"
							  "  LDX #>(msg+1)\n"
							  "  INC ZP_VAR\n"
							  "  RTS\n"
							  "msg: ASCIIZ \"Hi\"\n"
							  "  FILL 3, $AA\n"
							  "  INCLUDE \"extra.asm\"\n"
							  "  ORG $0900\n"
							  "  INCBIN \"blob.bin\"\n";

/* The 64Ready dialect: bare directives, column-1 labels, zero-page equates resolved before sizing, expressions, PETSCII
   ASCIIZ, several ORG segments, INCLUDE and INCBIN through the caller's files, and make_prg with a BASIC SYS stub. */
static void test_dialect(dd_test* t)
{
	static const uint8_t blob[] = {0xDE, 0xAD};
	uint32_t reads = 0;
	c64_assembler_options options;
	const c64_assembly* a;
	memset(&options, 0, sizeof options);
	options.filename = dd_string_cstr("main.asm");
	options.files.read = read_included;
	options.files.ctx = &reads;
	a = c64_test_assemble(t, dialect, &options);
	if (a == NULL)
	{
		return;
	}
	{
		const dd_view_u8 bytes = c64_assembly_bytes(a);
		const c64_assembled_segment_list segments = c64_assembly_segments(a);
		const bool ok = a->ok != 0;
		/* LDA #$80 (2), STA $10 (2: zero page), LDA #< (2), LDX #> (2), INC $10 (2: zero page) and RTS (1): 11 bytes
		   before msg. */
		const bool zp_used = ok && bytes.len >= 11 && bytes.p[2] == 0x85 && bytes.p[3] == 0x10 && bytes.p[8] == 0xE6 &&
		                     bytes.p[9] == 0x10;
		/* ASCIIZ "Hi": PETSCII H ($48), I ($49), $00. */
		const bool petscii_ok = ok && bytes.len >= 18 && bytes.p[11] == 0x48 && bytes.p[12] == 0x49 &&
		                        bytes.p[13] == 0x00 && bytes.p[14] == 0xAA && bytes.p[16] == 0xAA &&
		                        bytes.p[17] == 0x55;
		const bool segs_ok = ok && segments.len == 2 && segments.p[0].origin == 0x0810 &&
		                     segments.p[1].origin == 0x0900 &&
		                     dd_view_u8_eq(dd_block_bytes(&a->block, segments.p[1].bytes),
		                                   dd_view_of(blob, sizeof blob));
		c64_test_bytes prg = c64_test_make_prg(t, a->origin, bytes, true);
		const bool stub_ok = prg.p != NULL && prg.len > bytes.len && prg.p[0] == 0x01 && prg.p[1] == 0x08 &&
		                     prg.p[6] == 0x9E;
		(void)dd_test_expect(t, zp_used, "ASM: pre-pass equates select zero-page addressing and INC stays an opcode",
		                     __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     petscii_ok && segs_ok && c64_assembly_symbols(a).len != 0 &&
		                         c64_assembly_source_map(a).len != 0,
		                     "ASM: PETSCII ASCIIZ, FILL, INCLUDE, INCBIN, segments, symbols and source map", __FILE__,
		                     __LINE__);
		(void)dd_test_expect(t, stub_ok, "ASM: make_prg prepends tokenized 10 SYS stub at $0801", __FILE__, __LINE__);
		(void)DD_EXPECT(t, reads == 2);
		(void)DD_EXPECT(t, c64_test_string_is(dd_block_string(&a->block, c64_assembly_source_map(a).p[0].file),
		                                      "main.asm"));
		c64_test_bytes_free(t, &prg);
	}
	c64_test_assembly_free(t, a);
}

/* An INCLUDE the caller's table cannot read is an error of the line that names it; with no table, every one is. */
static void test_include_refused(dd_test* t)
{
	uint32_t reads = 0;
	c64_assembler_options options;
	const c64_assembly* a;
	memset(&options, 0, sizeof options);
	options.files.read = read_included;
	options.files.ctx = &reads;
	a = c64_test_assemble(t, "  NOP\n  INCLUDE \"missing.asm\"\n", &options);
	(void)DD_EXPECT(t, a != NULL && a->ok == 0 && a->error_line == 2 && reads == 1);
	c64_test_assembly_free(t, a);
	a = c64_test_assemble(t, "  INCBIN \"blob.bin\"\n", NULL);
	(void)DD_EXPECT(t, a != NULL && a->ok == 0 && a->error_line == 1);
	c64_test_assembly_free(t, a);
}

/* The source a call over the test's allocator works on. */
typedef struct source_ctx
{
	const char* text;
} source_ctx;

static dd_status make_assembly(void* ctx, const dd_allocator* alloc, dd_pack* pack, const dd_block** out)
{
	const char* source = ((const source_ctx*)ctx)->text;
	dd_arena scratch;
	const c64_assembly* a = NULL;
	dd_status status;
	dd_arena_init_growable(&scratch, alloc, 0);
	status = c64_assemble(dd_string_cstr(source), NULL, &scratch, pack, &a);
	dd_arena_free(&scratch);
	*out = a != NULL ? &a->block : NULL;
	return status;
}

/* An assembly, each way a caller takes a packed result; a failed one too, which carries its diagnostics. */
static void test_assembly_packed(dd_test* t)
{
	source_ctx good = {"  ORG $0810\nstart: LDA #$01\n  STA $D020\n  RTS\n"};
	source_ctx bad = {"  LDA #$01\n  BOGUS\n"};
	c64_test_packed(t, make_assembly, &good, C64_ASSEMBLY_MAGIC, C64_ASSEMBLY_VERSION);
	c64_test_packed(t, make_assembly, &bad, C64_ASSEMBLY_MAGIC, C64_ASSEMBLY_VERSION);
}

/* A .prg's size is known before it is made, and too little room is refused, writing nothing. */
static void test_make_prg_bounded(dd_test* t)
{
	static const uint8_t code[] = {0xEE, 0x20, 0xD0, 0x60};
	uint8_t out[64];
	size_t written = 99;
	const size_t plain = c64_prg_size(0xC000, sizeof code, false);
	const size_t stubbed = c64_prg_size(0x0810, sizeof code, true);
	DD_EXPECT_EQ_U64(t, 2 + sizeof code, plain);
	DD_EXPECT_EQ_U64(t, 2 + (0x0810 - 0x0801) + sizeof code, stubbed);
	memset(out, 0x5A, sizeof out);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 c64_make_prg(0xC000, dd_view_u8_make(code, sizeof code), false, dd_slice_u8_make(out, plain - 1),
	                              &written));
	(void)DD_EXPECT(t, out[0] == 0x5A);
	DD_EXPECT_OK(t, c64_make_prg(0xC000, dd_view_u8_make(code, sizeof code), false, dd_slice_u8_make(out, plain),
	                             &written));
	(void)DD_EXPECT(t, written == plain && out[0] == 0x00 && out[1] == 0xC0 && memcmp(out + 2, code, sizeof code) == 0);
	/* Below $0810 there is no room for the stub, and the program goes as it is. */
	DD_EXPECT_EQ_U64(t, 2 + sizeof code, c64_prg_size(0x0801, sizeof code, true));
}

/* BASIC V2: lines sorted, {CLR} expanded, ? for PRINT, and the program runs on the machine. */
static void test_basic_tokenizes_and_runs(dd_test* t)
{
	c64_test_basic b = c64_test_tokenize_basic(t, "20 PRINT \"{CLR}OK\"\n10 ? 6*7\n");
	c64_machine* m = c64_test_machine(t);
	(void)dd_test_expect(t, b.ok && b.line_count == 2 && b.prg.len > 10 && b.prg.p[0] == 0x01 && b.prg.p[1] == 0x08,
	                     "BASIC: tokenizes and sorts numbered lines with PETSCII control codes", __FILE__, __LINE__);
	if (m != NULL && b.prg.p != NULL)
	{
		const bool started = c64_machine_autostart_prg(m, c64_test_bytes_view(b.prg)) == DD_OK;
		for (int f = 0; f < 400 && c64_machine_autostarting(m); ++f)
		{
			c64_machine_exec_frame(m);
		}
		for (int f = 0; f < 30; ++f)
		{
			c64_machine_exec_frame(m);
		}
		(void)dd_test_expect(t, started && c64_test_screen_contains(m, "OK"),
		                     "BASIC: tokenized program runs on the emulated C64", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_bytes_free(t, &b.prg);
}

/* A line without a number is an error, not a status; and a slice too short for the program is refused. */
static void test_basic_errors_and_room(dd_test* t)
{
	static const char good[] = "10 PRINT \"HELLO\"\n20 GOTO 10\n";
	dd_arena scratch;
	c64_basic_result sized;
	c64_basic_result written;
	uint8_t small[8];
	dd_arena_init_growable(&scratch, t->alloc, 0);
	DD_EXPECT_OK(t, c64_tokenize_basic_size(dd_string_cstr("PRINT 1\n"), &scratch, &sized));
	(void)DD_EXPECT(t, !sized.ok && sized.error.status == DD_MALFORMED && sized.error.text[0] != '\0' &&
	                       sized.error_line == 1);
	DD_EXPECT_OK(t, c64_tokenize_basic_size(dd_string_cstr(good), &scratch, &sized));
	(void)DD_EXPECT(t, sized.ok && sized.line_count == 2 && sized.prg_size > sizeof small);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 c64_tokenize_basic(dd_string_cstr(good), &scratch, dd_slice_u8_make(small, sizeof small),
	                                    &written));
	dd_arena_free(&scratch);
}

static dd_status tokenize_through(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const char* source = ((const source_ctx*)ctx)->text;
	dd_arena scratch;
	c64_basic_result sized;
	dd_status status;
	(void)t;
	dd_arena_init_growable(&scratch, alloc, 1024);
	status = c64_tokenize_basic_size(dd_string_cstr(source), &scratch, &sized);
	dd_arena_free(&scratch);
	return status;
}

/* Every allocation the tokenizer's scratch makes may be refused, and then the call says so and holds nothing. */
static void test_basic_refused_scratch(dd_test* t)
{
	source_ctx source = {"10 FOR I=1 TO 10\n20 PRINT \"{RED}LINE\";I\n30 NEXT I\n40 END\n"};
	dd_test_refuse_each(t, tokenize_through, &source);
}

/* "  LDA #" then depth parentheses around 1, or depth minus signs before it, and a newline. */
static void nested_source(char* out, size_t cap, size_t depth, bool unary)
{
	size_t n = (size_t)snprintf(out, cap, "  LDA #");
	size_t i;
	for (i = 0; i < depth && n + 8 < cap; ++i)
	{
		out[n++] = unary ? '-' : '(';
	}
	out[n++] = '1';
	if (!unary)
	{
		for (i = 0; i < depth && n + 8 < cap; ++i)
		{
			out[n++] = ')';
		}
	}
	out[n++] = '\n';
	out[n] = 0;
}

/* Nesting past the expression depth is a diagnostic on its line, not a stack overflow, in either form; a nesting within it
   still assembles. */
static void test_expression_depth_bounded(dd_test* t)
{
	static char source[1024];
	static const uint8_t one[] = {0xA9, 0x01};
	const c64_assembly* a;
	for (int form = 0; form < 2; ++form)
	{
		nested_source(source, sizeof source, 200, form == 1);
		a = c64_test_assemble(t, source, NULL);
		if (a != NULL)
		{
			const dd_error error = c64_assembly_error(a);
			(void)DD_EXPECT(t, a->ok == 0 && a->error_line == 1 && strstr(error.text, "nested too deeply") != NULL);
		}
		c64_test_assembly_free(t, a);
	}
	nested_source(source, sizeof source, 40, false);
	a = c64_test_assemble(t, source, NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(one, sizeof one)), "ASM: 40 nested parentheses still assemble",
	                     __FILE__, __LINE__);
	c64_test_assembly_free(t, a);
}

enum
{
	INCLUDE_LEVELS = 16
};

/* Level i names three copies of f<i+1>.asm; the last level is a comment, so nothing is emitted at the bottom. */
static dd_status read_fanned(void* ctx, dd_string name, dd_view_u8* out)
{
	static char text[INCLUDE_LEVELS][128];
	uint32_t level;
	++*(uint32_t*)ctx;
	for (level = 0; level < INCLUDE_LEVELS; ++level)
	{
		char want[16];
		(void)snprintf(want, sizeof want, "f%u.asm", (unsigned)level);
		if (c64_test_string_is(name, want))
		{
			if (level + 1 < INCLUDE_LEVELS)
			{
				(void)snprintf(text[level], sizeof text[level],
				               "  INCLUDE \"f%u.asm\"\n  INCLUDE \"f%u.asm\"\n"
				               "  INCLUDE \"f%u.asm\"\n",
				               (unsigned)level + 1, (unsigned)level + 1, (unsigned)level + 1);
			}
			else
			{
				(void)snprintf(text[level], sizeof text[level], "; leaf\n");
			}
			*out = dd_view_u8_make((const uint8_t*)text[level], strlen(text[level]));
			return DD_OK;
		}
	}
	return DD_NOT_FOUND;
}

/* Fanned-out INCLUDEs stop at the budget with a diagnostic: three copies per file over sixteen levels is over 14 million
   expansions, and the reader is called for no more than the budget of 16384. */
static void test_include_fanout_bounded(dd_test* t)
{
	static const char top[] = "  INCLUDE \"f0.asm\"\n";
	uint32_t reads = 0;
	c64_assembler_options options;
	const c64_assembly* a;
	memset(&options, 0, sizeof options);
	options.filename = dd_string_cstr("main.asm");
	options.files.read = read_fanned;
	options.files.ctx = &reads;
	a = c64_test_assemble(t, top, &options);
	if (a != NULL)
	{
		const dd_error error = c64_assembly_error(a);
		(void)DD_EXPECT(t, a->ok == 0 && strstr(error.text, "INCLUDE expansion too large") != NULL);
	}
	(void)DD_EXPECT(t, reads <= 16384);
	c64_test_assembly_free(t, a);
}

/* A 1000-line file included 70 times would make 70000 lines, past the source's budget of 65536: the expansion stops there. */
static dd_status read_thousand_lines(void* ctx, dd_string name, dd_view_u8* out)
{
	static char text[1000 * 6];
	static bool built;
	(void)ctx;
	if (!c64_test_string_is(name, "big.asm"))
	{
		return DD_NOT_FOUND;
	}
	if (!built)
	{
		for (size_t i = 0; i < 1000; ++i)
		{
			memcpy(text + 6 * i, "  NOP\n", 6);
		}
		built = true;
	}
	*out = dd_view_u8_make((const uint8_t*)text, sizeof text);
	return DD_OK;
}

static void test_source_lines_bounded(dd_test* t)
{
	static char top[70 * 24];
	size_t n = 0;
	c64_assembler_options options;
	const c64_assembly* a;
	for (int k = 0; k < 70; ++k)
	{
		n += (size_t)snprintf(top + n, sizeof top - n, "  INCLUDE \"big.asm\"\n");
	}
	memset(&options, 0, sizeof options);
	options.filename = dd_string_cstr("main.asm");
	options.files.read = read_thousand_lines;
	a = c64_test_assemble(t, top, &options);
	if (a != NULL)
	{
		const dd_error error = c64_assembly_error(a);
		(void)DD_EXPECT(t, a->ok == 0 && strstr(error.text, "source too long") != NULL);
	}
	c64_test_assembly_free(t, a);
}

/* A chain of 300 equates, each defined from the next and the last defined first, resolves to its distance from the end
   whatever the order of the lines, and a reference finds its name whatever its case. */
static void test_equate_chain_resolves(dd_test* t)
{
	static char source[300 * 24];
	static const uint8_t split[] = {0x2C, 0x01};
	const c64_assembly* a;
	size_t n = 0;
	for (int i = 0; i < 300; ++i)
	{
		n += (size_t)snprintf(source + n, sizeof source - n, "E%d = e%d + 1\n", i, i + 1);
	}
	(void)snprintf(source + n, sizeof source - n, "E300 = 0\nDATA: .byte E0 & $FF, E0 >> 8\n");
	a = c64_test_assemble(t, source, NULL);
	if (a != NULL)
	{
		const c64_assembler_symbol_list symbols = c64_assembly_symbols(a);
		bool found = false;
		for (size_t k = 0; k < symbols.len; ++k)
		{
			if (c64_test_string_is(dd_block_string(&a->block, symbols.p[k].name), "E150"))
			{
				found = symbols.p[k].address == 150;
			}
		}
		(void)dd_test_expect(t, bytes_are(a, dd_view_of(split, sizeof split)) && found,
		                     "ASM: a reverse chain of equates resolves in any line order", __FILE__, __LINE__);
	}
	c64_test_assembly_free(t, a);
}

/* An equate is found whatever the case of its reference, and a name defined twice is an error on the second line. */
static void test_equate_names(dd_test* t)
{
	static const uint8_t zero_page[] = {0xA5, 0x10, 0xA5, 0x10};
	const c64_assembly* a = c64_test_assemble(t, "FOO = $10\n  LDA foo\n  LDA Foo\n", NULL);
	(void)dd_test_expect(t, bytes_are(a, dd_view_of(zero_page, sizeof zero_page)),
	                     "ASM: equate references ignore case and select zero page", __FILE__, __LINE__);
	c64_test_assembly_free(t, a);
	a = c64_test_assemble(t, "X = 1\nX = 2\n", NULL);
	(void)DD_EXPECT(t, a != NULL && a->ok == 0 && a->error_line == 2);
	c64_test_assembly_free(t, a);
}

/* Unclosed braces in a string scan once: a long run of them is refused as a line too long, and a brace that closes a
   control code still expands it beside the literal braces before it. */
static void test_basic_braces(dd_test* t)
{
	static char source[20000 + 32];
	dd_arena scratch;
	c64_basic_result sized;
	size_t n = (size_t)snprintf(source, sizeof source, "10 PRINT \"");
	for (size_t i = 0; i < 20000; ++i)
	{
		source[n++] = '{';
	}
	n += (size_t)snprintf(source + n, sizeof source - n, "\"\n");
	dd_arena_init_growable(&scratch, t->alloc, 0);
	DD_EXPECT_OK(t, c64_tokenize_basic_size(dd_string_make((const uint8_t*)source, n), &scratch, &sized));
	(void)DD_EXPECT(t, !sized.ok && sized.error_line == 1);
	dd_arena_free(&scratch);
	{
		c64_test_basic b = c64_test_tokenize_basic(t, "10 PRINT \"{{CLR}\"\n");
		(void)dd_test_expect(t,
		                     b.ok && b.prg.p != NULL && memchr(b.prg.p, 0x93, b.prg.len) != NULL &&
		                         memchr(b.prg.p, 0x7B, b.prg.len) != NULL,
		                     "BASIC: a literal brace before a control code, and the code expands", __FILE__, __LINE__);
		c64_test_bytes_free(t, &b.prg);
	}
}

static const dd_test_case cases[] = {
	{"encodings", test_encodings},
	{"errors", test_errors},
	{"assembled_loop_runs", test_assembled_loop_runs},
	{"dialect", test_dialect},
	{"include_refused", test_include_refused},
	{"assembly_packed", test_assembly_packed},
	{"make_prg_bounded", test_make_prg_bounded},
	{"basic_tokenizes_and_runs", test_basic_tokenizes_and_runs},
	{"basic_errors_and_room", test_basic_errors_and_room},
	{"basic_refused_scratch", test_basic_refused_scratch},
	{"expression_depth_bounded", test_expression_depth_bounded},
	{"include_fanout_bounded", test_include_fanout_bounded},
	{"source_lines_bounded", test_source_lines_bounded},
	{"equate_chain_resolves", test_equate_chain_resolves},
	{"equate_names", test_equate_names},
	{"basic_braces", test_basic_braces},
};

const dd_test_suite c64_asm_suite = {"asm", cases, sizeof cases / sizeof cases[0]};
