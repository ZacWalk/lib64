/* lib64 by Zac Walker
 *
 * Commodore BASIC V2 tokenizer (see lib64/basic.h).
 */

#include "lib64/basic.h"

#include "c64_base.h"

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum
{
	C64_BASIC_START = 0x0801,
	C64_BASIC_MAX_LINE_BYTES = 250,
	C64_BASIC_MAX_PROGRAM_BYTES = 38911,
	C64_BASIC_MAX_LINE_NUMBER = 63999,
	C64_BASIC_MAX_REPEAT = 80,
	C64_BASIC_MAX_CONTROL_TEXT = 64,
	C64_BASIC_TOKEN_DATA = 0x83,
	C64_BASIC_TOKEN_REM = 0x8F,
	C64_BASIC_TOKEN_PRINT = 0x99
};

/* BASIC V2 keywords, $80 upward in this order. Keywords are distinct, so the longest one that starts at a position is the
   one BASIC takes. */
/* clang-format off */
static const struct
{
	const char* text;
	size_t len;
} basic_keywords[] = {
	{"END", 3},      {"FOR", 3},     {"NEXT", 4},   {"DATA", 4},   {"INPUT#", 6}, {"INPUT", 5},   {"DIM", 3},
	{"READ", 4},     {"LET", 3},     {"GOTO", 4},   {"RUN", 3},    {"IF", 2},      {"RESTORE", 7}, {"GOSUB", 5},
	{"RETURN", 6},   {"REM", 3},     {"STOP", 4},   {"ON", 2},     {"WAIT", 4},    {"LOAD", 4},    {"SAVE", 4},
	{"VERIFY", 6},   {"DEF", 3},     {"POKE", 4},   {"PRINT#", 6}, {"PRINT", 5},   {"CONT", 4},    {"LIST", 4},
	{"CLR", 3},      {"CMD", 3},     {"SYS", 3},    {"OPEN", 4},   {"CLOSE", 5},   {"GET", 3},     {"NEW", 3},
	{"TAB(", 4},     {"TO", 2},      {"FN", 2},     {"SPC(", 4},   {"THEN", 4},    {"NOT", 3},     {"STEP", 4},
	{"+", 1},        {"-", 1},       {"*", 1},      {"/", 1},      {"^", 1},       {"AND", 3},     {"OR", 2},
	{">", 1},        {"=", 1},       {"<", 1},      {"SGN", 3},    {"INT", 3},     {"ABS", 3},     {"USR", 3},
	{"FRE", 3},      {"POS", 3},     {"SQR", 3},    {"RND", 3},    {"LOG", 3},     {"EXP", 3},     {"COS", 3},
	{"SIN", 3},      {"TAN", 3},     {"ATN", 3},    {"PEEK", 4},   {"LEN", 3},     {"STR$", 4},    {"VAL", 3},
	{"ASC", 3},      {"CHR$", 5},    {"LEFT$", 5},  {"RIGHT$", 6}, {"MID$", 4},    {"GO", 2},
};
/* clang-format on */

