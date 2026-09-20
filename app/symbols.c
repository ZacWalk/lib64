/* lib64 by Zac Walker
 *
 * The symbols of the program loaded - an assembly's labels, equates, source map, segments and sources, or an external
 * symbol file's names - indexed for what the debugger and the agent ask: a name's address, an address's label, the
 * nearest label below an address, and the source line it came from. Each table is one arena, made again whole for each
 * load: a load builds the table not in force, and takes it only once it has succeeded. An assembly's own texts are
 * read where they lie in its packed block, which the table holds.
 */

#include "app.h"

#include "libdesktop/text/json.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	SYMBOLS_CHUNK = 64 * 1024,
	NAME_MAX_BYTES = 80 /* a name longer than this is no symbol a resolve finds */
};

dd_string app8_trim(dd_string s)
{
	size_t a = 0;
	size_t b = s.len;
	while (a < b && (s.p[a] == ' ' || s.p[a] == '\t' || s.p[a] == '\r' || s.p[a] == '\n'))
	{
		a += 1;
	}
	while (b > a && (s.p[b - 1] == ' ' || s.p[b - 1] == '\t' || s.p[b - 1] == '\r' || s.p[b - 1] == '\n'))
	{
		b -= 1;
	}
	return dd_string_make(s.p != NULL ? s.p + a : NULL, b - a);
}

bool app8_same_text(dd_string a, const char* b)
{
	return dd_string_eq(a, dd_string_cstr(b));
}

static uint8_t upper(uint8_t c)
{
	return c >= 'a' && c <= 'z' ? (uint8_t)(c - 'a' + 'A') : c;
}

static bool same_ignoring_case(dd_string a, const char* b)
{
	const dd_string s = dd_string_cstr(b);
	size_t i;
	if (a.len != s.len)
	{
		return false;
	}
	for (i = 0; i < a.len; ++i)
	{
		if (upper(a.p[i]) != upper(s.p[i]))
		{
			return false;
		}
	}
	return true;
}

/* text in upper case, copied into the arena. */
static dd_string upper_copy(dd_arena* arena, dd_string text)
{
	uint8_t* p;
	size_t i;
	if (text.len == 0)
	{
		return dd_string_make(NULL, 0);
	}
	p = (uint8_t*)dd_arena_alloc_uninit(arena, text.len + 1, 1);
	if (p == NULL)
	{
		return dd_string_make(NULL, 0);
	}
	for (i = 0; i < text.len; ++i)
	{
		p[i] = upper(text.p[i]);
	}
	p[text.len] = 0;
	return dd_string_make(p, text.len);
}

/* ---- The tables -------------------------------------------------------------------------------------------------- */

void app8_symbols_init(app8_symbols* s, const dd_allocator* alloc)
{
	memset(s, 0, sizeof *s);
	dd_arena_init_growable(&s->arena, alloc, (size_t)SYMBOLS_CHUNK);
}

static void release_block(app8_symbols* s)
{
	if (s->block != NULL)
	{
		dd_block_free(s->block, s->block_alloc);
	}
	s->block = NULL;
	s->block_alloc = NULL;
}

void app8_symbols_free(app8_symbols* s)
{
	release_block(s);
	dd_arena_free(&s->arena);
}

void app8_symbols_clear(app8_symbols* s)
{
	const dd_allocator* alloc = s->arena.alloc;
	app8_symbols_free(s);
	app8_symbols_init(s, alloc);
}

const app8_symbols* app8_syms(void)
{
	app8_state* a = app8();
	return &a->symbols[a->symbols_current];
}

app8_symbols* app8_symbols_next(void)
{
	app8_state* a = app8();
	app8_symbols* next = &a->symbols[a->symbols_current ^ 1u];
	app8_symbols_clear(next);
	return next;
}

void app8_symbols_commit(void)
{
	app8_state* a = app8();
	a->symbols_current ^= 1u;
	app8_symbols_clear(&a->symbols[a->symbols_current ^ 1u]);
}

/* ---- Sorting ----------------------------------------------------------------------------------------------------- */

typedef int sort_compare(const void* a, const void* b);

