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
};

const dd_test_suite c64_asm_suite = {"asm", cases, sizeof cases / sizeof cases[0]};