/* The codes a {NAME} inside a BASIC string stands for. */
/* clang-format off */
static const struct
{
	const char* name;
	uint8_t code;
} basic_control_names[] = {
	{"CLR", 147}, {"CLEAR", 147}, {"SHIFT CLR/HOME", 147}, {"HOME", 19}, {"CLR/HOME", 19},
	{"RVS ON", 18}, {"RVSON", 18}, {"RVS", 18}, {"REVERSE ON", 18},
	{"RVS OFF", 146}, {"RVSOFF", 146}, {"OFF", 146}, {"REVERSE OFF", 146},
	{"DOWN", 17}, {"UP", 145}, {"LEFT", 157}, {"RIGHT", 29},
	{"CRSR DOWN", 17}, {"CRSR UP", 145}, {"CRSR LEFT", 157}, {"CRSR RIGHT", 29},
	{"DEL", 20}, {"INST", 148}, {"INS", 148},
	{"BLK", 144}, {"BLACK", 144}, {"WHT", 5}, {"WHITE", 5}, {"RED", 28},
	{"CYN", 159}, {"CYAN", 159}, {"PUR", 156}, {"PURPLE", 156},
	{"GRN", 30}, {"GREEN", 30}, {"BLU", 31}, {"BLUE", 31}, {"YEL", 158}, {"YELLOW", 158},
	{"ORNG", 129}, {"ORANGE", 129}, {"BRN", 149}, {"BROWN", 149},
	{"LRED", 150}, {"LIGHT RED", 150}, {"PINK", 150},
	{"GRY1", 151}, {"DARK GREY", 151}, {"DARK GRAY", 151},
	{"GRY2", 152}, {"GREY", 152}, {"GRAY", 152},
	{"LGRN", 153}, {"LIGHT GREEN", 153}, {"LBLU", 154}, {"LIGHT BLUE", 154},
	{"GRY3", 155}, {"LIGHT GREY", 155}, {"LIGHT GRAY", 155},
	{"F1", 133}, {"F3", 134}, {"F5", 135}, {"F7", 136},
	{"F2", 137}, {"F4", 138}, {"F6", 139}, {"F8", 140},
	{"SPACE", 32}, {"SHIFT SPACE", 160}, {"PI", 255}, {"POUND", 92},
	{"LOWER", 14}, {"UPPER", 142},
};
/* clang-format on */

typedef struct basic_tokens
{
	uint8_t* p;
	size_t len;
	size_t cap;
} basic_tokens;

/* One source line with a body, or a bare line number, which removes its line. */
typedef struct basic_line
{
	uint32_t number;
	uint32_t offset; /* of its tokens in the token buffer */
	uint32_t length;
	bool erase;
} basic_line;

typedef struct basic_lines
{
	basic_line* p;
	size_t len;
	size_t cap;
} basic_lines;

static uint8_t upper_ascii(uint8_t c)
{
	return (uint8_t)(c >= 'a' && c <= 'z' ? c - 0x20 : c);
}

/* A decimal number of no more than INT32_MAX, with no sign and no blank around it. */
static bool parse_uint(dd_string s, int32_t* out)
{
	uint32_t v = 0;
	if (s.len == 0)
	{
		return false;
	}
	for (size_t i = 0; i < s.len; ++i)
	{
		const uint8_t c = s.p[i];
		if (c < '0' || c > '9')
		{
			return false;
		}
		if (v > (UINT32_MAX - (uint32_t)(c - '0')) / 10)
		{
			return false;
		}
		v = v * 10 + (uint32_t)(c - '0');
	}
	if (v > INT32_MAX)
	{
		return false;
	}
	*out = (int32_t)v;
	return true;
}

static bool tokens_put(dd_arena* a, basic_tokens* t, uint8_t byte)
{
	if (t->len == t->cap)
	{
		const size_t cap = t->cap != 0 ? t->cap * 2 : 256;
		uint8_t* grown = (uint8_t*)dd_arena_grow(a, t->p, t->cap, cap, 1);
		if (grown == NULL)
		{
			return false;
		}
		t->p = grown;
		t->cap = cap;
	}
	t->p[t->len++] = byte;
	return true;
}

static bool lines_add(dd_arena* a, basic_lines* l, basic_line line)
{
	if (l->len == l->cap)
	{
		const size_t cap = l->cap != 0 ? l->cap * 2 : 64;
		basic_line* grown = (basic_line*)dd_arena_grow(a, l->p, l->cap * sizeof(basic_line), cap * sizeof(basic_line),
		                                               _Alignof(basic_line));
		if (grown == NULL)
		{
			return false;
		}
		l->p = grown;
		l->cap = cap;
	}
	l->p[l->len++] = line;
	return true;
}

