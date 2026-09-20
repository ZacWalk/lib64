/* lib64 by Zac Walker
 *
 * A two-pass 6502 assembler built on the opcode table (opcodes.c). Pre-pass resolves constant equates (so zero-page
 * equates select 2-byte zero-page addressing), pass 1 collects labels and freezes instruction sizes, and pass 2 emits
 * machine code, segments and source-line mappings.
 */

#include "lib64/assembler.h"

#include "c64_base.h"
#include "opcodes.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum
{
	ASM_MAX_OUTPUT = 0x10000,
	ASM_MAX_ERRORS = 64,
	ASM_MAX_INCLUDE_DEPTH = 16,
	/* Budgets for hostile input: the parentheses and unary operators one expression nests, the INCLUDE statements
	   expanded and the bytes they read, and the source lines the expansion makes. Each is far past any real source. */
	ASM_MAX_EXPR_DEPTH = 64,
	ASM_MAX_INCLUDES = 16384,
	ASM_MAX_INCLUDE_BYTES = 4 * 1024 * 1024,
	ASM_MAX_SOURCE_LINES = 65536,
	ASM_NAME_STACK = 128
};

_Static_assert(sizeof(c64_assembled_segment) == 12, "a segment record is 12 bytes");
_Static_assert(sizeof(c64_assembler_symbol) == 24, "a symbol record is 24 bytes");
_Static_assert(sizeof(c64_source_location) == 16, "a source location record is 16 bytes");
_Static_assert(sizeof(c64_assembler_error) == 20, "an error record is 20 bytes");

typedef enum asm_mode
{
	ASM_IMP,
	ASM_ACC,
	ASM_IMM,
	ASM_ZP,
	ASM_ZPX,
	ASM_ZPY,
	ASM_ABS,
	ASM_ABSX,
	ASM_ABSY,
	ASM_IND,
	ASM_INDX,
	ASM_INDY,
	ASM_REL
} asm_mode;

enum
{
	ASM_MODE_COUNT = 13 /* the modes asm_mode names */
};

_Static_assert((uint32_t)ASM_REL + 1 == (uint32_t)ASM_MODE_COUNT, "ASM_MODE_COUNT counts every mode");

typedef enum asm_dir
{
	ASM_DIR_NONE,
	ASM_DIR_ORG,
	ASM_DIR_EQU,
	ASM_DIR_BYTE,
	ASM_DIR_WORD,
	ASM_DIR_TEXT,
	ASM_DIR_ASCIIZ,
	ASM_DIR_FILL,
	ASM_DIR_INCBIN,
	ASM_DIR_INCLUDE
} asm_dir;

/* A growable run of bytes in the scratch arena. */
typedef struct asm_buf
{
	uint8_t* p;
	size_t len;
	size_t cap;
} asm_buf;

/* A mnemonic and the opcode it has in each addressing mode, -1 where it has none. */
typedef struct asm_mnemonic
{
	dd_string name;
	int32_t op[ASM_MODE_COUNT];
} asm_mnemonic;

typedef struct asm_mnemonic_list
{
	const asm_mnemonic* p;
	size_t len;
} asm_mnemonic_list;

/* One line of source after includes: its file, number, trimmed text and whether it starts in the label column. */
typedef struct asm_source_line
{
	dd_string file;
	int32_t line_num;
	dd_string trimmed;
	bool label_col;
} asm_source_line;

/* A line taken apart. Its label and mnemonic are upper case. */
typedef struct asm_line
{
	dd_string label;
	dd_string mnemonic;
	asm_dir directive;
	dd_string operand;
	dd_string parse_error;
} asm_line;

typedef struct asm_eval
{
	bool ok;
	bool resolved;
	int64_t value;
	dd_string unresolved;
	dd_string error;
} asm_eval;

/* The addressing mode an operand takes, when found is set, and the expression it leaves for the value. */
typedef struct asm_classified
{
	bool found;
	asm_mode mode;
	dd_string expr;
} asm_classified;

static bool asm_is_blank(uint8_t c)
{
	return c == ' ' || c == '\t';
}