/* A stable merge sort, bottom up, through scratch as large as the items. */
static void sort_stable(void* items, size_t count, size_t size, sort_compare* compare, void* scratch)
{
	uint8_t* from = (uint8_t*)items;
	uint8_t* to = (uint8_t*)scratch;
	size_t width;
	bool in_scratch = false;
	for (width = 1; width < count; width *= 2)
	{
		size_t lo;
		for (lo = 0; lo < count; lo += 2 * width)
		{
			const size_t mid = lo + width < count ? lo + width : count;
			const size_t hi = lo + 2 * width < count ? lo + 2 * width : count;
			size_t i = lo;
			size_t j = mid;
			size_t k = lo;
			while (i < mid && j < hi)
			{
				if (compare(from + j * size, from + i * size) < 0)
				{
					memcpy(to + k * size, from + j * size, size);
					j += 1;
				}
				else
				{
					memcpy(to + k * size, from + i * size, size);
					i += 1;
				}
				k += 1;
			}
			if (i < mid)
			{
				memcpy(to + k * size, from + i * size, (mid - i) * size);
				k += mid - i;
			}
			if (j < hi)
			{
				memcpy(to + k * size, from + j * size, (hi - j) * size);
			}
		}
		{
			uint8_t* t = from;
			from = to;
			to = t;
			in_scratch = !in_scratch;
		}
	}
	if (in_scratch && count != 0)
	{
		memcpy(items, scratch, count * size);
	}
}

static int compare_label_address(const void* a, const void* b)
{
	const app8_label* x = (const app8_label*)a;
	const app8_label* y = (const app8_label*)b;
	return x->address < y->address ? -1 : (x->address > y->address ? 1 : 0);
}

static int compare_names(dd_string x, dd_string y)
{
	const size_t n = x.len < y.len ? x.len : y.len;
	const int c = n != 0 ? memcmp(x.p, y.p, n) : 0;
	if (c != 0)
	{
		return c;
	}
	return x.len < y.len ? -1 : (x.len > y.len ? 1 : 0);
}

static int compare_label_name(const void* a, const void* b)
{
	return compare_names(((const app8_label*)a)->name, ((const app8_label*)b)->name);
}

static int compare_location_address(const void* a, const void* b)
{
	const app8_location* x = (const app8_location*)a;
	const app8_location* y = (const app8_location*)b;
	return x->address < y->address ? -1 : (x->address > y->address ? 1 : 0);
}

/* ---- Indexing ---------------------------------------------------------------------------------------------------- */

static bool exact_has(const app8_label* labels, size_t count, uint16_t address)
{
	size_t i;
	for (i = 0; i < count; ++i)
	{
		if (labels[i].address == address)
		{
			return true;
		}
	}
	return false;
}

/* The labels by address and by name, and the first label at each address - equates where no label sits there, which
   helps with zero-page variables. Where a symbol file had no labels, every symbol stands for one in the nearest-label
   search. */