/* The PETSCII byte at *i, moving past what it took: UTF-8 for the pound, the arrows and pi, lower case as upper. */
static uint8_t basic_petscii(dd_string s, size_t* i)
{
	const uint8_t b0 = s.p[*i];
	if (b0 == 0xC2 && *i + 1 < s.len && s.p[*i + 1] == 0xA3)
	{
		*i += 2;
		return 0x5C; /* pound */
	}
	if (b0 == 0xE2 && *i + 2 < s.len && s.p[*i + 1] == 0x86)
	{
		const uint8_t b2 = s.p[*i + 2];
		if (b2 == 0x91)
		{
			*i += 3;
			return 0x5E; /* up arrow */
		}
		if (b2 == 0x90)
		{
			*i += 3;
			return 0x5F; /* left arrow */
		}
	}
	if (b0 == 0xCF && *i + 1 < s.len && s.p[*i + 1] == 0x80)
	{
		*i += 2;
		return 0xFF; /* pi */
	}
	++*i;
	return upper_ascii(b0);
}

/* The code of a control name, or -1 for a name that is not one. */
static int32_t lookup_control_name(dd_string name)
{
	for (size_t i = 0; i < sizeof basic_control_names / sizeof basic_control_names[0]; ++i)
	{
		const size_t len = strlen(basic_control_names[i].name);
		if (len == name.len && memcmp(basic_control_names[i].name, name.p, len) == 0)
		{
			return basic_control_names[i].code;
		}
	}
	return -1;
}

/* The body of {CLR}, {3 DOWN}, {DOWN*3} or {147}: the code it stands for and how many times it is repeated. */
static bool parse_control_code(dd_string body, uint8_t* code_out, int32_t* count_out)
{
	uint8_t text[C64_BASIC_MAX_CONTROL_TEXT];
	dd_string name;
	dd_string text_str;
	size_t n = 0;
	size_t blank = 0;
	size_t star = 0;
	bool prev_space = true;
	bool has_blank = false;
	bool has_star = false;
	int32_t count = 1;
	int32_t code = -1;

	/* Upper case, with runs of blanks as one space and none at either end. */
	for (size_t i = 0; i < body.len; ++i)
	{
		const uint8_t ch = body.p[i];
		if (ch == ' ' || ch == '\t')
		{
			if (prev_space)
			{
				continue;
			}
			if (n >= sizeof text)
			{
				return false;
			}
			text[n++] = ' ';
			prev_space = true;
		}
		else
		{
			if (n >= sizeof text)
			{
				return false;
			}
			text[n++] = upper_ascii(ch);
			prev_space = false;
		}
	}
	if (n > 0 && text[n - 1] == ' ')
	{
		--n;
	}
	if (n == 0)
	{
		return false;
	}

	text_str = dd_string_make(text, n);
	name = text_str;
	for (size_t i = 0; i < n && !has_blank; ++i)
	{
		if (text[i] == ' ')
		{
			blank = i;
			has_blank = true;
		}
	}
	if (has_blank)
	{
		int32_t leading = 0;
		if (parse_uint(c64_string_sub(text_str, 0, blank), &leading))
		{
			count = leading;
			name = c64_string_sub(text_str, blank + 1, n - blank - 1);
		}
	}

	for (size_t i = 0; i < n && !has_star; ++i)
	{
		if (text[i] == '*')
		{
			star = i;
			has_star = true;
		}
	}
	if (count == 1 && has_star)
	{
		size_t lhs_len = star;
		size_t rhs_start = star + 1;
		int32_t mult = 0;
		while (lhs_len > 0 && text[lhs_len - 1] == ' ')
		{
			--lhs_len;
		}
		while (rhs_start < n && text[rhs_start] == ' ')
		{
			++rhs_start;
		}
		if (lhs_len != 0 && parse_uint(c64_string_sub(text_str, rhs_start, n - rhs_start), &mult))
		{
			name = c64_string_sub(text_str, 0, lhs_len);
			count = mult;
		}
	}

	if (count < 1 || count > C64_BASIC_MAX_REPEAT)
	{
		return false;
	}
	if (!parse_uint(name, &code))
	{
		code = lookup_control_name(name);
	}
	if (code < 0 || code > 255)
	{
		return false;
	}
	*code_out = (uint8_t)code;
	*count_out = count;
	return true;
}