static bool asm_is_trim(uint8_t c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool asm_is_alpha(uint8_t c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool asm_is_digit(uint8_t c)
{
	return c >= '0' && c <= '9';
}

static bool asm_is_xdigit(uint8_t c)
{
	return asm_is_digit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static bool asm_is_ident_start(uint8_t c)
{
	return asm_is_alpha(c) || c == '_';
}

static bool asm_is_ident_char(uint8_t c)
{
	return asm_is_alpha(c) || asm_is_digit(c) || c == '_';
}

static uint8_t asm_upper(uint8_t c)
{
	return (uint8_t)(c >= 'a' && c <= 'z' ? c - 0x20 : c);
}

static dd_string asm_trim(dd_string s)
{
	size_t a = 0;
	size_t b = s.len;
	while (a < b && asm_is_trim(s.p[a]))
	{
		++a;
	}
	while (b > a && asm_is_trim(s.p[b - 1]))
	{
		--b;
	}
	return c64_string_sub(s, a, b - a);
}

/* Case-insensitive equality of two texts, ASCII only. */
static bool asm_eq_ci(dd_string a, dd_string b)
{
	if (a.len != b.len)
	{
		return false;
	}
	for (size_t i = 0; i < a.len; ++i)
	{
		if (asm_upper(a.p[i]) != asm_upper(b.p[i]))
		{
			return false;
		}
	}
	return true;
}

static bool asm_word_is(dd_string word, const char* upper)
{
	return asm_eq_ci(word, dd_string_cstr(upper));
}

static dd_string asm_empty(void)
{
	return dd_string_make(NULL, 0);
}

/* A copy of s in the arena, upper case. Empty when the arena is out of room, which the caller reports. */
static dd_string asm_upper_copy(dd_arena* a, dd_string s)
{
	uint8_t* p = (uint8_t*)dd_arena_alloc_uninit(a, s.len + 1, 1);
	if (p == NULL)
	{
		return asm_empty();
	}
	for (size_t i = 0; i < s.len; ++i)
	{
		p[i] = asm_upper(s.p[i]);
	}
	p[s.len] = 0;
	return dd_string_make(p, s.len);
}

/* The three parts joined into one new text in the arena. Empty when the arena is out of room. */
static dd_string asm_cat3(dd_arena* a, dd_string x, dd_string y, dd_string z)
{
	const size_t total = x.len + y.len + z.len;
	uint8_t* p = (uint8_t*)dd_arena_alloc_uninit(a, total + 1, 1);
	size_t at = 0;
	if (p == NULL)
	{
		return asm_empty();
	}
	if (x.len != 0)
	{
		memcpy(p + at, x.p, x.len);
	}
	at += x.len;
	if (y.len != 0)
	{
		memcpy(p + at, y.p, y.len);
	}
	at += y.len;
	if (z.len != 0)
	{
		memcpy(p + at, z.p, z.len);
	}
	p[total] = 0;
	return dd_string_make(p, total);
}

static dd_string asm_i64(dd_arena* a, int64_t value)
{
	char digits[32];
	(void)snprintf(digits, sizeof digits, "%" PRId64, value);
	return dd_arena_string(a, dd_string_cstr(digits));
}

static bool asm_buf_put(dd_arena* a, asm_buf* b, uint8_t byte)
{
	if (b->len == b->cap)
	{
		const size_t cap = b->cap != 0 ? b->cap * 2 : 64;
		uint8_t* grown = (uint8_t*)dd_arena_grow(a, b->p, b->cap, cap, 1);
		if (grown == NULL)
		{
			return false;
		}
		b->p = grown;
		b->cap = cap;
	}
	b->p[b->len++] = byte;
	return true;
}

/* Room in a list for one record past count: items, holding *cap records of size bytes, when it has the room, or a copy
   twice its size from the arena, with *cap updated. Null, with the arena failed and items untouched, when it refuses. */
static void* asm_room(dd_arena* a, void* items, size_t* cap, size_t count, size_t size, size_t align)
{
	size_t want;
	size_t old_bytes;
	size_t new_bytes;
	void* grown;
	if (count < *cap)
	{
		return items;
	}
	if (!dd_mul_size(*cap, 2, &want) || !dd_mul_size(*cap, size, &old_bytes))
	{
		a->failed = true;
		return NULL;
	}
	if (want == 0)
	{
		want = 16;
	}
	if (!dd_mul_size(want, size, &new_bytes))
	{
		a->failed = true;
		return NULL;
	}
	grown = dd_arena_grow(a, items, old_bytes, new_bytes, align);
	if (grown != NULL)
	{
		*cap = want;
	}
	return grown;
}

/* ---- The opcode table, as the assembler reads it ----------------------------------------------------------- */

/* The mode the opcode table names s: false for a name it is not. */
static bool asm_mode_of(const char* s, asm_mode* out)
{
	static const struct
	{
		const char* name;
		asm_mode mode;
	} modes[] = {
		{"implied", ASM_IMP},      {"accumulator", ASM_ACC},  {"#immediate", ASM_IMM},     {"$zero page", ASM_ZP},
		{"$zero page,X", ASM_ZPX}, {"$zero page,Y", ASM_ZPY}, {"$absolute", ASM_ABS},      {"$absolute,X", ASM_ABSX},
		{"$absolute,Y", ASM_ABSY}, {"($indirect)", ASM_IND},  {"($indirect,X)", ASM_INDX}, {"($indirect),Y", ASM_INDY},
		{"relative", ASM_REL},
	};
	for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i)
	{
		if (strcmp(s, modes[i].name) == 0)
		{
			*out = modes[i].mode;
			return true;
		}
	}
	return false;
}

static int32_t asm_mode_size(asm_mode mode, dd_string mnemonic)
{
	switch (mode)
	{
	case ASM_IMP: return asm_word_is(mnemonic, "BRK") ? 2 : 1;
	case ASM_ACC: return 1;
	case ASM_IMM:
	case ASM_ZP:
	case ASM_ZPX:
	case ASM_ZPY:
	case ASM_INDX:
	case ASM_INDY:
	case ASM_REL: return 2;
	case ASM_ABS:
	case ASM_ABSX:
	case ASM_ABSY:
	case ASM_IND: return 3;
	}
	return 1;
}

/* The reverse map from the opcode table: each mnemonic's opcode per mode. A documented encoding wins over an undocumented
   alias, which is the first one the table gives. */
static dd_status asm_build_mnemonics(dd_arena* a, asm_mnemonic_list* out)
{
	asm_mnemonic* list = (asm_mnemonic*)dd_arena_array(a, 256, sizeof(asm_mnemonic), _Alignof(asm_mnemonic));
	size_t n = 0;

	out->p = NULL;
	out->len = 0;
	if (list == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (int b = 0; b < 256; ++b)
	{
		const char* name = c64_opcodes[b].name;
		asm_mnemonic* slot = NULL;
		asm_mode m;
		if (strcmp(name, "UNDEFINED") == 0 || strcmp(name, "JAM") == 0)
		{
			continue;
		}
		if (!asm_mode_of(c64_opcodes[b].addressing_mode, &m))
		{
			continue;
		}
		for (size_t i = 0; i < n && slot == NULL; ++i)
		{
			if (dd_string_eq(list[i].name, dd_string_cstr(name)))
			{
				slot = &list[i];
			}
		}
		if (slot == NULL)
		{
			C64_CHECK(n < 256);
			slot = &list[n++];
			slot->name = dd_string_cstr(name);
			for (int k = 0; k < ASM_MODE_COUNT; ++k)
			{
				slot->op[k] = -1;
			}
		}
		if (slot->op[m] < 0)
		{
			slot->op[m] = b;
		}
	}
	out->p = list;
	out->len = n;
	return DD_OK;
}

static const asm_mnemonic* asm_find_mnemonic(asm_mnemonic_list list, dd_string word)
{
	for (size_t i = 0; i < list.len; ++i)
	{
		if (asm_eq_ci(list.p[i].name, word))
		{
			return &list.p[i];
		}
	}
	return NULL;
}

/* ---- Directives and words ------------------------------------------------------------------------------------ */

static asm_dir asm_directive_of(dd_string word)
{
	if (word.len != 0 && (word.p[0] == '.' || word.p[0] == '!'))
	{
		word = c64_string_sub(word, 1, word.len - 1);
	}
	if (asm_word_is(word, "ORG"))
	{
		return ASM_DIR_ORG;
	}
	if (asm_word_is(word, "EQU"))
	{
		return ASM_DIR_EQU;
	}
	if (asm_word_is(word, "BYTE") || asm_word_is(word, "BYT") || asm_word_is(word, "DB") || asm_word_is(word, "DFB"))
	{
		return ASM_DIR_BYTE;
	}
	if (asm_word_is(word, "WORD") || asm_word_is(word, "DW"))
	{
		return ASM_DIR_WORD;
	}
	if (asm_word_is(word, "TEXT") || asm_word_is(word, "ASC") || asm_word_is(word, "ASCII"))
	{
		return ASM_DIR_TEXT;
	}
	if (asm_word_is(word, "ASCIIZ"))
	{
		return ASM_DIR_ASCIIZ;
	}
	if (asm_word_is(word, "FILL") || asm_word_is(word, "DS") || asm_word_is(word, "RES"))
	{
		return ASM_DIR_FILL;
	}
	if (asm_word_is(word, "INCBIN") || asm_word_is(word, "BINARY"))
	{
		return ASM_DIR_INCBIN;
	}
	if (asm_word_is(word, "INCLUDE"))
	{
		return ASM_DIR_INCLUDE;
	}
	return ASM_DIR_NONE;
}

static bool asm_is_reserved_word(asm_mnemonic_list list, dd_string word)
{
	if (asm_directive_of(word) != ASM_DIR_NONE)
	{
		return true;
	}
	return asm_find_mnemonic(list, word) != NULL;
}

/* The source with its comment removed: a prefix of s, cut where a ';' outside quotes begins. */
static dd_string asm_strip_comment(dd_string s)
{
	uint8_t quote = 0;
	for (size_t i = 0; i < s.len; ++i)
	{
		const uint8_t ch = s.p[i];
		if (quote != 0)
		{
			if (ch == quote)
			{
				quote = 0;
			}
		}
		else if (ch == '"' || ch == '\'')
		{
			quote = ch;
		}
		else if (ch == ';')
		{
			return c64_string_sub(s, 0, i);
		}
	}
	return s;
}

/* Decodes the UTF-8 code point at s[*pos], moving past it. */
static bool asm_next_codepoint(dd_string s, size_t* pos, uint32_t* cp)
{
	uint8_t b0;
	if (*pos >= s.len)
	{
		return false;
	}
	b0 = s.p[*pos];
	if (b0 < 0x80)
	{
		*cp = b0;
		++*pos;
		return true;
	}
	if ((b0 & 0xE0) == 0xC0 && *pos + 1 < s.len)
	{
		*cp = ((b0 & 0x1Fu) << 6) | (s.p[*pos + 1] & 0x3Fu);
		*pos += 2;
		return true;
	}
	if ((b0 & 0xF0) == 0xE0 && *pos + 2 < s.len)
	{
		*cp = ((b0 & 0x0Fu) << 12) | ((s.p[*pos + 1] & 0x3Fu) << 6) | (s.p[*pos + 2] & 0x3Fu);
		*pos += 3;
		return true;
	}
	if ((b0 & 0xF8) == 0xF0 && *pos + 3 < s.len)
	{
		*cp = ((b0 & 0x07u) << 18) | ((s.p[*pos + 1] & 0x3Fu) << 12) | ((s.p[*pos + 2] & 0x3Fu) << 6) |
		      (s.p[*pos + 3] & 0x3Fu);
		*pos += 4;
		return true;
	}
	*cp = b0;
	++*pos;
	return true;
}

/* Text as it is typed on a C64 in its default mode: lower-case ASCII becomes unshifted PETSCII, with the few C64 symbols
   outside ASCII. */
static bool asm_codepoint_to_petscii(uint32_t cp, uint8_t* out)
{
	if (cp >= 'a' && cp <= 'z')
	{
		*out = (uint8_t)(cp - 0x20);
		return true;
	}
	switch (cp)
	{
	case 0x00A3: *out = 0x5C; return true; /* pound */
	case 0x2191: *out = 0x5E; return true; /* up arrow */
	case 0x2190: *out = 0x5F; return true; /* left arrow */
	case 0x03C0: *out = 0xFF; return true; /* pi */
	default: break;
	}
	if (cp <= 0xFF)
	{
		*out = (uint8_t)cp;
		return true;
	}
	return false;
}

static bool asm_encode_petscii(dd_arena* a, dd_string text, asm_buf* out, const char** err)
{
	size_t pos = 0;
	uint32_t cp = 0;
	while (asm_next_codepoint(text, &pos, &cp))
	{
		uint8_t b = 0;
		if (!asm_codepoint_to_petscii(cp, &b))
		{
			*err = "character has no PETSCII code";
			return false;
		}
		if (!asm_buf_put(a, out, b))
		{
			*err = "out of memory";
			return false;
		}
	}
	return true;
}

/* The inner text of "string", or of a multi-character 'string'; false for a single 'c' or for anything else. */
static bool asm_string_literal(dd_string item, dd_string* out)
{
	item = asm_trim(item);
	if (item.len >= 2 && item.p[0] == '"' && item.p[item.len - 1] == '"')
	{
		*out = c64_string_sub(item, 1, item.len - 2);
		return true;
	}
	if (item.len >= 2 && item.p[0] == '\'' && item.p[item.len - 1] == '\'')
	{
		const dd_string inner = c64_string_sub(item, 1, item.len - 2);
		size_t pos = 0;
		uint32_t cp = 0;
		size_t count = 0;
		while (asm_next_codepoint(inner, &pos, &cp))
		{
			++count;
		}
		if (count >= 2)
		{
			*out = inner;
			return true;
		}
	}
	return false;
}

/* A comma-separated list, each item trimmed, commas inside quotes or parentheses not counting. The items are views of
   text; the list is in the arena. Answers false when the arena is out of room. */
static bool asm_split_list(dd_arena* a, dd_string text, dd_view_string* items)
{
	size_t n = 1;
	size_t start = 0;
	uint8_t quote = 0;
	int32_t depth = 0;
	dd_string* list;
	size_t k = 0;

	*items = dd_view_string_make(NULL, 0);
	for (size_t i = 0; i < text.len; ++i)
	{
		const uint8_t ch = text.p[i];
		if (quote != 0)
		{
			if (ch == quote)
			{
				quote = 0;
			}
		}
		else if (ch == '"' || ch == '\'')
		{
			quote = ch;
		}
		else if (ch == '(')
		{
			++depth;
		}
		else if (ch == ')' && depth > 0)
		{
			--depth;
		}
		else if (ch == ',' && depth == 0)
		{
			++n;
		}
	}
	list = (dd_string*)dd_arena_array(a, n, sizeof(dd_string), _Alignof(dd_string));
	if (list == NULL)
	{
		return false;
	}

	quote = 0;
	depth = 0;
	for (size_t i = 0; i < text.len; ++i)
	{
		const uint8_t ch = text.p[i];
		if (quote != 0)
		{
			if (ch == quote)
			{
				quote = 0;
			}
		}
		else if (ch == '"' || ch == '\'')
		{
			quote = ch;
		}
		else if (ch == '(')
		{
			++depth;
		}
		else if (ch == ')' && depth > 0)
		{
			--depth;
		}
		else if (ch == ',' && depth == 0)
		{
			C64_CHECK(k + 1 < n);
			list[k++] = asm_trim(c64_string_sub(text, start, i - start));
			start = i + 1;
		}
	}
	C64_CHECK(k + 1 == n);
	list[k] = asm_trim(c64_string_sub(text, start, text.len - start));
	*items = dd_view_string_make(list, n);
	return true;
}

/* Takes one line apart: a label, a directive or mnemonic and its operand. A line it cannot make sense of carries a
   parse error. */
static asm_line asm_parse_line(dd_arena* a, asm_mnemonic_list mnemonics, dd_string text, bool label_col)
{
	asm_line r;
	dd_string remaining;
	size_t sp;
	dd_string first;
	dd_string operand;
	asm_dir dir;
	dd_string mnem;

	memset(&r, 0, sizeof r);
	r.label = asm_empty();
	r.mnemonic = asm_empty();
	r.operand = asm_empty();
	r.parse_error = asm_empty();
	r.directive = ASM_DIR_NONE;
	if (text.len == 0)
	{
		return r;
	}

	/* Origin: * = expr */
	if (text.p[0] == '*')
	{
		size_t p = 1;
		while (p < text.len && asm_is_blank(text.p[p]))
		{
			++p;
		}
		if (p < text.len && text.p[p] == '=')
		{
			r.directive = ASM_DIR_ORG;
			r.operand = asm_trim(c64_string_sub(text, p + 1, text.len - p - 1));
			return r;
		}
		r.parse_error = dd_string_cstr("expected '=' after '*'");
		return r;
	}

	/* Equates: NAME = expr, or NAME[:] [.!]EQU expr */
	if (asm_is_ident_start(text.p[0]))
	{
		size_t p = 1;
		size_t q;
		size_t after_colon;
		while (p < text.len && asm_is_ident_char(text.p[p]))
		{
			++p;
		}
		q = p;
		while (q < text.len && asm_is_blank(text.p[q]))
		{
			++q;
		}
		if (q < text.len && text.p[q] == '=' && (q + 1 >= text.len || text.p[q + 1] != '='))
		{
			r.directive = ASM_DIR_EQU;
			r.label = asm_upper_copy(a, c64_string_sub(text, 0, p));
			r.operand = asm_trim(c64_string_sub(text, q + 1, text.len - q - 1));
			return r;
		}
		after_colon = p;
		if (after_colon < text.len && text.p[after_colon] == ':')
		{
			++after_colon;
		}
		if (after_colon < text.len && asm_is_blank(text.p[after_colon]))
		{
			size_t kw_start = after_colon;
			size_t kw_end;
			while (kw_start < text.len && asm_is_blank(text.p[kw_start]))
			{
				++kw_start;
			}
			kw_end = kw_start;
			while (kw_end < text.len && !asm_is_blank(text.p[kw_end]))
			{
				++kw_end;
			}
			if (kw_end > kw_start && asm_directive_of(c64_string_sub(text, kw_start, kw_end - kw_start)) == ASM_DIR_EQU)
			{
				r.directive = ASM_DIR_EQU;
				r.label = asm_upper_copy(a, c64_string_sub(text, 0, p));
				r.operand = asm_trim(c64_string_sub(text, kw_end, text.len - kw_end));
				return r;
			}
		}
	}

	remaining = text;
	if (asm_is_ident_start(remaining.p[0]))
	{
		size_t p = 1;
		while (p < remaining.len && asm_is_ident_char(remaining.p[p]))
		{
			++p;
		}
		if (p < remaining.len && remaining.p[p] == ':')
		{
			r.label = asm_upper_copy(a, c64_string_sub(remaining, 0, p));
			remaining = asm_trim(c64_string_sub(remaining, p + 1, remaining.len - p - 1));
		}
		else if (label_col && (p == remaining.len || asm_is_blank(remaining.p[p])))
		{
			const dd_string word = c64_string_sub(remaining, 0, p);
			if (!asm_is_reserved_word(mnemonics, word))
			{
				r.label = asm_upper_copy(a, word);
				remaining = asm_trim(c64_string_sub(remaining, p, remaining.len - p));
			}
		}
	}

	if (remaining.len == 0)
	{
		return r;
	}

	sp = 0;
	while (sp < remaining.len && !asm_is_blank(remaining.p[sp]))
	{
		++sp;
	}
	first = c64_string_sub(remaining, 0, sp);
	operand = asm_empty();
	if (sp < remaining.len)
	{
		operand = asm_trim(c64_string_sub(remaining, sp + 1, remaining.len - sp - 1));
	}

	dir = asm_directive_of(first);
	if (dir != ASM_DIR_NONE)
	{
		r.directive = dir;
		r.operand = operand;
		return r;
	}
	if (first.p[0] == '.' || first.p[0] == '!')
	{
		r.parse_error = asm_cat3(a, dd_string_cstr("unknown directive '"), first, dd_string_cstr("'"));
		return r;
	}

	mnem = asm_upper_copy(a, first);
	if (asm_find_mnemonic(mnemonics, mnem) == NULL)
	{
		r.parse_error = asm_cat3(a, dd_string_cstr("unknown instruction '"), first, dd_string_cstr("'"));
		return r;
	}
	r.mnemonic = mnem;
	r.operand = operand;
	return r;
}

/* ---- Assembly state ------------------------------------------------------------------------------------------ */

typedef struct asm_symbol
{
	dd_string name; /* upper case */
	dd_string file;
	int64_t value;
	bool is_equate;
	int32_t line;
} asm_symbol;

/* A file INCBIN or INCLUDE read, kept by name for the rest of the assembly. */
typedef struct asm_binary
{
	dd_string name;
	dd_view_u8 bytes;
} asm_binary;

/* A run of emitted bytes at one origin: it lies at bytes[start, start + len) in the output. */
typedef struct asm_segment
{
	uint16_t origin;
	size_t start;
	size_t len;
} asm_segment;

typedef struct asm_location
{
	dd_string file;
	uint16_t address;
	uint16_t length;
	int32_t line;
} asm_location;

typedef struct asm_error
{
	dd_string file;
	dd_string message;
	int32_t line;
} asm_error;

typedef struct asm_ctx
{
	dd_arena* a;
	const c64_assembler_options* options;
	asm_mnemonic_list mnemonics;

	/* Symbols in the order they were defined, with an open-addressing index of positions (position + 1; 0 is empty). */
	asm_symbol* symbols;
	size_t symbol_count;
	size_t symbol_cap;
	uint32_t* slots;
	size_t slot_count;

	asm_binary* binaries;
	size_t binary_count;
	size_t binary_cap;

	/* The lines the expansion made, and what it has spent of its budgets: once one runs out, expansion_stopped unwinds
	   the expansion at once. */
	asm_source_line* lines;
	size_t line_count;
	size_t line_cap;
	size_t includes;
	size_t include_bytes;
	bool expansion_stopped;

	asm_buf bytes;
	asm_segment* segments;
	size_t segment_count;
	size_t segment_cap;
	asm_location* locations;
	size_t location_count;
	size_t location_cap;
	asm_error* errors;
	size_t error_count;
	size_t error_cap;
	dd_string first_error;
	int32_t error_line;

	int64_t addr;
	uint16_t origin;
	bool started;
	bool final;
	size_t emitted;
	bool reported; /* the symbols and origin are the result's: pass 2 ran to its end */
} asm_ctx;

static uint32_t asm_hash(dd_string s)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < s.len; ++i)
	{
		h ^= s.p[i];
		h *= 16777619u;
	}
	return h;
}

/* asm_hash of s taken upper case, so a name is found without a copy of it. */
static uint32_t asm_hash_ci(dd_string s)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < s.len; ++i)
	{
		h ^= asm_upper(s.p[i]);
		h *= 16777619u;
	}
	return h;
}