static dd_status build_index(app8_symbols* s, app8_location* map, size_t map_count)
{
	const size_t n = s->count;
	const size_t scratch_items = n > map_count ? n : map_count;
	app8_label* by_address = (app8_label*)dd_arena_array(&s->arena, n, sizeof(app8_label), _Alignof(app8_label));
	app8_label* exact = (app8_label*)dd_arena_array(&s->arena, n, sizeof(app8_label), _Alignof(app8_label));
	app8_label* by_name = (app8_label*)dd_arena_array(&s->arena, n, sizeof(app8_label), _Alignof(app8_label));
	void* scratch = dd_arena_array(&s->arena, scratch_items,
	                               sizeof(app8_location) > sizeof(app8_label) ? sizeof(app8_location)
	                                                                          : sizeof(app8_label),
	                               8);
	size_t labels = 0;
	size_t exacts = 0;
	size_t i;
	if (n != 0 && (by_address == NULL || exact == NULL || by_name == NULL || scratch == NULL))
	{
		return DD_NO_MEMORY;
	}
	if (map_count != 0 && scratch == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (i = 0; i < n; ++i)
	{
		by_name[i].name = s->all[i].name;
		by_name[i].address = s->all[i].address;
		by_name[i].reserved = 0;
		if (s->all[i].is_equate == 0)
		{
			by_address[labels] = by_name[i];
			labels += 1;
		}
	}
	if (labels == 0)
	{
		for (i = 0; i < n; ++i)
		{
			by_address[i] = by_name[i];
		}
		labels = n;
	}
	if (labels > 1)
	{
		sort_stable(by_address, labels, sizeof(app8_label), compare_label_address, scratch);
	}
	/* The first label at an address in the order they were defined, which the stable sort keeps first. */
	for (i = 0; i < n; ++i)
	{
		if (s->all[i].is_equate == 0 && !exact_has(exact, exacts, s->all[i].address))
		{
			exact[exacts] = by_name[i];
			exacts += 1;
		}
	}
	for (i = 0; i < n; ++i)
	{
		if (s->all[i].is_equate != 0 && !exact_has(exact, exacts, s->all[i].address))
		{
			exact[exacts] = by_name[i];
			exacts += 1;
		}
	}
	if (exacts > 1)
	{
		sort_stable(exact, exacts, sizeof(app8_label), compare_label_address, scratch);
	}
	if (n > 1)
	{
		sort_stable(by_name, n, sizeof(app8_label), compare_label_name, scratch);
	}
	if (map_count > 1)
	{
		sort_stable(map, map_count, sizeof(app8_location), compare_location_address, scratch);
	}
	s->by_address = by_address;
	s->by_address_count = labels;
	s->exact = exact;
	s->exact_count = exacts;
	s->by_name = by_name;
	s->name_count = n;
	s->map = map;
	s->map_count = map_count;
	return s->arena.failed ? DD_NO_MEMORY : DD_OK;
}

/* A source's text, copied, and where its lines start: lines split at line feeds, a carriage return before one left
   off, the text after the last line feed a line of its own. */
static bool add_source(app8_symbols* s, app8_source* out, dd_string name, dd_string text)
{
	uint32_t lines = 1;
	uint32_t* starts;
	uint32_t line = 1;
	size_t i;
	for (i = 0; i < text.len; ++i)
	{
		if (text.p[i] == '\n' && lines < UINT32_MAX)
		{
			lines += 1;
		}
	}
	out->name = dd_arena_string(&s->arena, name);
	out->text = dd_arena_string(&s->arena, text);
	starts = (uint32_t*)dd_arena_array(&s->arena, lines, sizeof(uint32_t), _Alignof(uint32_t));
	if (starts == NULL || (text.len != 0 && out->text.p == NULL) || text.len > (size_t)UINT32_MAX)
	{
		return false;
	}
	starts[0] = 0;
	for (i = 0; i < text.len && line < lines; ++i)
	{
		if (text.p[i] == '\n')
		{
			starts[line] = (uint32_t)(i + 1);
			line += 1;
		}
	}
	out->starts = starts;
	out->lines = lines;
	return true;
}

dd_string app8_source_line(const app8_source* source, uint32_t line)
{
	size_t start;
	size_t end;
	if (source == NULL || line == 0 || line > source->lines)
	{
		return dd_string_make(NULL, 0);
	}
	start = source->starts[line - 1];
	end = line < source->lines ? (size_t)source->starts[line] - 1 : source->text.len;
	if (end > start && source->text.p[end - 1] == '\r')
	{
		end -= 1;
	}
	return dd_string_make(source->text.p + start, end - start);
}

const app8_source* app8_source_named(const app8_symbols* s, dd_string name)
{
	size_t i;
	for (i = 0; i < s->source_count; ++i)
	{
		if (dd_string_eq(s->sources[i].name, name))
		{
			return &s->sources[i];
		}
	}
	return NULL;
}

dd_status app8_symbols_from_assembly(app8_symbols* s, const c64_assembly* assembly, dd_string main_name,
                                     dd_string main_text, const dd_string* included_names,
                                     const dd_string* included_texts, size_t included_count)
{
	const c64_assembler_symbol_list symbols = c64_assembly_symbols(assembly);
	const c64_source_location_list locations = c64_assembly_source_map(assembly);
	const c64_assembled_segment_list segments = c64_assembly_segments(assembly);
	app8_symbol* all = (app8_symbol*)dd_arena_array(&s->arena, symbols.len, sizeof(app8_symbol), _Alignof(app8_symbol));
	app8_location* map = (app8_location*)dd_arena_array(&s->arena, locations.len, sizeof(app8_location),
	                                                    _Alignof(app8_location));
	app8_segment* segs = (app8_segment*)dd_arena_array(&s->arena, segments.len, sizeof(app8_segment),
	                                                   _Alignof(app8_segment));
	app8_source* sources = (app8_source*)dd_arena_array(&s->arena, included_count + 1, sizeof(app8_source),
	                                                    _Alignof(app8_source));
	size_t i;
	if ((symbols.len != 0 && all == NULL) || (locations.len != 0 && map == NULL) ||
	    (segments.len != 0 && segs == NULL) || sources == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (i = 0; i < symbols.len; ++i)
	{
		const c64_assembler_symbol* sym = &symbols.p[i];
		all[i].name = dd_block_string(&assembly->block, sym->name);
		all[i].file = dd_block_string(&assembly->block, sym->file);
		all[i].line = sym->line;
		all[i].address = sym->address;
		all[i].is_equate = sym->is_equate;
		all[i].reserved = 0;
	}
	for (i = 0; i < locations.len; ++i)
	{
		map[i].file = dd_block_string(&assembly->block, locations.p[i].file);
		map[i].line = locations.p[i].line;
		map[i].address = locations.p[i].address;
		map[i].length = locations.p[i].length;
	}
	for (i = 0; i < segments.len; ++i)
	{
		segs[i].bytes = dd_block_bytes(&assembly->block, segments.p[i].bytes);
		segs[i].origin = segments.p[i].origin;
		segs[i].reserved = 0;
	}
	if (!add_source(s, &sources[0], main_name, main_text))
	{
		return DD_NO_MEMORY;
	}
	for (i = 0; i < included_count; ++i)
	{
		if (!add_source(s, &sources[i + 1], included_names[i], included_texts[i]))
		{
			return DD_NO_MEMORY;
		}
	}
	s->all = all;
	s->count = symbols.len;
	s->segments = segs;
	s->segment_count = segments.len;
	s->sources = sources;
	s->source_count = included_count + 1;
	return build_index(s, map, locations.len);
}

void app8_symbols_hold(app8_symbols* s, const c64_assembly* assembly, const dd_allocator* alloc)
{
	release_block(s);
	s->block = &assembly->block;
	s->block_alloc = alloc;
}

/* ---- External symbol files --------------------------------------------------------------------------------------- */

static bool parse_digits(dd_string tok, uint32_t base, int64_t* out)
{
	uint32_t value = 0;
	size_t i;
	if (tok.len == 0)
	{
		return false;
	}
	for (i = 0; i < tok.len; ++i)
	{
		const uint8_t c = tok.p[i];
		uint32_t digit;
		if (c >= '0' && c <= '9')
		{
			digit = (uint32_t)(c - '0');
		}
		else if (c >= 'a' && c <= 'f')
		{
			digit = (uint32_t)(c - 'a' + 10);
		}
		else if (c >= 'A' && c <= 'F')
		{
			digit = (uint32_t)(c - 'A' + 10);
		}
		else
		{
			return false;
		}
		if (digit >= base)
		{
			return false;
		}
		value = value * base + digit;
		if (value > 0xFFFFu)
		{
			return false;
		}
	}
	*out = (int64_t)value;
	return true;
}

bool app8_parse_number(dd_string text, int64_t* out)
{
	dd_string tok = app8_trim(text);
	if (tok.len == 0)
	{
		return false;
	}
	if (tok.p[0] == '$')
	{
		return parse_digits(dd_string_make(tok.p + 1, tok.len - 1), 16, out);
	}
	if (tok.len >= 2 && tok.p[0] == '0' && (tok.p[1] == 'x' || tok.p[1] == 'X'))
	{
		return parse_digits(dd_string_make(tok.p + 2, tok.len - 2), 16, out);
	}
	if (tok.p[0] == '%')
	{
		return parse_digits(dd_string_make(tok.p + 1, tok.len - 1), 2, out);
	}
	return parse_digits(tok, 10, out);
}

static bool parse_hex_word(dd_string s, uint16_t* address)
{
	int64_t v = 0;
	if (s.len >= 2 && (s.p[0] == 'C' || s.p[0] == 'c') && s.p[1] == ':')
	{
		s = dd_string_make(s.p + 2, s.len - 2);
	}
	if (s.len != 0 && s.p[0] == '$')
	{
		s = dd_string_make(s.p + 1, s.len - 1);
	}
	if (s.len >= 2 && s.p[0] == '0' && (s.p[1] == 'x' || s.p[1] == 'X'))
	{
		s = dd_string_make(s.p + 2, s.len - 2);
	}
	if (!parse_digits(s, 16, &v))
	{
		return false;
	}
	*address = (uint16_t)v;
	return true;
}

/* The symbols a file names, gathered as they are read: at most as many as the file has lines and members. */
typedef struct symbol_draft
{
	app8_symbol* items;
	size_t count;
	size_t cap;
} symbol_draft;

static void draft_add(app8_symbols* s, symbol_draft* d, dd_string name, uint16_t address, int32_t line, dd_string file)
{
	if (d->count >= d->cap || name.len == 0)
	{
		return;
	}
	d->items[d->count].name = upper_copy(&s->arena, name);
	d->items[d->count].file = file;
	d->items[d->count].line = line;
	d->items[d->count].address = address;
	d->items[d->count].is_equate = 0;
	d->items[d->count].reserved = 0;
	d->count += 1;
}

/* 64Ready's JSON: an object of names and their addresses, as numbers or as number text. */
static dd_status read_json_symbols(app8_symbols* s, symbol_draft* d, dd_string text, dd_string file)
{
	txt_json_reader reader;
	txt_json_token token;
	uint8_t key_text[NAME_MAX_BYTES];
	dd_string key = dd_string_make(NULL, 0);
	txt_json_reader_init(&reader, text);
	if (txt_json_read(&reader, &token, NULL) != DD_OK || token.kind != TXT_JSON_TOKEN_OBJECT)
	{
		return DD_MALFORMED;
	}
	for (;;)
	{
		if (txt_json_read(&reader, &token, NULL) != DD_OK)
		{
			return DD_MALFORMED;
		}
		if (token.kind == TXT_JSON_TOKEN_END_OBJECT && token.depth == 0)
		{
			return DD_OK;
		}
		if (token.kind == TXT_JSON_TOKEN_KEY && token.depth == 1)
		{
			size_t len = 0;
			key = dd_string_make(NULL, 0);
			if (txt_json_token_text(&token, dd_slice_u8_make(key_text, sizeof key_text), &len) == DD_OK)
			{
				key = dd_string_make(key_text, len);
			}
			continue;
		}
		if (token.depth != 1)
		{
			continue;
		}
		if (token.kind == TXT_JSON_TOKEN_NUMBER && token.number.is_uint64 && token.number.u64 <= 0xFFFFu)
		{
			draft_add(s, d, key, (uint16_t)token.number.u64, 0, file);
		}
		else if (token.kind == TXT_JSON_TOKEN_STRING)
		{
			uint8_t value_text[32];
			size_t len = 0;
			int64_t v = 0;
			if (txt_json_token_text(&token, dd_slice_u8_make(value_text, sizeof value_text), &len) == DD_OK &&
			    app8_parse_number(dd_string_make(value_text, len), &v))
			{
				draft_add(s, d, key, (uint16_t)v, 0, file);
			}
		}
	}
}

/* VICE's labels ("al C:0810 .start"), "0810 start", and "NAME = $0810" or "NAME = 2064" lines. */
static void read_line_symbols(app8_symbols* s, symbol_draft* d, dd_string text, dd_string file)
{
	size_t pos = 0;
	int32_t line_number = 0;
	while (pos <= text.len)
	{
		size_t end = pos;
		dd_string line;
		dd_string parts[3];
		size_t part_count = 0;
		size_t p = 0;
		uint16_t address = 0;
		dd_string sym = dd_string_make(NULL, 0);
		size_t eq;
		while (end < text.len && text.p[end] != '\n')
		{
			end += 1;
		}
		line = app8_trim(dd_string_make(text.p + pos, end - pos));
		line_number += 1;
		pos = end + 1;
		if (line.len == 0 || line.p[0] == ';' || line.p[0] == '#')
		{
			if (end >= text.len)
			{
				break;
			}
			continue;
		}
		for (eq = 0; eq < line.len && line.p[eq] != '='; ++eq)
		{
		}
		if (eq < line.len)
		{
			const dd_string lhs = app8_trim(dd_string_make(line.p, eq));
			dd_string rhs = app8_trim(dd_string_make(line.p + eq + 1, line.len - eq - 1));
			size_t sc;
			int64_t value = 0;
			for (sc = 0; sc < rhs.len && rhs.p[sc] != ';'; ++sc)
			{
			}
			rhs = app8_trim(dd_string_make(rhs.p, sc));
			if (lhs.len != 0 && app8_parse_number(rhs, &value))
			{
				draft_add(s, d, lhs, (uint16_t)value, line_number, file);
			}
		}
		else
		{
			while (p < line.len && part_count < 3)
			{
				size_t start;
				while (p < line.len && (line.p[p] == ' ' || line.p[p] == '\t'))
				{
					p += 1;
				}
				start = p;
				while (p < line.len && line.p[p] != ' ' && line.p[p] != '\t')
				{
					p += 1;
				}
				if (p > start)
				{
					parts[part_count] = dd_string_make(line.p + start, p - start);
					part_count += 1;
				}
			}
			if (part_count >= 3 && (same_ignoring_case(parts[0], "al") || same_ignoring_case(parts[0], "add_label")) &&
			    parse_hex_word(parts[1], &address))
			{
				sym = parts[2];
			}
			else if (part_count >= 2 && parse_hex_word(parts[0], &address))
			{
				sym = parts[1];
			}
			if (sym.len != 0 && sym.p[0] == '.')
			{
				sym = dd_string_make(sym.p + 1, sym.len - 1);
			}
			draft_add(s, d, sym, address, line_number, file);
		}
		if (end >= text.len)
		{
			break;
		}
	}
}

dd_status app8_symbols_from_file(app8_symbols* s, dd_string text, dd_string file_name)
{
	const dd_string trimmed = app8_trim(text);
	const dd_string file = dd_arena_string(&s->arena, file_name);
	symbol_draft d;
	size_t cap = 1;
	size_t i;
	dd_status status = DD_OK;
	for (i = 0; i < text.len; ++i)
	{
		if (text.p[i] == '\n' || text.p[i] == ',')
		{
			cap += 1;
		}
	}
	memset(&d, 0, sizeof d);
	d.cap = cap;
	d.items = (app8_symbol*)dd_arena_array(&s->arena, cap, sizeof(app8_symbol), _Alignof(app8_symbol));
	if (d.items == NULL)
	{
		return DD_NO_MEMORY;
	}
	if (trimmed.len != 0 && trimmed.p[0] == '{')
	{
		status = read_json_symbols(s, &d, text, file);
	}
	else
	{
		read_line_symbols(s, &d, text, file);
	}
	if (status != DD_OK)
	{
		return status;
	}
	s->all = d.items;
	s->count = d.count;
	return build_index(s, NULL, 0);
}

/* ---- Questions --------------------------------------------------------------------------------------------------- */

static bool name_address(const app8_symbols* s, dd_string name, uint16_t* out)
{
	uint8_t key[NAME_MAX_BYTES];
	size_t lo = 0;
	size_t hi = s->name_count;
	size_t i;
	if (name.len == 0 || name.len > sizeof key)
	{
		return false;
	}
	for (i = 0; i < name.len; ++i)
	{
		key[i] = upper(name.p[i]);
	}
	{
		const dd_string k = dd_string_make(key, name.len);
		/* The last of the names equal to k: the latest definition. */
		while (lo < hi)
		{
			const size_t mid = lo + (hi - lo) / 2;
			if (compare_names(s->by_name[mid].name, k) <= 0)
			{
				lo = mid + 1;
			}
			else
			{
				hi = mid;
			}
		}
		if (lo == 0 || compare_names(s->by_name[lo - 1].name, k) != 0)
		{
			return false;
		}
		*out = s->by_name[lo - 1].address;
		return true;
	}
}

bool app8_resolve(const app8_symbols* s, dd_string expr, uint16_t* out, char* error, size_t error_cap)
{
	const dd_string e = app8_trim(expr);
	int64_t total = 0;
	uint8_t sign = '+';
	size_t pos = 0;
	if (e.len == 0)
	{
		(void)snprintf(error, error_cap, "Address or symbol is empty.");
		return false;
	}
	while (pos <= e.len)
	{
		size_t next = e.len;
		size_t i;
		dd_string term;
		int64_t value = 0;
		for (i = pos; i < e.len; ++i)
		{
			if ((e.p[i] == '+' || e.p[i] == '-') && i > pos)
			{
				next = i;
				break;
			}
		}
		term = app8_trim(dd_string_make(e.p + pos, next - pos));
		if (term.len == 0)
		{
			(void)snprintf(error, error_cap, "Invalid address expression '%.*s'.", (int)e.len, (const char*)e.p);
			return false;
		}
		if (!app8_parse_number(term, &value))
		{
			uint16_t address = 0;
			if (!name_address(s, term, &address))
			{
				(void)snprintf(error, error_cap, "Unknown symbol '%.*s'.", (int)term.len, (const char*)term.p);
				return false;
			}
			value = (int64_t)address;
		}
		total = sign == '+' ? total + value : total - value;
		if (next >= e.len)
		{
			break;
		}
		sign = e.p[next];
		pos = next + 1;
	}
	if (total < 0 || total > 0xFFFF)
	{
		(void)snprintf(error, error_cap, "Address out of range ($0000-$FFFF): '%.*s'.", (int)e.len, (const char*)e.p);
		return false;
	}
	*out = (uint16_t)total;
	return true;
}

/* The first label whose address is above address, in a table sorted by address. */
static size_t upper_bound(const app8_label* labels, size_t count, uint16_t address)
{
	size_t lo = 0;
	size_t hi = count;
	while (lo < hi)
	{
		const size_t mid = lo + (hi - lo) / 2;
		if (labels[mid].address <= address)
		{
			lo = mid + 1;
		}
		else
		{
			hi = mid;
		}
	}
	return lo;
}

dd_string app8_exact_symbol(const app8_symbols* s, uint16_t address)
{
	const size_t at = upper_bound(s->exact, s->exact_count, address);
	if (at == 0 || s->exact[at - 1].address != address)
	{
		return dd_string_make(NULL, 0);
	}
	/* The first of those at the address: the table keeps one each. */
	return s->exact[at - 1].name;
}

dd_string app8_format_symbol(const app8_symbols* s, uint16_t address, uint16_t max_offset, app8_name* storage)
{
	size_t at;
	const app8_label* best;
	uint16_t diff;
	int n;
	if (s->by_address_count == 0)
	{
		return dd_string_make(NULL, 0);
	}
	at = upper_bound(s->by_address, s->by_address_count, address);
	if (at == 0)
	{
		return dd_string_make(NULL, 0);
	}
	best = &s->by_address[at - 1];
	diff = (uint16_t)(address - best->address);
	if (diff > max_offset)
	{
		return dd_string_make(NULL, 0);
	}
	if (diff == 0)
	{
		return best->name;
	}
	n = snprintf(storage->text, sizeof storage->text, "%.*s+$%X", (int)best->name.len, (const char*)best->name.p,
	             (uint32_t)diff);
	return dd_string_make((const uint8_t*)storage->text,
	                      n > 0 ? ((size_t)n < sizeof storage->text ? (size_t)n : sizeof storage->text - 1) : 0);
}

bool app8_locate(const app8_symbols* s, uint16_t address, app8_where* out)
{
	size_t lo = 0;
	size_t hi = s->map_count;
	const app8_location* loc;
	memset(out, 0, sizeof *out);
	if (s->map_count == 0)
	{
		return false;
	}
	while (lo < hi)
	{
		const size_t mid = lo + (hi - lo) / 2;
		if (s->map[mid].address <= address)
		{
			lo = mid + 1;
		}
		else
		{
			hi = mid;
		}
	}
	if (lo == 0)
	{
		return false;
	}
	loc = &s->map[lo - 1];
	if (address < loc->address || (uint32_t)address >= (uint32_t)loc->address + loc->length)
	{
		return false;
	}
	out->file = loc->file;
	out->line = loc->line;
	if (loc->line >= 1)
	{
		out->text = app8_trim(app8_source_line(app8_source_named(s, loc->file), (uint32_t)loc->line));
	}
	return true;
}

static bool is_hex(uint8_t c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

dd_string app8_operand_symbol(const app8_symbols* s, const char* text, app8_name* storage)
{
	const dd_string t = dd_string_cstr(text);
	size_t dollar = 0;
	size_t end;
	int64_t address = 0;
	dd_string exact;
	while (dollar < t.len && t.p[dollar] != '$')
	{
		dollar += 1;
	}
	/* An immediate literal (#$XX) is no address. */
	if (dollar >= t.len || (dollar > 0 && t.p[dollar - 1] == '#'))
	{
		return dd_string_make(NULL, 0);
	}
	end = dollar + 1;
	while (end < t.len && is_hex(t.p[end]))
	{
		end += 1;
	}
	if ((end - dollar - 1 != 2 && end - dollar - 1 != 4) ||
	    !parse_digits(dd_string_make(t.p + dollar + 1, end - dollar - 1), 16, &address))
	{
		return dd_string_make(NULL, 0);
	}
	exact = app8_exact_symbol(s, (uint16_t)address);
	if (exact.len != 0)
	{
		return exact;
	}
	if (end - dollar - 1 == 4)
	{
		return app8_format_symbol(s, (uint16_t)address, 0x40, storage);
	}
	return dd_string_make(NULL, 0);
}