/* The keyword that starts at i in content, without regard to case. */
static bool keyword_at(dd_string content, size_t i, uint8_t* token, size_t* len)
{
	bool found = false;
	size_t best = 0;
	for (size_t k = 0; k < sizeof basic_keywords / sizeof basic_keywords[0]; ++k)
	{
		const size_t n = basic_keywords[k].len;
		bool same = i + n <= content.len;
		if (!same || n <= best)
		{
			continue;
		}
		for (size_t j = 0; same && j < n; ++j)
		{
			same = upper_ascii(content.p[i + j]) == (uint8_t)basic_keywords[k].text[j];
		}
		if (same)
		{
			found = true;
			best = n;
			*token = (uint8_t)(0x80 + k);
		}
	}
	*len = best;
	return found;
}

/* A line's tokens, appended to t. */
static bool tokenize_line(dd_arena* a, basic_tokens* t, dd_string content)
{
	bool in_string = false;
	bool in_rem = false;
	bool in_data = false;
	size_t i = 0;
	/* The first '}' at or after the last brace searched from, and whether one was searched for: a brace before next_close
	   has the same '}' after it, so a line of unclosed braces is scanned once, not once per brace. */
	size_t next_close = 0;
	bool searched = false;

	while (i < content.len)
	{
		const uint8_t ch = content.p[i];
		if (ch == '"')
		{
			in_string = !in_string;
			if (!tokens_put(a, t, ch))
			{
				return false;
			}
			++i;
			continue;
		}
		if (in_string && ch == '{')
		{
			uint8_t code = 0;
			int32_t count = 0;
			if (!searched || i >= next_close)
			{
				next_close = i + 1;
				while (next_close < content.len && content.p[next_close] != '}')
				{
					++next_close;
				}
				searched = true;
			}
			if (next_close < content.len &&
			    parse_control_code(c64_string_sub(content, i + 1, next_close - i - 1), &code, &count))
			{
				for (int32_t k = 0; k < count; ++k)
				{
					if (!tokens_put(a, t, code))
					{
						return false;
					}
				}
				i = next_close + 1;
				continue;
			}
		}
		if (in_string || in_rem)
		{
			if (!tokens_put(a, t, basic_petscii(content, &i)))
			{
				return false;
			}
			continue;
		}
		if (in_data)
		{
			if (ch == ':')
			{
				in_data = false;
				if (!tokens_put(a, t, ':'))
				{
					return false;
				}
				++i;
				continue;
			}
			if (!tokens_put(a, t, basic_petscii(content, &i)))
			{
				return false;
			}
			continue;
		}
		if (ch == '?')
		{
			if (!tokens_put(a, t, C64_BASIC_TOKEN_PRINT))
			{
				return false;
			}
			++i;
			continue;
		}
		{
			uint8_t token = 0;
			size_t len = 0;
			if (keyword_at(content, i, &token, &len))
			{
				if (!tokens_put(a, t, token))
				{
					return false;
				}
				i += len;
				if (token == C64_BASIC_TOKEN_REM)
				{
					in_rem = true;
				}
				else if (token == C64_BASIC_TOKEN_DATA)
				{
					in_data = true;
				}
				continue;
			}
		}
		if (!tokens_put(a, t, basic_petscii(content, &i)))
		{
			return false;
		}
	}
	return true;
}

static void set_error(c64_basic_result* out, int32_t line, dd_string message)
{
	out->ok = false;
	out->error_line = line;
	(void)dd_fail(&out->error, DD_MALFORMED, message);
}

/* Reads each source line: the tokens of its body, or an erase for a bare number. Answers false, with the error in out,
   for a source error; the scan stops at the first. */