static const asm_symbol* asm_find_symbol(const asm_ctx* ctx, dd_string name)
{
	size_t i;
	if (ctx->slot_count == 0)
	{
		return NULL;
	}
	i = asm_hash(name) & (ctx->slot_count - 1);
	while (ctx->slots[i] != 0)
	{
		const asm_symbol* s = &ctx->symbols[ctx->slots[i] - 1];
		if (dd_string_eq(s->name, name))
		{
			return s;
		}
		i = (i + 1) & (ctx->slot_count - 1);
	}
	return NULL;
}

/* The symbol whose name is text, without regard to case. */
static const asm_symbol* asm_find_symbol_ci(const asm_ctx* ctx, dd_string text)
{
	size_t i;
	if (ctx->slot_count == 0)
	{
		return NULL;
	}
	i = asm_hash_ci(text) & (ctx->slot_count - 1);
	while (ctx->slots[i] != 0)
	{
		const asm_symbol* s = &ctx->symbols[ctx->slots[i] - 1];
		if (asm_eq_ci(s->name, text))
		{
			return s;
		}
		i = (i + 1) & (ctx->slot_count - 1);
	}
	return NULL;
}

static void asm_index_symbol(asm_ctx* ctx, size_t position)
{
	size_t i = asm_hash(ctx->symbols[position].name) & (ctx->slot_count - 1);
	while (ctx->slots[i] != 0)
	{
		i = (i + 1) & (ctx->slot_count - 1);
	}
	ctx->slots[i] = (uint32_t)(position + 1);
}

static bool asm_add_symbol(asm_ctx* ctx, asm_symbol sym)
{
	asm_symbol* symbols = (asm_symbol*)asm_room(ctx->a, ctx->symbols, &ctx->symbol_cap, ctx->symbol_count,
	                                            sizeof(asm_symbol), _Alignof(asm_symbol));
	if (symbols == NULL)
	{
		return false;
	}
	ctx->symbols = symbols;
	if ((ctx->symbol_count + 1) * 2 > ctx->slot_count)
	{
		const size_t slots = ctx->slot_count != 0 ? ctx->slot_count * 2 : 64;
		uint32_t* grown = (uint32_t*)dd_arena_array(ctx->a, slots, sizeof(uint32_t), _Alignof(uint32_t));
		if (grown == NULL)
		{
			return false;
		}
		ctx->slots = grown;
		ctx->slot_count = slots;
		for (size_t i = 0; i < ctx->symbol_count; ++i)
		{
			asm_index_symbol(ctx, i);
		}
	}
	ctx->symbols[ctx->symbol_count] = sym;
	asm_index_symbol(ctx, ctx->symbol_count);
	++ctx->symbol_count;
	return true;
}

static bool asm_add_error(asm_ctx* ctx, asm_error e)
{
	asm_error* errors = (asm_error*)asm_room(ctx->a, ctx->errors, &ctx->error_cap, ctx->error_count, sizeof e,
	                                         _Alignof(asm_error));
	if (errors == NULL)
	{
		return false;
	}
	ctx->errors = errors;
	ctx->errors[ctx->error_count++] = e;
	return true;
}

static bool asm_add_binary(asm_ctx* ctx, asm_binary b)
{
	asm_binary* binaries = (asm_binary*)asm_room(ctx->a, ctx->binaries, &ctx->binary_cap, ctx->binary_count, sizeof b,
	                                             _Alignof(asm_binary));
	if (binaries == NULL)
	{
		return false;
	}
	ctx->binaries = binaries;
	ctx->binaries[ctx->binary_count++] = b;
	return true;
}

static bool asm_add_segment(asm_ctx* ctx, asm_segment seg)
{
	asm_segment* segments = (asm_segment*)asm_room(ctx->a, ctx->segments, &ctx->segment_cap, ctx->segment_count,
	                                               sizeof seg, _Alignof(asm_segment));
	if (segments == NULL)
	{
		return false;
	}
	ctx->segments = segments;
	ctx->segments[ctx->segment_count++] = seg;
	return true;
}

static bool asm_add_location(asm_ctx* ctx, asm_location loc)
{
	asm_location* locations = (asm_location*)asm_room(ctx->a, ctx->locations, &ctx->location_cap, ctx->location_count,
	                                                  sizeof loc, _Alignof(asm_location));
	if (locations == NULL)
	{
		return false;
	}
	ctx->locations = locations;
	ctx->locations[ctx->location_count++] = loc;
	return true;
}

/* An open-addressing map from names, compared without regard to case, to a uint32_t, in the arena. A key with no text is an
   empty slot. */
typedef struct asm_map
{
	dd_string* keys;
	uint32_t* values;
	size_t cap; /* zero, or a power of two */
	size_t len;
} asm_map;

static uint32_t* asm_map_get(const asm_map* m, dd_string name)
{
	size_t i;
	if (m->cap == 0)
	{
		return NULL;
	}
	i = asm_hash_ci(name) & (m->cap - 1);
	while (m->keys[i].p != NULL)
	{
		if (asm_eq_ci(m->keys[i], name))
		{
			return &m->values[i];
		}
		i = (i + 1) & (m->cap - 1);
	}
	return NULL;
}

/* The value for name, added as 0 when it has none. Null when the arena is out of room. */
static uint32_t* asm_map_slot(dd_arena* a, asm_map* m, dd_string name)
{
	uint32_t* found = asm_map_get(m, name);
	size_t i;
	if (found != NULL)
	{
		return found;
	}
	if (m->cap != 0 && (m->keys == NULL || m->values == NULL))
	{
		return NULL;
	}
	if ((m->len + 1) * 2 > m->cap)
	{
		const size_t cap = m->cap != 0 ? m->cap * 2 : 64;
		dd_string* keys = (dd_string*)dd_arena_array(a, cap, sizeof(dd_string), _Alignof(dd_string));
		uint32_t* values = (uint32_t*)dd_arena_array(a, cap, sizeof(uint32_t), _Alignof(uint32_t));
		if (keys == NULL || values == NULL)
		{
			return NULL;
		}
		for (size_t k = 0; k < m->cap; ++k)
		{
			if (m->keys[k].p != NULL)
			{
				size_t j = asm_hash_ci(m->keys[k]) & (cap - 1);
				while (keys[j].p != NULL)
				{
					j = (j + 1) & (cap - 1);
				}
				keys[j] = m->keys[k];
				values[j] = m->values[k];
			}
		}
		m->keys = keys;
		m->values = values;
		m->cap = cap;
	}
	if (m->keys == NULL || m->values == NULL)
	{
		return NULL;
	}
	i = asm_hash_ci(name) & (m->cap - 1);
	while (m->keys[i].p != NULL)
	{
		i = (i + 1) & (m->cap - 1);
	}
	m->keys[i] = name;
	m->values[i] = 0;
	m->len += 1;
	return &m->values[i];
}

static void asm_record_error(asm_ctx* ctx, dd_string file, int32_t line, dd_string message)
{
	asm_error e;
	if (ctx->error_count >= ASM_MAX_ERRORS)
	{
		return;
	}
	e.file = file;
	e.message = message;
	e.line = line;
	if (!asm_add_error(ctx, e))
	{
		return;
	}
	if (ctx->first_error.len == 0)
	{
		ctx->first_error = message;
		ctx->error_line = line;
	}
}

static bool asm_define_symbol(asm_ctx* ctx, dd_string name, int64_t value, bool is_equate, dd_string file, int32_t line)
{
	asm_symbol sym;
	if (asm_find_symbol(ctx, name) != NULL)
	{
		asm_record_error(ctx, file, line,
		                 asm_cat3(ctx->a, dd_string_cstr("duplicate symbol '"), name, dd_string_cstr("'")));
		return false;
	}
	sym.name = name;
	sym.file = file;
	sym.value = value;
	sym.is_equate = is_equate;
	sym.line = line;
	return asm_add_symbol(ctx, sym);
}

/* ---- The expression evaluator -------------------------------------------------------------------------------- */

/* Recursive descent, as the operators bind: leading < or > applies to the whole expression (the 6502's #<label+1);
   then () and unary + - ~ < >, * / %, + -, << >>, &, ^, |. Undefined symbols are unresolved unless strict. */
typedef struct asm_expr
{
	asm_ctx* ctx;
	dd_string s;
	size_t pos;
	bool has_addr;
	int64_t addr;
	bool strict;
	uint32_t depth; /* the parentheses and unary operators open around the operand being read */
} asm_expr;

static asm_eval asm_value(int64_t v)
{
	asm_eval r;
	r.ok = true;
	r.resolved = true;
	r.value = v;
	r.unresolved = asm_empty();
	r.error = asm_empty();
	return r;
}

static asm_eval asm_fail(dd_string msg)
{
	asm_eval r = asm_value(0);
	r.ok = false;
	r.resolved = false;
	r.error = msg;
	return r;
}

static asm_eval asm_unresolved(dd_string name)
{
	asm_eval r = asm_value(0);
	r.resolved = false;
	r.unresolved = name;
	return r;
}

/* Merges a right-hand operand into lhs: lhs stays unresolved, naming the first unresolved symbol, if either is. */
static void asm_merge(asm_eval* lhs, const asm_eval* rhs)
{
	lhs->resolved = false;
	if (lhs->unresolved.len == 0)
	{
		lhs->unresolved = rhs->unresolved;
	}
}

static void expr_skip_space(asm_expr* e)
{
	while (e->pos < e->s.len && asm_is_blank(e->s.p[e->pos]))
	{
		++e->pos;
	}
}

static asm_eval expr_or(asm_expr* e);

static asm_eval expr_number(asm_expr* e, dd_string digits, uint32_t base)
{
	uint64_t v = 0;
	(void)e;
	for (size_t i = 0; i < digits.len; ++i)
	{
		const uint32_t c = digits.p[i];
		uint32_t d;
		if (c >= '0' && c <= '9')
		{
			d = c - '0';
		}
		else if (c >= 'a' && c <= 'f')
		{
			d = c - 'a' + 10;
		}
		else
		{
			d = c - 'A' + 10;
		}
		v = v * base + d;
		if (v > UINT64_C(0xFFFFFFFF))
		{
			return asm_fail(dd_string_cstr("number out of range"));
		}
	}
	return asm_value((int64_t)v);
}

static asm_eval expr_primary_operand(asm_expr* e);

/* One operand, with the depth of nesting it sits at checked: a source nested past ASM_MAX_EXPR_DEPTH is an error, not a
   stack overflow. */
static asm_eval expr_primary(asm_expr* e)
{
	asm_eval r;
	if (e->depth >= ASM_MAX_EXPR_DEPTH)
	{
		return asm_fail(dd_string_cstr("expression nested too deeply"));
	}
	e->depth += 1;
	r = expr_primary_operand(e);
	e->depth -= 1;
	return r;
}

static asm_eval expr_product(asm_expr* e)
{
	asm_eval lhs = expr_primary(e);
	while (lhs.ok)
	{
		uint8_t op;
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos >= e->s.len || (e->s.p[e->pos] != '*' && e->s.p[e->pos] != '/' && e->s.p[e->pos] != '%'))
		{
			break;
		}
		op = e->s.p[e->pos++];
		rhs = expr_primary(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else if (op == '*')
		{
			lhs.value = (int64_t)((uint64_t)lhs.value * (uint64_t)rhs.value);
		}
		else if (rhs.value == 0)
		{
			return asm_fail(dd_string_cstr("division by zero"));
		}
		else if (op == '/')
		{
			lhs.value = rhs.value == -1 ? (int64_t)(0 - (uint64_t)lhs.value) : lhs.value / rhs.value;
		}
		else
		{
			lhs.value = rhs.value == -1 ? 0 : lhs.value % rhs.value;
		}
	}
	return lhs;
}

static asm_eval expr_sum(asm_expr* e)
{
	asm_eval lhs = expr_product(e);
	while (lhs.ok)
	{
		uint8_t op;
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos >= e->s.len || (e->s.p[e->pos] != '+' && e->s.p[e->pos] != '-'))
		{
			break;
		}
		op = e->s.p[e->pos++];
		rhs = expr_product(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else if (op == '+')
		{
			lhs.value = (int64_t)((uint64_t)lhs.value + (uint64_t)rhs.value);
		}
		else
		{
			lhs.value = (int64_t)((uint64_t)lhs.value - (uint64_t)rhs.value);
		}
	}
	return lhs;
}

static asm_eval expr_shift(asm_expr* e)
{
	asm_eval lhs = expr_sum(e);
	while (lhs.ok)
	{
		bool shl;
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos + 1 >= e->s.len)
		{
			break;
		}
		shl = e->s.p[e->pos] == '<' && e->s.p[e->pos + 1] == '<';
		if (!shl && !(e->s.p[e->pos] == '>' && e->s.p[e->pos + 1] == '>'))
		{
			break;
		}
		e->pos += 2;
		rhs = expr_sum(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else if (rhs.value < 0 || rhs.value >= 63)
		{
			return asm_fail(dd_string_cstr("shift count out of range"));
		}
		else if (shl)
		{
			lhs.value = (int64_t)((uint64_t)lhs.value << rhs.value);
		}
		else
		{
			lhs.value = lhs.value >> rhs.value;
		}
	}
	return lhs;
}

static asm_eval expr_and(asm_expr* e)
{
	asm_eval lhs = expr_shift(e);
	while (lhs.ok)
	{
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos >= e->s.len || e->s.p[e->pos] != '&')
		{
			break;
		}
		++e->pos;
		rhs = expr_shift(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else
		{
			lhs.value &= rhs.value;
		}
	}
	return lhs;
}

static asm_eval expr_xor(asm_expr* e)
{
	asm_eval lhs = expr_and(e);
	while (lhs.ok)
	{
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos >= e->s.len || e->s.p[e->pos] != '^')
		{
			break;
		}
		++e->pos;
		rhs = expr_and(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else
		{
			lhs.value ^= rhs.value;
		}
	}
	return lhs;
}

static asm_eval expr_or(asm_expr* e)
{
	asm_eval lhs = expr_xor(e);
	while (lhs.ok)
	{
		asm_eval rhs;
		expr_skip_space(e);
		if (e->pos >= e->s.len || e->s.p[e->pos] != '|')
		{
			break;
		}
		++e->pos;
		rhs = expr_xor(e);
		if (!rhs.ok)
		{
			return rhs;
		}
		if (!lhs.resolved || !rhs.resolved)
		{
			asm_merge(&lhs, &rhs);
		}
		else
		{
			lhs.value |= rhs.value;
		}
	}
	return lhs;
}

static asm_eval expr_primary_operand(asm_expr* e)
{
	uint8_t ch;
	expr_skip_space(e);
	if (e->pos >= e->s.len)
	{
		return asm_fail(dd_string_cstr("unexpected end of expression"));
	}

	ch = e->s.p[e->pos];
	if (ch == '+')
	{
		++e->pos;
		return expr_primary(e);
	}
	if (ch == '-')
	{
		asm_eval v;
		++e->pos;
		v = expr_primary(e);
		if (v.ok && v.resolved)
		{
			v.value = (int64_t)(0 - (uint64_t)v.value);
		}
		return v;
	}
	if (ch == '~')
	{
		asm_eval v;
		++e->pos;
		v = expr_primary(e);
		if (v.ok && v.resolved)
		{
			v.value = ~v.value;
		}
		return v;
	}
	if (ch == '<' || ch == '>')
	{
		asm_eval v;
		++e->pos;
		v = expr_primary(e);
		if (v.ok && v.resolved)
		{
			v.value = ch == '<' ? (v.value & 0xFF) : ((v.value >> 8) & 0xFF);
		}
		return v;
	}
	if (ch == '(')
	{
		asm_eval v;
		++e->pos;
		v = expr_or(e);
		if (!v.ok)
		{
			return v;
		}
		expr_skip_space(e);
		if (e->pos >= e->s.len || e->s.p[e->pos] != ')')
		{
			return asm_fail(dd_string_cstr("missing closing ')'"));
		}
		++e->pos;
		return v;
	}
	if (ch == '*')
	{
		++e->pos;
		if (!e->has_addr)
		{
			return asm_unresolved(dd_string_cstr("*"));
		}
		return asm_value(e->addr);
	}
	if (ch == '\'')
	{
		uint32_t cp = 0;
		uint8_t b = 0;
		++e->pos;
		if (!asm_next_codepoint(e->s, &e->pos, &cp))
		{
			return asm_fail(dd_string_cstr("empty character literal"));
		}
		if (e->pos >= e->s.len || e->s.p[e->pos] != '\'')
		{
			return asm_fail(dd_string_cstr("unterminated character literal"));
		}
		++e->pos;
		if (!asm_codepoint_to_petscii(cp, &b))
		{
			return asm_fail(dd_string_cstr("character has no PETSCII code"));
		}
		return asm_value(b);
	}
	if (ch == '$' || (ch == '0' && e->pos + 1 < e->s.len && (e->s.p[e->pos + 1] == 'x' || e->s.p[e->pos + 1] == 'X')))
	{
		size_t start;
		if (ch == '$')
		{
			++e->pos;
		}
		else
		{
			e->pos += 2;
		}
		start = e->pos;
		while (e->pos < e->s.len && asm_is_xdigit(e->s.p[e->pos]))
		{
			++e->pos;
		}
		if (e->pos == start || (e->pos < e->s.len && (asm_is_ident_char(e->s.p[e->pos]) || e->s.p[e->pos] == '$')))
		{
			return asm_fail(dd_string_cstr("invalid hexadecimal number"));
		}
		return expr_number(e, c64_string_sub(e->s, start, e->pos - start), 16);
	}
	if (ch == '%')
	{
		size_t start;
		++e->pos;
		start = e->pos;
		while (e->pos < e->s.len && (e->s.p[e->pos] == '0' || e->s.p[e->pos] == '1'))
		{
			++e->pos;
		}
		if (e->pos == start || (e->pos < e->s.len && (asm_is_ident_char(e->s.p[e->pos]) || e->s.p[e->pos] == '$')))
		{
			return asm_fail(dd_string_cstr("invalid binary number"));
		}
		return expr_number(e, c64_string_sub(e->s, start, e->pos - start), 2);
	}
	if (asm_is_digit(ch))
	{
		const size_t start = e->pos;
		while (e->pos < e->s.len && asm_is_digit(e->s.p[e->pos]))
		{
			++e->pos;
		}
		if (e->pos < e->s.len && (asm_is_ident_char(e->s.p[e->pos]) || e->s.p[e->pos] == '$'))
		{
			return asm_fail(dd_string_cstr("invalid decimal number"));
		}
		return expr_number(e, c64_string_sub(e->s, start, e->pos - start), 10);
	}
	if (asm_is_ident_start(ch))
	{
		const size_t start = e->pos;
		const asm_symbol* sym;
		dd_string text;
		++e->pos;
		while (e->pos < e->s.len && asm_is_ident_char(e->s.p[e->pos]))
		{
			++e->pos;
		}
		text = c64_string_sub(e->s, start, e->pos - start);
		sym = asm_find_symbol_ci(e->ctx, text);
		if (sym != NULL)
		{
			return asm_value(sym->value);
		}
		return asm_unresolved(text);
	}
	return asm_fail(asm_cat3(e->ctx->a, dd_string_cstr("invalid expression '"), e->s, dd_string_cstr("'")));
}

/* A whole expression: its value, or whether it is unresolved, or its error. */
static asm_eval asm_eval_expr(asm_ctx* ctx, dd_string text, bool has_addr, int64_t addr, bool strict)
{
	asm_expr e;
	asm_eval r;
	uint8_t byte_sel = 0;

	e.ctx = ctx;
	e.s = asm_trim(text);
	e.pos = 0;
	e.has_addr = has_addr;
	e.addr = addr;
	e.strict = strict;
	e.depth = 0;

	if (e.s.len == 0)
	{
		return asm_fail(dd_string_cstr("missing value"));
	}
	expr_skip_space(&e);
	if (e.pos < e.s.len && (e.s.p[e.pos] == '<' || e.s.p[e.pos] == '>'))
	{
		byte_sel = e.s.p[e.pos++];
	}

	r = expr_or(&e);
	if (!r.ok)
	{
		return r;
	}
	expr_skip_space(&e);
	if (e.pos < e.s.len)
	{
		return asm_fail(asm_cat3(ctx->a, dd_string_cstr("invalid expression '"), e.s, dd_string_cstr("'")));
	}

	if (!r.resolved)
	{
		if (strict)
		{
			return asm_fail(asm_cat3(ctx->a, dd_string_cstr("undefined symbol '"), r.unresolved, dd_string_cstr("'")));
		}
		return r;
	}
	if (byte_sel == '<')
	{
		r.value &= 0xFF;
	}
	else if (byte_sel == '>')
	{
		r.value = (r.value >> 8) & 0xFF;
	}
	return r;
}

/* Index of the ')' that closes the '(' at start, respecting quotes; npos when unmatched. */
static size_t asm_match_paren(dd_string s, size_t start)
{
	int32_t depth = 0;
	uint8_t quote = 0;
	for (size_t i = start; i < s.len; ++i)
	{
		const uint8_t ch = s.p[i];
		if (quote != 0)
		{
			if (ch == quote)
			{
				quote = 0;
			}
		}
		else if (ch == '"' || ch == '\'')
		{
			quote = ch;
		}
		else if (ch == '(')
		{
			++depth;
		}
		else if (ch == ')')
		{
			--depth;
			if (depth == 0)
			{
				return i;
			}
		}
	}
	return (size_t)-1;
}

/* A trailing ",X" or ",Y" at parenthesis depth 0: the base before it and the register. */
static bool asm_split_trailing(dd_string s, dd_string* base, uint8_t* reg)
{
	int32_t depth = 0;
	uint8_t quote = 0;
	size_t comma = (size_t)-1;
	dd_string tail;

	for (size_t i = 0; i < s.len; ++i)
	{
		const uint8_t ch = s.p[i];
		if (quote != 0)
		{
			if (ch == quote)
			{
				quote = 0;
			}
		}
		else if (ch == '"' || ch == '\'')
		{
			quote = ch;
		}
		else if (ch == '(')
		{
			++depth;
		}
		else if (ch == ')' && depth > 0)
		{
			--depth;
		}
		else if (ch == ',' && depth == 0)
		{
			comma = i;
		}
	}
	if (comma == (size_t)-1)
	{
		return false;
	}
	tail = asm_trim(c64_string_sub(s, comma + 1, s.len - comma - 1));
	if (tail.len == 1 && (tail.p[0] == 'X' || tail.p[0] == 'x' || tail.p[0] == 'Y' || tail.p[0] == 'y'))
	{
		*base = asm_trim(c64_string_sub(s, 0, comma));
		*reg = asm_upper(tail.p[0]);
		return true;
	}
	return false;
}