static dd_status scan_source(dd_string source, dd_arena* a, basic_tokens* tokens, basic_lines* lines,
                             c64_basic_result* out, bool* failed)
{
	size_t pos = 0;
	int32_t src_line = 1;

	*failed = false;
	for (;;)
	{
		size_t end = pos;
		bool more;
		dd_string raw;
		size_t digits = 0;
		size_t body_start;

		while (end < source.len && source.p[end] != '\n')
		{
			++end;
		}
		more = end < source.len;
		raw = c64_string_sub(source, pos, end - pos);
		while (raw.len != 0 && (raw.p[raw.len - 1] == '\r' || raw.p[raw.len - 1] == ' ' || raw.p[raw.len - 1] == '\t'))
		{
			--raw.len;
		}
		while (raw.len != 0 && (raw.p[0] == ' ' || raw.p[0] == '\t'))
		{
			++raw.p;
			--raw.len;
		}

		if (raw.len != 0)
		{
			int32_t line_num = 0;
			basic_line line;

			while (digits < raw.len && raw.p[digits] >= '0' && raw.p[digits] <= '9')
			{
				++digits;
			}
			if (digits == 0)
			{
				set_error(out, src_line, dd_string_cstr("BASIC line must start with a line number"));
				*failed = true;
				return DD_OK;
			}
			if (!parse_uint(c64_string_sub(raw, 0, digits), &line_num) || line_num > C64_BASIC_MAX_LINE_NUMBER)
			{
				set_error(out, src_line, dd_string_cstr("BASIC line number out of range (0-63999)"));
				*failed = true;
				return DD_OK;
			}

			body_start = digits;
			while (body_start < raw.len && (raw.p[body_start] == ' ' || raw.p[body_start] == '\t'))
			{
				++body_start;
			}
			{
				const dd_string body = c64_string_sub(raw, body_start, raw.len - body_start);
				const size_t before = tokens->len;

				line.number = (uint32_t)line_num;
				line.offset = (uint32_t)before;
				line.length = 0;
				line.erase = body.len == 0;
				if (body.len != 0)
				{
					if (!tokenize_line(a, tokens, body))
					{
						return DD_NO_MEMORY;
					}
					if (tokens->len - before > C64_BASIC_MAX_LINE_BYTES)
					{
						char message[64];
						const int printed = snprintf(message, sizeof message, "BASIC line %" PRId32 " is too long",
						                             line_num);
						const size_t len = printed > 0 ? (size_t)printed : 0;
						set_error(out, src_line,
						          dd_string_make((const uint8_t*)message,
						                         len < sizeof message ? len : sizeof message - 1));
						*failed = true;
						return DD_OK;
					}
					line.length = (uint32_t)(tokens->len - before);
				}
				if (!lines_add(a, lines, line))
				{
					return DD_NO_MEMORY;
				}
			}
		}

		if (!more)
		{
			break;
		}
		pos = end + 1;
		++src_line;
	}
	return DD_OK;
}

/* The records in line-number order: a stable two-pass radix sort on the number, so the records of one number keep the
   order the source gave them and the last of them is the one that counts. */