/* The operand takes mode, leaving expr for the value. */
static asm_classified asm_classified_as(asm_mode mode, dd_string expr)
{
	asm_classified r;
	r.found = true;
	r.mode = mode;
	r.expr = expr;
	return r;
}

/* The addressing mode an operand takes for a mnemonic, and the expression it leaves for the value. */
static asm_classified asm_classify(asm_ctx* ctx, dd_string operand, const asm_mnemonic* ops, int64_t line_addr)
{
	asm_classified r;
	const dd_string op = asm_trim(operand);
	dd_string base;
	uint8_t reg = 0;

	r.found = false;
	r.mode = ASM_IMP;
	r.expr = asm_empty();
	if (op.len == 0)
	{
		if (ops->op[ASM_IMP] >= 0)
		{
			return asm_classified_as(ASM_IMP, asm_empty());
		}
		if (ops->op[ASM_ACC] >= 0)
		{
			return asm_classified_as(ASM_ACC, asm_empty());
		}
		return r;
	}
	if (op.len == 1 && (op.p[0] == 'A' || op.p[0] == 'a') && ops->op[ASM_ACC] >= 0)
	{
		return asm_classified_as(ASM_ACC, asm_empty());
	}
	if (op.p[0] == '#')
	{
		return asm_classified_as(ASM_IMM, asm_trim(c64_string_sub(op, 1, op.len - 1)));
	}
	if (ops->op[ASM_REL] >= 0)
	{
		return asm_classified_as(ASM_REL, op);
	}

	if (op.p[0] == '(')
	{
		const size_t close = asm_match_paren(op, 0);
		if (close != (size_t)-1)
		{
			const dd_string inside = asm_trim(c64_string_sub(op, 1, close - 1));
			const dd_string after = asm_trim(c64_string_sub(op, close + 1, op.len - close - 1));
			if (after.len == 0)
			{
				if (asm_split_trailing(inside, &base, &reg) && reg == 'X' && ops->op[ASM_INDX] >= 0)
				{
					return asm_classified_as(ASM_INDX, base);
				}
				if (ops->op[ASM_IND] >= 0)
				{
					return asm_classified_as(ASM_IND, inside);
				}
			}
			else if (after.p[0] == ',')
			{
				const dd_string tail = asm_trim(c64_string_sub(after, 1, after.len - 1));
				if (tail.len == 1 && (tail.p[0] == 'Y' || tail.p[0] == 'y') && ops->op[ASM_INDY] >= 0)
				{
					return asm_classified_as(ASM_INDY, inside);
				}
			}
		}
	}

	if (asm_split_trailing(op, &base, &reg))
	{
		const asm_mode zp = reg == 'X' ? ASM_ZPX : ASM_ZPY;
		const asm_mode abs_mode = reg == 'X' ? ASM_ABSX : ASM_ABSY;
		const asm_eval ev = asm_eval_expr(ctx, base, true, line_addr, false);
		const bool zero_page = ev.ok && ev.resolved && ev.value >= 0 && ev.value <= 0xFF && ops->op[zp] >= 0;
		return asm_classified_as(zero_page ? zp : abs_mode, base);
	}

	{
		const asm_eval ev = asm_eval_expr(ctx, op, true, line_addr, false);
		const bool zero_page = ev.ok && ev.resolved && ev.value >= 0 && ev.value <= 0xFF && ops->op[ASM_ZP] >= 0;
		return asm_classified_as(zero_page ? ASM_ZP : ASM_ABS, op);
	}
}

/* ---- Includes and the files they read ------------------------------------------------------------------------ */

typedef struct asm_stack
{
	dd_string names[ASM_MAX_INCLUDE_DEPTH + 2];
	int32_t depth;
} asm_stack;

static bool asm_stack_has(const asm_stack* stack, dd_string name)
{
	for (int32_t i = 0; i < stack->depth; ++i)
	{
		if (dd_string_eq(stack->names[i], name))
		{
			return true;
		}
	}
	return false;
}

static bool asm_add_source_line(asm_ctx* ctx, const asm_source_line* line)
{
	asm_source_line* lines = (asm_source_line*)asm_room(ctx->a, ctx->lines, &ctx->line_cap, ctx->line_count,
	                                                    sizeof *line, _Alignof(asm_source_line));
	if (lines == NULL)
	{
		return false;
	}
	ctx->lines = lines;
	ctx->lines[ctx->line_count++] = *line;
	return true;
}

/* Reads a file through the caller's reader, copying what it gives into the arena: the reader's bytes need not outlive the
   call. DD_NOT_FOUND when there is no reader or no such file; DD_LIMIT when the bytes would pass the budget for INCLUDE and
   INCBIN together, checked before anything is copied. */
static dd_status asm_read_file(asm_ctx* ctx, dd_string name, dd_string* out)
{
	dd_view_u8 data;
	if (ctx->options == NULL || ctx->options->files.read == NULL)
	{
		return DD_NOT_FOUND;
	}
	if (ctx->options->files.read(ctx->options->files.ctx, name, &data) != DD_OK)
	{
		return DD_NOT_FOUND;
	}
	if (data.len > (size_t)ASM_MAX_INCLUDE_BYTES - ctx->include_bytes)
	{
		return DD_LIMIT;
	}
	ctx->include_bytes += data.len;
	*out = dd_arena_string(ctx->a, dd_string_make(data.p, data.len));
	return DD_OK;
}

/* Records the error of a budget that ran out at line, and stops the expansion, which unwinds at once. */
static void asm_expansion_stop(asm_ctx* ctx, dd_string filename, int32_t line, dd_string message)
{
	asm_record_error(ctx, filename, line, message);
	ctx->expansion_stopped = true;
}

/* Adds the lines of source, with the INCLUDEs in them expanded in place. Every INCLUDE and line counts against its budget,
   so a source whose INCLUDEs fan out is refused in bounded time and memory, not expanded to its end. */
static void asm_expand(asm_ctx* ctx, dd_string source, dd_string filename, asm_stack* stack)
{
	int32_t line_num = 1;
	size_t pos = 0;

	if (stack->depth > ASM_MAX_INCLUDE_DEPTH)
	{
		asm_record_error(ctx, filename, 1, dd_string_cstr("INCLUDE depth exceeded"));
		return;
	}
	stack->names[stack->depth++] = filename;

	for (; !ctx->expansion_stopped;)
	{
		size_t end = pos;
		bool more;
		dd_string raw;
		dd_string code;
		dd_string trimmed;
		bool label_col;

		while (end < source.len && source.p[end] != '\n')
		{
			++end;
		}
		more = end < source.len;
		raw = c64_string_sub(source, pos, end - pos);
		if (raw.len != 0 && raw.p[raw.len - 1] == '\r')
		{
			raw = c64_string_sub(raw, 0, raw.len - 1);
		}
		code = asm_strip_comment(raw);
		trimmed = asm_trim(code);
		label_col = code.len != 0 && asm_is_ident_start(code.p[0]);

		if (trimmed.len != 0)
		{
			const asm_line p = asm_parse_line(ctx->a, ctx->mnemonics, trimmed, label_col);
			if (p.directive == ASM_DIR_INCLUDE)
			{
				dd_string literal;
				const dd_string inc_name = asm_string_literal(p.operand, &literal) ? literal : asm_trim(p.operand);
				dd_string text;
				dd_status status;
				if (inc_name.len == 0)
				{
					asm_record_error(ctx, filename, line_num, dd_string_cstr("INCLUDE requires a filename"));
				}
				else if (asm_stack_has(stack, inc_name))
				{
					asm_record_error(ctx, filename, line_num,
					                 asm_cat3(ctx->a, dd_string_cstr("circular INCLUDE '"), inc_name,
					                          dd_string_cstr("'")));
				}
				else if (ctx->options == NULL || ctx->options->files.read == NULL)
				{
					asm_record_error(ctx, filename, line_num,
					                 asm_cat3(ctx->a,
					                          dd_string_cstr("INCLUDE unavailable: no file reader configured for '"),
					                          inc_name, dd_string_cstr("'")));
				}
				else if (ctx->includes >= ASM_MAX_INCLUDES)
				{
					asm_expansion_stop(ctx, filename, line_num,
					                   asm_cat3(ctx->a, dd_string_cstr("INCLUDE expansion too large: more than "),
					                            asm_i64(ctx->a, ASM_MAX_INCLUDES),
					                            dd_string_cstr(" INCLUDE statements")));
				}
				else
				{
					ctx->includes += 1;
					status = asm_read_file(ctx, inc_name, &text);
					if (status == DD_OK)
					{
						asm_expand(ctx, text, inc_name, stack);
					}
					else if (status == DD_LIMIT)
					{
						asm_expansion_stop(ctx, filename, line_num,
						                   asm_cat3(ctx->a,
						                            dd_string_cstr(
														"INCLUDE expansion too large: the included files exceed "),
						                            asm_i64(ctx->a, ASM_MAX_INCLUDE_BYTES), dd_string_cstr(" bytes")));
					}
					else
					{
						asm_record_error(ctx, filename, line_num,
						                 asm_cat3(ctx->a, dd_string_cstr("included file not found: '"), inc_name,
						                          dd_string_cstr("'")));
					}
				}
			}
			else
			{
				asm_source_line sl;
				sl.file = filename;
				sl.line_num = line_num;
				sl.trimmed = trimmed;
				sl.label_col = label_col;
				if (ctx->line_count >= ASM_MAX_SOURCE_LINES)
				{
					asm_expansion_stop(ctx, filename, line_num,
					                   asm_cat3(ctx->a, dd_string_cstr("source too long: more than "),
					                            asm_i64(ctx->a, ASM_MAX_SOURCE_LINES),
					                            dd_string_cstr(" lines after INCLUDE expansion")));
				}
				else if (!asm_add_source_line(ctx, &sl))
				{
					ctx->expansion_stopped = true;
				}
			}
		}

		if (!more)

		{
			break;
		}
		pos = end + 1;
		++line_num;
	}
	--stack->depth;
}

/* The bytes an INCBIN names: read once, then kept. Null after a recorded error. */
static const asm_binary* asm_load_binary(asm_ctx* ctx, dd_string name, dd_string file, int32_t line)
{
	asm_binary b;
	dd_string data;
	dd_slice_u8 copy;
	dd_status status;

	for (size_t i = 0; i < ctx->binary_count; ++i)
	{
		if (dd_string_eq(ctx->binaries[i].name, name))
		{
			return &ctx->binaries[i];
		}
	}

	if (ctx->options == NULL || ctx->options->files.read == NULL)
	{
		asm_record_error(ctx, file, line,
		                 asm_cat3(ctx->a, dd_string_cstr("INCBIN unavailable: no file reader configured for '"), name,
		                          dd_string_cstr("'")));
		return NULL;
	}
	status = asm_read_file(ctx, name, &data);
	if (status == DD_LIMIT)
	{
		asm_record_error(ctx, file, line,
		                 asm_cat3(ctx->a, dd_string_cstr("INCBIN: the included files exceed "),
		                          asm_i64(ctx->a, ASM_MAX_INCLUDE_BYTES), dd_string_cstr(" bytes")));
		return NULL;
	}
	if (status != DD_OK)
	{
		asm_record_error(ctx, file, line,
		                 asm_cat3(ctx->a, dd_string_cstr("file not found: '"), name, dd_string_cstr("'")));
		return NULL;
	}
	copy = dd_arena_bytes(ctx->a, data.len);
	if (copy.p == NULL && data.len != 0)
	{
		return NULL;
	}
	if (data.len != 0)
	{
		memcpy(copy.p, data.p, data.len);
	}
	b.name = name;
	b.bytes = dd_view_u8_make(copy.p, data.len);
	if (!asm_add_binary(ctx, b))
	{
		return NULL;
	}
	return &ctx->binaries[ctx->binary_count - 1];
}

/* ---- Emitting ------------------------------------------------------------------------------------------------ */

static void asm_set_origin(asm_ctx* ctx, int64_t target, dd_string file, int32_t line)
{
	if (target < 0 || target > 0xFFFF)
	{
		asm_record_error(ctx, file, line, dd_string_cstr("origin address out of range ($0000-$FFFF)"));
		return;
	}
	if (!ctx->started)
	{
		ctx->addr = target;
		return;
	}
	if (target < ctx->addr)
	{
		asm_record_error(ctx, file, line, dd_string_cstr("ORG cannot move backwards after emitting code or data"));
		return;
	}
	if (ctx->final)
	{
		/* Contiguous output is padded with zeroes while the segments stay distinct. */
		const size_t gap = (size_t)(target - ctx->addr);
		if (ctx->emitted + gap > ASM_MAX_OUTPUT)
		{
			asm_record_error(ctx, file, line, dd_string_cstr("program exceeds 64K of output"));
			return;
		}
		for (size_t k = 0; k < gap; ++k)
		{
			if (!asm_buf_put(ctx->a, &ctx->bytes, 0))
			{
				return;
			}
		}
		ctx->emitted += gap;
	}
	ctx->addr = target;
}

static bool asm_emit(asm_ctx* ctx, uint8_t b, dd_string file, int32_t line)
{
	if (ctx->addr < 0 || ctx->addr > 0xFFFF)
	{
		asm_record_error(ctx, file, line, dd_string_cstr("address wrapped past $FFFF"));
		return false;
	}
	if (!ctx->started)
	{
		ctx->origin = (uint16_t)ctx->addr;
		ctx->started = true;
	}
	if (ctx->emitted >= ASM_MAX_OUTPUT)
	{
		asm_record_error(ctx, file, line, dd_string_cstr("program exceeds 64K of output"));
		return false;
	}
	if (ctx->final)
	{
		if (!asm_buf_put(ctx->a, &ctx->bytes, b))
		{
			return false;
		}
		if (ctx->segment_count == 0 || (int64_t)ctx->segments[ctx->segment_count - 1].origin +
		                                       (int64_t)ctx->segments[ctx->segment_count - 1].len !=
		                                   ctx->addr)
		{
			asm_segment seg;
			seg.origin = (uint16_t)ctx->addr;
			seg.start = ctx->bytes.len - 1;
			seg.len = 0;
			if (!asm_add_segment(ctx, seg))
			{
				return false;
			}
		}
		++ctx->segments[ctx->segment_count - 1].len;
	}
	++ctx->emitted;
	++ctx->addr;
	return true;
}

/* The bytes a data directive gives, in out. Text is PETSCII, ASCIIZ ends with a zero. False after a recorded error. */
static bool asm_data_bytes(asm_ctx* ctx, const asm_line* p, int64_t line_addr, bool strict, dd_string file,
                           int32_t line, asm_buf* out)
{
	dd_view_string items;

	if (p->operand.len == 0)
	{
		asm_record_error(ctx, file, line, dd_string_cstr("data directive requires at least one operand"));
		return false;
	}
	if (!asm_split_list(ctx->a, p->operand, &items))
	{
		return false;
	}
	for (size_t i = 0; i < items.len; ++i)
	{
		dd_string text;
		asm_eval ev;
		if (items.p[i].len == 0)
		{
			asm_record_error(ctx, file, line, dd_string_cstr("empty operand in data directive"));
			return false;
		}
		if (asm_string_literal(items.p[i], &text))
		{
			const char* err = NULL;
			if (!asm_encode_petscii(ctx->a, text, out, &err))
			{
				asm_record_error(ctx, file, line, dd_string_cstr(err));
				return false;
			}
			continue;
		}
		ev = asm_eval_expr(ctx, items.p[i], true, line_addr, strict);
		if (!ev.ok)
		{
			asm_record_error(ctx, file, line, ev.error);
			return false;
		}
		if (!ev.resolved)
		{
			if (!asm_buf_put(ctx->a, out, 0))
			{
				return false;
			}
		}
		else if (ev.value < -128 || ev.value > 0xFF)
		{
			asm_record_error(ctx, file, line,
			                 asm_cat3(ctx->a, dd_string_cstr("value "), asm_i64(ctx->a, ev.value),
			                          dd_string_cstr(" does not fit in a byte")));
			return false;
		}
		else if (!asm_buf_put(ctx->a, out, (uint8_t)(ev.value & 0xFF)))
		{
			return false;
		}
	}
	if (p->directive == ASM_DIR_ASCIIZ && !asm_buf_put(ctx->a, out, 0))
	{
		return false;
	}
	return true;
}

/* ---- The passes ---------------------------------------------------------------------------------------------- */

static void asm_pass1_directive(asm_ctx* ctx, const asm_source_line* ln, const asm_line* p, int64_t line_addr)
{
	dd_string file = ln->file;
	int32_t line = ln->line_num;

	switch (p->directive)
	{
	case ASM_DIR_ORG:
	{
		const asm_eval ev = asm_eval_expr(ctx, p->operand, true, line_addr, true);
		if (!ev.ok)
		{
			asm_record_error(ctx, file, line, ev.error);
		}
		else
		{
			asm_set_origin(ctx, ev.value, file, line);
		}
		break;
	}
	case ASM_DIR_BYTE:
	case ASM_DIR_TEXT:
	case ASM_DIR_ASCIIZ:
	{
		asm_buf tmp;
		memset(&tmp, 0, sizeof tmp);
		if (asm_data_bytes(ctx, p, line_addr, false, file, line, &tmp))
		{
			for (size_t k = 0; k < tmp.len; ++k)
			{
				if (!asm_emit(ctx, 0, file, line))
				{
					break;
				}
			}
		}
		break;
	}
	case ASM_DIR_WORD:
	{
		dd_view_string items;
		if (p->operand.len == 0)
		{
			asm_record_error(ctx, file, line, dd_string_cstr("WORD requires at least one operand"));
			break;
		}
		if (!asm_split_list(ctx->a, p->operand, &items))
		{
			break;
		}
		for (size_t i = 0; i < items.len; ++i)
		{
			if (items.p[i].len == 0)
			{
				asm_record_error(ctx, file, line, dd_string_cstr("empty operand in WORD directive"));
				break;
			}
			if (!asm_emit(ctx, 0, file, line) || !asm_emit(ctx, 0, file, line))
			{
				break;
			}
		}
		break;
	}
	case ASM_DIR_FILL:
	{
		dd_view_string items;
		asm_eval cnt;
		if (!asm_split_list(ctx->a, p->operand, &items))
		{
			break;
		}
		if (items.len == 0 || items.p[0].len == 0 || items.len > 2)
		{
			asm_record_error(ctx, file, line, dd_string_cstr("FILL expects count [, value]"));
			break;
		}
		cnt = asm_eval_expr(ctx, items.p[0], true, line_addr, true);
		if (!cnt.ok)
		{
			asm_record_error(ctx, file, line, cnt.error);
			break;
		}
		if (cnt.value < 0 || cnt.value > (int64_t)ASM_MAX_OUTPUT)
		{
			asm_record_error(ctx, file, line, dd_string_cstr("FILL count out of range"));
			break;
		}
		for (int64_t k = 0; k < cnt.value; ++k)
		{
			if (!asm_emit(ctx, 0, file, line))
			{
				break;
			}
		}
		break;
	}
	case ASM_DIR_INCBIN:
	{
		dd_string literal;
		const dd_string name = asm_string_literal(p->operand, &literal) ? literal : asm_trim(p->operand);
		const asm_binary* data = asm_load_binary(ctx, name, file, line);
		if (data != NULL)
		{
			for (size_t k = 0; k < data->bytes.len; ++k)
			{
				if (!asm_emit(ctx, 0, file, line))
				{
					break;
				}
			}
		}
		break;
	}
	case ASM_DIR_NONE:
	case ASM_DIR_EQU:
	case ASM_DIR_INCLUDE: break;
	}
}

static void asm_pass2_directive(asm_ctx* ctx, const asm_source_line* ln, const asm_line* p, int64_t line_addr)
{
	dd_string file = ln->file;
	int32_t line = ln->line_num;

	switch (p->directive)
	{
	case ASM_DIR_ORG:
	{
		const asm_eval ev = asm_eval_expr(ctx, p->operand, true, line_addr, true);
		if (!ev.ok)
		{
			asm_record_error(ctx, file, line, ev.error);
		}
		else
		{
			asm_set_origin(ctx, ev.value, file, line);
		}
		break;
	}
	case ASM_DIR_EQU: break;
	case ASM_DIR_BYTE:
	case ASM_DIR_TEXT:
	case ASM_DIR_ASCIIZ:
	{
		asm_buf data;
		memset(&data, 0, sizeof data);
		if (asm_data_bytes(ctx, p, line_addr, true, file, line, &data))
		{
			for (size_t k = 0; k < data.len; ++k)
			{
				if (!asm_emit(ctx, data.p[k], file, line))
				{
					break;
				}
			}
		}
		break;
	}
	case ASM_DIR_WORD:
	{
		dd_view_string items;
		if (!asm_split_list(ctx->a, p->operand, &items))
		{
			break;
		}
		for (size_t i = 0; i < items.len; ++i)
		{
			const asm_eval ev = asm_eval_expr(ctx, items.p[i], true, line_addr, true);
			if (!ev.ok)
			{
				asm_record_error(ctx, file, line, ev.error);
				asm_emit(ctx, 0, file, line);
				asm_emit(ctx, 0, file, line);
				continue;
			}
			if (ev.value < -0x8000 || ev.value > 0xFFFF)
			{
				asm_record_error(ctx, file, line,
				                 asm_cat3(ctx->a, dd_string_cstr("value "), asm_i64(ctx->a, ev.value),
				                          dd_string_cstr(" does not fit in a word")));
				asm_emit(ctx, 0, file, line);
				asm_emit(ctx, 0, file, line);
				continue;
			}
			asm_emit(ctx, (uint8_t)(ev.value & 0xFF), file, line);
			asm_emit(ctx, (uint8_t)(((uint64_t)ev.value >> 8) & 0xFF), file, line);
		}
		break;
	}
	case ASM_DIR_FILL:
	{
		dd_view_string items;
		asm_eval cnt;
		uint8_t fill_byte = 0;
		if (!asm_split_list(ctx->a, p->operand, &items) || items.len == 0)
		{
			break;
		}
		cnt = asm_eval_expr(ctx, items.p[0], true, line_addr, true);
		if (items.len == 2)
		{
			const asm_eval val = asm_eval_expr(ctx, items.p[1], true, line_addr, true);
			if (!val.ok)
			{
				asm_record_error(ctx, file, line, val.error);
			}
			else if (val.value < -128 || val.value > 0xFF)
			{
				asm_record_error(ctx, file, line, dd_string_cstr("FILL value does not fit in a byte"));
			}
			else
			{
				fill_byte = (uint8_t)(val.value & 0xFF);
			}
		}
		for (int64_t k = 0; cnt.ok && k < cnt.value; ++k)
		{
			if (!asm_emit(ctx, fill_byte, file, line))
			{
				break;
			}
		}
		break;
	}
	case ASM_DIR_INCBIN:
	{
		dd_string literal;
		const dd_string name = asm_string_literal(p->operand, &literal) ? literal : asm_trim(p->operand);
		const asm_binary* data = asm_load_binary(ctx, name, file, line);
		if (data != NULL)
		{
			for (size_t k = 0; k < data->bytes.len; ++k)
			{
				if (!asm_emit(ctx, data->bytes.p[k], file, line))
				{
					break;
				}
			}
		}
		break;
	}
	case ASM_DIR_NONE:
	case ASM_DIR_INCLUDE: break; /* INCLUDE was expanded before the passes */
	}
}