static dd_status order_lines(dd_arena* a, const basic_lines* lines, uint32_t** sorted, uint32_t** spare)
{
	const size_t n = lines->len;
	uint32_t* src;
	uint32_t* dst;

	*sorted = NULL;
	*spare = NULL;
	if (n == 0)
	{
		return DD_OK;
	}
	src = (uint32_t*)dd_arena_array(a, n, sizeof(uint32_t), _Alignof(uint32_t));
	dst = (uint32_t*)dd_arena_array(a, n, sizeof(uint32_t), _Alignof(uint32_t));
	if (src == NULL || dst == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (size_t i = 0; i < n; ++i)
	{
		src[i] = (uint32_t)i;
	}

	for (uint32_t shift = 0; shift < 16; shift += 8)
	{
		size_t bucket[257];
		uint32_t* swap;
		memset(bucket, 0, sizeof bucket);
		for (size_t i = 0; i < n; ++i)
		{
			++bucket[((lines->p[src[i]].number >> shift) & 0xFF) + 1];
		}
		for (size_t k = 0; k < 256; ++k)
		{
			bucket[k + 1] += bucket[k];
		}
		for (size_t i = 0; i < n; ++i)
		{
			const size_t key = (lines->p[src[i]].number >> shift) & 0xFF;
			dst[bucket[key]++] = src[i];
		}
		swap = src;
		src = dst;
		dst = swap;
	}
	*sorted = src;
	*spare = dst;
	return DD_OK;
}

/* Tokenizes the whole program into out, and into prg when write is set; prg must then hold out->prg_size bytes. */
static dd_status tokenize_program(dd_string source, dd_arena* a, dd_slice_u8 prg, bool write, c64_basic_result* out)
{
	basic_tokens tokens;
	basic_lines lines;
	uint32_t* sorted = NULL;
	uint32_t* kept = NULL;
	size_t kept_count = 0;
	size_t prg_size;
	bool failed = false;
	dd_status status;

	memset(out, 0, sizeof *out);
	memset(&tokens, 0, sizeof tokens);
	memset(&lines, 0, sizeof lines);

	status = scan_source(source, a, &tokens, &lines, out, &failed);
	if (status != DD_OK || failed)
	{
		return status;
	}
	status = order_lines(a, &lines, &sorted, &kept);
	if (status != DD_OK)
	{
		return status;
	}

	/* Among each number's records the last one wins, and a bare number removes its line. */
	for (size_t i = 0; i < lines.len;)
	{
		const uint32_t number = lines.p[sorted[i]].number;
		size_t j = i;
		while (j + 1 < lines.len && lines.p[sorted[j + 1]].number == number)
		{
			++j;
		}
		if (!lines.p[sorted[j]].erase)
		{
			kept[kept_count++] = sorted[j];
		}
		i = j + 1;
	}

	if (kept_count == 0)
	{
		set_error(out, 1, dd_string_cstr("BASIC program has no lines"));
		return DD_OK;
	}

	prg_size = 4; /* the load address and the program's end */
	for (size_t k = 0; k < kept_count; ++k)
	{
		prg_size += 4 + (size_t)lines.p[kept[k]].length + 1;
	}
	if (prg_size - 2 > C64_BASIC_MAX_PROGRAM_BYTES)
	{
		set_error(out, 1, dd_string_cstr("BASIC program exceeds 38911 bytes"));
		return DD_OK;
	}

	out->ok = true;
	out->line_count = (uint32_t)kept_count;
	out->prg_size = prg_size;
	if (!write)
	{
		return DD_OK;
	}
	if (prg.len < prg_size)
	{
		return DD_TOO_SMALL;
	}

	{
		const dd_view_u8 token_bytes = dd_view_u8_make(tokens.p, tokens.len);
		dd_writer w = dd_writer_make(c64_slice_u8_sub(prg, 0, prg_size));
		uint16_t addr = C64_BASIC_START;
		dd_write_u16le(&w, C64_BASIC_START);
		for (size_t k = 0; k < kept_count; ++k)
		{
			const basic_line* line = &lines.p[kept[k]];
			const uint16_t next = (uint16_t)(addr + 4 + line->length + 1);
			dd_write_u16le(&w, next);
			dd_write_u16le(&w, (uint16_t)line->number);
			dd_write_bytes(&w, c64_view_u8_sub(token_bytes, line->offset, line->length));
			dd_write_u8(&w, 0);
			addr = next;
		}
		dd_write_u16le(&w, 0);
		C64_CHECK(!w.failed && w.pos == prg_size);
	}
	return DD_OK;
}

dd_status c64_tokenize_basic_size(dd_string source, dd_arena* scratch, c64_basic_result* out)
{
	const dd_arena_mark mark = dd_arena_save(scratch);
	const dd_status status = tokenize_program(source, scratch, dd_slice_u8_make(NULL, 0), false, out);
	dd_arena_restore(scratch, mark);
	return status;
}

dd_status c64_tokenize_basic(dd_string source, dd_arena* scratch, dd_slice_u8 prg, c64_basic_result* out)
{
	const dd_arena_mark mark = dd_arena_save(scratch);
	const dd_status status = tokenize_program(source, scratch, prg, true, out);
	dd_arena_restore(scratch, mark);
	return status;
}