/* Emits the operand bytes of an instruction whose mode is frozen: the opcode and its operand, or an error and zeros. */
static void asm_pass2_instruction(asm_ctx* ctx, const asm_source_line* ln, const asm_line* p, asm_mode mode,
                                  dd_string expr, int64_t line_addr)
{
	dd_string file = ln->file;
	int32_t line = ln->line_num;
	const asm_mnemonic* ops = asm_find_mnemonic(ctx->mnemonics, p->mnemonic);
	const int32_t size = asm_mode_size(mode, p->mnemonic);

	asm_emit(ctx, (uint8_t)ops->op[mode], file, line);
	if (mode == ASM_IMP)
	{
		if (asm_word_is(p->mnemonic, "BRK"))
		{
			asm_emit(ctx, 0, file, line);
		}
		return;
	}
	if (mode == ASM_ACC)
	{
		return;
	}

	{
		const asm_eval ev = asm_eval_expr(ctx, expr, true, line_addr, true);
		if (!ev.ok)
		{
			asm_record_error(ctx, file, line, ev.error);
			for (int32_t k = 1; k < size; ++k)
			{
				asm_emit(ctx, 0, file, line);
			}
		}
		else if (mode == ASM_REL)
		{
			const int64_t off = (int64_t)((uint64_t)ev.value - (uint64_t)(ctx->addr + 1));
			if (off < -128 || off > 127)
			{
				asm_record_error(ctx, file, line,
				                 asm_cat3(ctx->a, dd_string_cstr("branch target out of range ("), asm_i64(ctx->a, off),
				                          dd_string_cstr(" bytes)")));
				asm_emit(ctx, 0, file, line);
			}
			else
			{
				asm_emit(ctx, (uint8_t)(off & 0xFF), file, line);
			}
		}
		else if (size == 2)
		{
			const int64_t lo = mode == ASM_IMM ? -128 : 0;
			if (ev.value < lo || ev.value > 0xFF)
			{
				asm_record_error(ctx, file, line,
				                 asm_cat3(ctx->a, dd_string_cstr("value "), asm_i64(ctx->a, ev.value),
				                          dd_string_cstr(" does not fit in a byte")));
				asm_emit(ctx, 0, file, line);
			}
			else
			{
				asm_emit(ctx, (uint8_t)(ev.value & 0xFF), file, line);
			}
		}
		else if (ev.value < 0 || ev.value > 0xFFFF)
		{
			asm_record_error(ctx, file, line,
			                 asm_cat3(ctx->a, dd_string_cstr("address "), asm_i64(ctx->a, ev.value),
			                          dd_string_cstr(" is outside $0000-$FFFF")));
			asm_emit(ctx, 0, file, line);
			asm_emit(ctx, 0, file, line);
		}
		else
		{
			asm_emit(ctx, (uint8_t)(ev.value & 0xFF), file, line);
			asm_emit(ctx, (uint8_t)((ev.value >> 8) & 0xFF), file, line);
		}
	}
}

/* A pending equate's place in a heap, a min-heap of line indices. */
static void asm_heap_push(size_t* heap, size_t* len, size_t value)
{
	size_t i = (*len)++;
	while (i > 0)
	{
		const size_t parent = (i - 1) / 2;
		if (heap[parent] <= value)
		{
			break;
		}
		heap[i] = heap[parent];
		i = parent;
	}
	heap[i] = value;
}

/* The least index in the heap, which must not be empty. */
static size_t asm_heap_pop(size_t* heap, size_t* len)
{
	const size_t top = heap[0];
	const size_t last = heap[--*len];
	size_t i = 0;
	for (;;)
	{
		size_t child = 2 * i + 1;
		if (child >= *len)
		{
			break;
		}
		if (child + 1 < *len && heap[child + 1] < heap[child])
		{
			child += 1;
		}
		if (heap[child] >= last)
		{
			break;
		}
		heap[i] = heap[child];
		i = child;
	}
	if (*len > 0)
	{
		heap[i] = last;
	}
	return top;
}

/* An equate waiting on a name: its index in the equate list, and the next waiter on the same name (its position + 1; 0 ends
   the list). */
typedef struct asm_waiter
{
	size_t equate;
	uint32_t next;
	uint32_t reserved;
} asm_waiter;

/* Defines the equates in idx whose values resolve, in the order that repeated passes over all of them would define them. An
   equate that cannot resolve waits on the first name it needs, and is tried again only once that name is defined. A name
   defined wakes its waiters into the pass under way if they come after the equate that defined it, and into the next pass
   otherwise, so the work is linear in the names the equates use rather than in the number of passes. idx is ascending and
   resolved[i] is set for each equate defined. False when the arena is out of room. */
static bool asm_settle(asm_ctx* ctx, const asm_line* parsed, const asm_source_line* lines, bool* resolved,
                       const size_t* idx, size_t count)
{
	size_t* pass;
	size_t pass_len = 0;
	size_t* next;
	size_t next_len = 0;
	asm_map waiting = {NULL, NULL, 0, 0};
	asm_waiter* waiters = NULL;
	size_t waiter_cap = 0;
	size_t waiter_len = 0;

	if (count == 0)
	{
		return true;
	}
	pass = (size_t*)dd_arena_array(ctx->a, count, sizeof(size_t), _Alignof(size_t));
	next = (size_t*)dd_arena_array(ctx->a, count, sizeof(size_t), _Alignof(size_t));
	if (pass == NULL || next == NULL)
	{
		return false;
	}
	for (size_t k = 0; k < count; ++k)
	{
		pass[k] = idx[k];
	}
	pass_len = count;

	for (;;)
	{
		size_t i;
		asm_eval ev;
		uint32_t* head;
		if (pass_len == 0)
		{
			if (next_len == 0)
			{
				return true;
			}
			for (size_t k = 0; k < next_len; ++k)
			{
				asm_heap_push(pass, &pass_len, next[k]);
			}
			next_len = 0;
			continue;
		}
		i = asm_heap_pop(pass, &pass_len);
		if (resolved[i])
		{
			continue;
		}
		ev = asm_eval_expr(ctx, parsed[i].operand, false, 0, false);
		if (!ev.ok)
		{
			continue;
		}
		if (!ev.resolved)
		{
			if (ev.unresolved.len == 0)
			{
				continue;
			}
			head = asm_map_slot(ctx->a, &waiting, ev.unresolved);
			if (head == NULL)
			{
				return false;
			}
			waiters = (asm_waiter*)asm_room(ctx->a, waiters, &waiter_cap, waiter_len, sizeof(asm_waiter),
			                                _Alignof(asm_waiter));
			if (waiters == NULL)
			{
				return false;
			}
			waiters[waiter_len].equate = i;
			waiters[waiter_len].next = *head;
			waiter_len += 1;
			*head = (uint32_t)waiter_len;
			continue;
		}
		resolved[i] = true;
		asm_define_symbol(ctx, parsed[i].label, ev.value, true, lines[i].file, lines[i].line_num);
		head = asm_map_get(&waiting, parsed[i].label);
		if (head != NULL)
		{
			uint32_t w = *head;
			*head = 0;
			while (w != 0)
			{
				const asm_waiter* waiter = &waiters[w - 1];
				const size_t e = waiter->equate;
				w = waiter->next;
				if (e > i)
				{
					asm_heap_push(pass, &pass_len, e);
				}
				else
				{
					next[next_len++] = e;
				}
			}
		}
	}
}

/* Runs the assembly: the pre-pass, pass 1 and pass 2. Its result is left in ctx, for asm_layout to pack. */
static void asm_run(asm_ctx* ctx, dd_string source, dd_string filename)
{
	asm_stack stack;
	size_t n;
	asm_line* parsed;
	bool* resolved;
	asm_mode* line_modes;
	dd_string* line_exprs;
	size_t* deferred;
	size_t deferred_count = 0;
	asm_map seen = {NULL, NULL, 0, 0};
	size_t* pre;
	size_t pre_count = 0;

	memset(&stack, 0, sizeof stack);
	asm_expand(ctx, source, filename, &stack);
	if (ctx->error_count != 0 || ctx->a->failed)
	{
		return;
	}

	n = ctx->line_count;
	parsed = (asm_line*)dd_arena_array(ctx->a, n, sizeof(asm_line), _Alignof(asm_line));
	resolved = (bool*)dd_arena_array(ctx->a, n, sizeof(bool), _Alignof(bool));
	line_modes = (asm_mode*)dd_arena_array(ctx->a, n, sizeof(asm_mode), _Alignof(asm_mode));
	line_exprs = (dd_string*)dd_arena_array(ctx->a, n, sizeof(dd_string), _Alignof(dd_string));
	deferred = (size_t*)dd_arena_array(ctx->a, n, sizeof(size_t), _Alignof(size_t));
	if (ctx->a->failed)
	{
		return;
	}
	for (size_t i = 0; i < n; ++i)
	{
		parsed[i] = asm_parse_line(ctx->a, ctx->mnemonics, ctx->lines[i].trimmed, ctx->lines[i].label_col);
	}

	/* Pre-pass: resolve constant equates, so chained constants defined in any order are ready before pass 1 sizes
	   zero-page instructions. An equate name defined twice is left to pass 1 to report. */
	for (size_t i = 0; i < n; ++i)
	{
		const asm_line* p = &parsed[i];
		uint32_t* defs;
		if (p->directive != ASM_DIR_EQU || p->label.len == 0)
		{
			continue;
		}
		defs = asm_map_slot(ctx->a, &seen, p->label);
		if (defs == NULL)
		{
			return;
		}
		*defs = *defs == 0 ? 1u : 2u;
	}
	pre = (size_t*)dd_arena_array(ctx->a, n, sizeof(size_t), _Alignof(size_t));
	if (pre == NULL)
	{
		return;
	}
	for (size_t i = 0; i < n; ++i)
	{
		const asm_line* p = &parsed[i];
		const uint32_t* defs;
		if (p->directive != ASM_DIR_EQU || p->label.len == 0)
		{
			continue;
		}
		defs = asm_map_get(&seen, p->label);
		if (defs != NULL && *defs == 1)
		{
			pre[pre_count++] = i;
		}
	}
	if (!asm_settle(ctx, parsed, ctx->lines, resolved, pre, pre_count))
	{
		return;
	}

	/* Pass 1: label addresses, the remaining equates, and each instruction's frozen mode. */
	ctx->addr = 0xC000;
	ctx->origin = 0xC000;
	ctx->started = false;
	ctx->final = false;
	ctx->emitted = 0;
	for (size_t i = 0; i < n; ++i)
	{
		const asm_source_line* ln = &ctx->lines[i];
		const asm_line* p = &parsed[i];
		const int64_t line_addr = ctx->addr;

		if (p->parse_error.len != 0)
		{
			asm_record_error(ctx, ln->file, ln->line_num, p->parse_error);
			continue;
		}
		if (p->directive == ASM_DIR_EQU)
		{
			if (resolved[i])
			{
				continue;
			}
			if (p->label.len == 0)
			{
				asm_record_error(ctx, ln->file, ln->line_num, dd_string_cstr("EQU requires a symbol name"));
				continue;
			}
			{
				const asm_eval ev = asm_eval_expr(ctx, p->operand, true, line_addr, false);
				if (!ev.ok)
				{
					asm_record_error(ctx, ln->file, ln->line_num, ev.error);
					continue;
				}
				if (ev.resolved)
				{
					asm_define_symbol(ctx, p->label, ev.value, true, ln->file, ln->line_num);
					resolved[i] = true;
				}
				else
				{
					deferred[deferred_count++] = i;
				}
			}
			continue;
		}

		if (p->label.len != 0)
		{
			if (line_addr < 0 || line_addr > 0xFFFF)
			{
				asm_record_error(ctx, ln->file, ln->line_num, dd_string_cstr("label address out of range"));
			}
			else
			{
				asm_define_symbol(ctx, p->label, line_addr, false, ln->file, ln->line_num);
			}
		}

		if (p->directive != ASM_DIR_NONE)
		{
			asm_pass1_directive(ctx, ln, p, line_addr);
			continue;
		}

		if (p->mnemonic.len != 0)
		{
			const asm_mnemonic* ops = asm_find_mnemonic(ctx->mnemonics, p->mnemonic);
			const asm_classified cls = asm_classify(ctx, p->operand, ops, line_addr);
			if (!cls.found || ops->op[cls.mode] < 0)
			{
				asm_record_error(ctx, ln->file, ln->line_num,
				                 asm_cat3(ctx->a, p->mnemonic, dd_string_cstr(" has no matching addressing mode"),
				                          dd_string_make(NULL, 0)));
				continue;
			}
			line_modes[i] = cls.mode;
			line_exprs[i] = cls.expr;
			for (int32_t k = 0; k < asm_mode_size(cls.mode, p->mnemonic); ++k)
			{
				if (!asm_emit(ctx, 0, ln->file, ln->line_num))
				{
					break;
				}
			}
		}
	}

	/* Forward-referenced equates, once every label is known. */
	if (!asm_settle(ctx, parsed, ctx->lines, resolved, deferred, deferred_count))
	{
		return;
	}
	for (size_t k = 0; k < deferred_count; ++k)
	{
		const size_t idx = deferred[k];
		asm_eval ev;
		if (resolved[idx])
		{
			continue;
		}
		ev = asm_eval_expr(ctx, parsed[idx].operand, false, 0, true);
		asm_record_error(ctx, ctx->lines[idx].file, ctx->lines[idx].line_num,
		                 ev.ok ? dd_string_cstr("unresolved equate") : ev.error);
	}
	if (ctx->error_count != 0 || ctx->a->failed)
	{
		return;
	}

	/* Pass 2: the bytes, segments and source-line map, with the modes pass 1 froze. */
	ctx->addr = 0xC000;
	ctx->origin = 0xC000;
	ctx->started = false;
	ctx->final = true;
	ctx->emitted = 0;
	ctx->bytes.len = 0;
	ctx->segment_count = 0;
	ctx->location_count = 0;
	for (size_t i = 0; i < n; ++i)
	{
		const asm_source_line* ln = &ctx->lines[i];
		const asm_line* p = &parsed[i];
		const int64_t line_addr = ctx->addr;
		const size_t emitted_before = ctx->emitted;

		if (p->directive != ASM_DIR_NONE)
		{
			asm_pass2_directive(ctx, ln, p, line_addr);
		}
		else if (p->mnemonic.len != 0)
		{
			asm_pass2_instruction(ctx, ln, p, line_modes[i], line_exprs[i], line_addr);
		}

		{
			const size_t produced = ctx->emitted - emitted_before;
			if (produced > 0 && p->directive != ASM_DIR_ORG)
			{
				asm_location loc;
				loc.file = ln->file;
				loc.address = (uint16_t)line_addr;
				loc.length = (uint16_t)(produced < 0xFFFF ? produced : 0xFFFF);
				loc.line = ln->line_num;
				if (!asm_add_location(ctx, loc))
				{
					return;
				}
			}
		}
	}
	ctx->reported = true;
}

/* The result's layout: the output, its segments, symbols and source map, and its errors. Segments are views of the
   output, so each one is a range of the output's bytes. */
static void asm_layout(dd_packer* p, const void* draft)
{
	const asm_ctx* ctx = (const asm_ctx*)draft;
	const bool ok = ctx->reported && ctx->error_count == 0;
	const dd_ref root = dd_pack_space(p, sizeof(c64_assembly), _Alignof(c64_assembly));
	const dd_ref bytes = dd_pack_bytes(p, dd_view_u8_make(ctx->bytes.p, ctx->bytes.len));
	const dd_span segments = dd_pack_array(p, ctx->segment_count, sizeof(c64_assembled_segment),
	                                       _Alignof(c64_assembled_segment));
	const size_t symbol_count = ctx->reported ? ctx->symbol_count : 0;
	const dd_span symbols = dd_pack_array(p, symbol_count, sizeof(c64_assembler_symbol),
	                                      _Alignof(c64_assembler_symbol));
	const size_t location_count = ctx->reported ? ctx->location_count : 0;
	const dd_span locations = dd_pack_array(p, location_count, sizeof(c64_source_location),
	                                        _Alignof(c64_source_location));
	const dd_span errors = dd_pack_array(p, ctx->error_count, sizeof(c64_assembler_error),
	                                     _Alignof(c64_assembler_error));
	const dd_ref error_message = dd_pack_string(p, ctx->first_error);
	c64_assembled_segment* seg_records = (c64_assembled_segment*)dd_packer_records(p, segments);
	c64_assembler_symbol* symbol_records = (c64_assembler_symbol*)dd_packer_records(p, symbols);
	c64_source_location* location_records = (c64_source_location*)dd_packer_records(p, locations);
	c64_assembler_error* error_records = (c64_assembler_error*)dd_packer_records(p, errors);
	c64_assembly* out = (c64_assembly*)dd_packer_at(p, root);

	for (size_t i = 0; i < ctx->segment_count && seg_records != NULL; ++i)
	{
		const asm_segment* s = &ctx->segments[i];
		seg_records[i].bytes.off = bytes.off + (uint32_t)s->start;
		seg_records[i].bytes.len = (uint32_t)s->len;
		seg_records[i].origin = s->origin;
		seg_records[i].pad = 0;
	}
	for (size_t i = 0; i < symbol_count; ++i)
	{
		const asm_symbol* s = &ctx->symbols[i];
		const dd_ref name = dd_pack_string(p, s->name);
		const dd_ref file = dd_pack_string(p, s->file);
		if (symbol_records == NULL)
		{
			continue;
		}
		symbol_records[i].name = name;
		symbol_records[i].file = file;
		symbol_records[i].address = (uint16_t)(s->value & 0xFFFF);
		symbol_records[i].is_equate = s->is_equate ? 1 : 0;
		symbol_records[i].pad = 0;
		symbol_records[i].line = (int32_t)s->line;
	}
	for (size_t i = 0; i < location_count; ++i)
	{
		const asm_location* l = &ctx->locations[i];
		const dd_ref file = dd_pack_string(p, l->file);
		if (location_records == NULL)
		{
			continue;
		}
		location_records[i].file = file;
		location_records[i].address = l->address;
		location_records[i].length = l->length;
		location_records[i].line = (int32_t)l->line;
	}
	for (size_t i = 0; i < ctx->error_count; ++i)
	{
		const asm_error* e = &ctx->errors[i];
		const dd_ref file = dd_pack_string(p, e->file);
		const dd_ref message = dd_pack_string(p, e->message);
		if (error_records == NULL)
		{
			continue;
		}
		error_records[i].file = file;
		error_records[i].message = message;
		error_records[i].line = (int32_t)e->line;
	}
	if (out == NULL)
	{
		return;
	}
	out->bytes = bytes;
	out->segments = segments;
	out->symbols = symbols;
	out->source_map = locations;
	out->errors = errors;
	out->error_message = error_message;
	out->error_status = ok ? (uint32_t)DD_OK : (uint32_t)DD_MALFORMED;
	out->error_line = (int32_t)ctx->error_line;
	out->origin = ctx->reported ? ctx->origin : 0;
	out->ok = ok ? 1 : 0;
	out->pad = 0;
}

dd_status c64_assemble(dd_string source, const c64_assembler_options* options, dd_arena* scratch, dd_pack* pack,
                       const c64_assembly** out)
{
	const dd_arena_mark mark = dd_arena_save(scratch);
	asm_ctx ctx;
	dd_status status;
	const dd_block* block = NULL;
	const dd_string filename = options != NULL ? options->filename : asm_empty();

	memset(&ctx, 0, sizeof ctx);
	ctx.a = scratch;
	ctx.options = options;
	ctx.first_error = asm_empty();
	status = asm_build_mnemonics(ctx.a, &ctx.mnemonics);
	if (status == DD_OK)
	{
		asm_run(&ctx, source, filename);
	}
	if (status == DD_OK && ctx.a->failed)
	{
		status = DD_NO_MEMORY;
	}
	if (status == DD_OK)
	{
		status = dd_pack_make(asm_layout, &ctx, C64_ASSEMBLY_MAGIC, C64_ASSEMBLY_VERSION, pack, &block);
	}
	if (status == DD_OK)
	{
		*out = (const c64_assembly*)(const void*)block;
	}
	dd_arena_restore(scratch, mark);
	return status;
}

dd_view_u8 c64_assembly_bytes(const c64_assembly* assembly)
{
	return dd_block_bytes(&assembly->block, assembly->bytes);
}

c64_assembled_segment_list c64_assembly_segments(const c64_assembly* assembly)
{
	size_t count = 0;
	const void* records = dd_block_array(&assembly->block, assembly->segments, sizeof(c64_assembled_segment),
	                                     _Alignof(c64_assembled_segment), &count);
	c64_assembled_segment_list list;
	list.p = (const c64_assembled_segment*)records;
	list.len = count;
	return list;
}

c64_assembler_symbol_list c64_assembly_symbols(const c64_assembly* assembly)
{
	size_t count = 0;
	const void* records = dd_block_array(&assembly->block, assembly->symbols, sizeof(c64_assembler_symbol),
	                                     _Alignof(c64_assembler_symbol), &count);
	c64_assembler_symbol_list list;
	list.p = (const c64_assembler_symbol*)records;
	list.len = count;
	return list;
}

c64_source_location_list c64_assembly_source_map(const c64_assembly* assembly)
{
	size_t count = 0;
	const void* records = dd_block_array(&assembly->block, assembly->source_map, sizeof(c64_source_location),
	                                     _Alignof(c64_source_location), &count);
	c64_source_location_list list;
	list.p = (const c64_source_location*)records;
	list.len = count;
	return list;
}

c64_assembler_error_list c64_assembly_errors(const c64_assembly* assembly)
{
	size_t count = 0;
	const void* records = dd_block_array(&assembly->block, assembly->errors, sizeof(c64_assembler_error),
	                                     _Alignof(c64_assembler_error), &count);
	c64_assembler_error_list list;
	list.p = (const c64_assembler_error*)records;
	list.len = count;
	return list;
}

dd_error c64_assembly_error(const c64_assembly* assembly)
{
	dd_error e;
	memset(&e, 0, sizeof e);
	if (assembly->ok != 0)
	{
		return e;
	}
	(void)dd_fail(&e, DD_MALFORMED, dd_block_string(&assembly->block, assembly->error_message));
	return e;
}

/* The stub a BASIC SYS line needs at $0801: a tokenized "10 SYS origin", with its end marks, at the start of stub.
   Answers its length. */
static size_t asm_basic_stub(uint16_t origin, dd_slice_u8 stub)
{
	char digits[8];
	const int printed = snprintf(digits, sizeof digits, "%" PRIu16, origin);
	const size_t len = printed > 0 ? (size_t)printed : 0;
	const uint16_t next = (uint16_t)(0x0801 + 4 + 2 + len + 1);
	dd_writer w = dd_writer_make(stub);
	dd_write_u16le(&w, next);
	dd_write_u16le(&w, 10); /* line number 10 */
	dd_write_u8(&w, 0x9E);  /* SYS */
	dd_write_u8(&w, ' ');
	dd_write_bytes(&w, dd_view_of(digits, len));
	dd_write_u8(&w, 0x00); /* end of line */
	dd_write_u16le(&w, 0); /* end of program */
	C64_CHECK(!w.failed);
	return w.pos;
}

/* A .prg's shape: whether it carries the stub, the stub's bytes and the padding to origin it takes. */
typedef struct asm_prg_shape
{
	bool use_stub;
	uint8_t stub[16];
	size_t stub_len;
	size_t pad;
} asm_prg_shape;

static asm_prg_shape asm_prg_shape_of(uint16_t origin, bool basic_stub)
{
	asm_prg_shape shape;
	memset(&shape, 0, sizeof shape);
	if (basic_stub && origin >= 0x0810)
	{
		shape.stub_len = asm_basic_stub(origin, dd_slice_u8_make(shape.stub, sizeof shape.stub));
		shape.pad = (size_t)(origin - 0x0801);
		shape.use_stub = shape.stub_len <= shape.pad;
	}
	return shape;
}

size_t c64_prg_size(uint16_t origin, size_t length, bool basic_stub)
{
	const asm_prg_shape shape = asm_prg_shape_of(origin, basic_stub);
	return (shape.use_stub ? 2 + shape.pad : 2) + length;
}

dd_status c64_make_prg(uint16_t origin, dd_view_u8 bytes, bool basic_stub, dd_slice_u8 out, size_t* written)
{
	const asm_prg_shape shape = asm_prg_shape_of(origin, basic_stub);
	const size_t total = c64_prg_size(origin, bytes.len, basic_stub);

	*written = 0;
	if (out.len < total)
	{
		return DD_TOO_SMALL;
	}
	if (shape.use_stub)
	{
		out.p[0] = 0x01;
		out.p[1] = 0x08;
		memcpy(out.p + 2, shape.stub, shape.stub_len);
		memset(out.p + 2 + shape.stub_len, 0, shape.pad - shape.stub_len);
		if (bytes.len != 0)
		{
			memcpy(out.p + 2 + shape.pad, bytes.p, bytes.len);
		}
	}
	else
	{
		out.p[0] = (uint8_t)(origin & 0xFF);
		out.p[1] = (uint8_t)(origin >> 8);
		if (bytes.len != 0)
		{
			memcpy(out.p + 2, bytes.p, bytes.len);
		}
	}
	*written = total;
	return DD_OK;
}
