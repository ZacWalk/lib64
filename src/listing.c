/* lib64 by Zac Walker
 *
 * A Commodore 64 image listed as the C64 lists a directory (lib64/listing.h): a disk's or a tape's directory as lib64
 * reads it, a cartridge by its name, a P00 or a PRG as one program; with the name the image gives itself, and drawn with
 * the C64's character ROM.
 */

#include "lib64/listing.h"

#include "c64_base.h"
#include "tap.h"
#include "lib64/machine.h"
#include "lib64/video.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum
{
	/* A cartridge has no type byte of its own, so its row is given one no directory holds. */
	C64_CARTRIDGE_TYPE = 0x99,
	/* A row's longest text: a block count, a 32-byte cartridge name in quotes and a type, with room to spare. */
	C64_LISTING_LINE_MAX = 96,
	C64_CRT_HEADER_SIZE = 64,
	C64_P00_HEADER_SIZE = 26
};

_Static_assert(sizeof(c64_listing_row) == 28, "a listing row record is 28 bytes");
_Static_assert(sizeof(c64_listing) == 40, "a listing header is 40 bytes");

/* A PRG carries no name: its row shows sixteen shifted spaces, which draw as blanks. */
static const uint8_t listing_unnamed[16] = {0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0,
                                            0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0};

/* One file of a listing, before it is laid out as a row. Its names are views of bytes that outlive the layout. */
typedef struct listed_file
{
	uint8_t file_type;
	dd_view_u8 padded_name; /* every byte of the name's field, padding and all */
	dd_view_u8 name;        /* what autostart takes to start exactly this file */
	uint32_t blocks;
} listed_file;

typedef struct listing_draft
{
	c64_media_kind kind;
	uint8_t title[32];
	size_t title_len;
	listed_file* files;
	size_t capacity;
	size_t file_count;
	uint32_t columns;
} listing_draft;

/* The C64 screen code, which indexes the character ROM, for a PETSCII code. */
static uint8_t petscii_to_screen_code(uint8_t c)
{
	if (c < 0x40)
	{
		return c; /* 0x20-0x3F: punctuation and digits */
	}
	if (c < 0x60)
	{
		return (uint8_t)(c - 0x40); /* 0x40-0x5F: @ A-Z [ pound ] up-arrow left-arrow */
	}
	if (c < 0x80)
	{
		return (uint8_t)(c - 0x20); /* 0x60-0x7F: graphics */
	}
	if (c < 0xC0)
	{
		return (uint8_t)(c - 0x40); /* 0xA0-0xBF: graphics */
	}
	if (c < 0xFF)
	{
		return (uint8_t)(c - 0x80); /* 0xC0-0xFE: graphics */
	}
	return 0x5E; /* 0xFF */
}

/* The screen code a raw PETSCII or ASCII byte is drawn with. Control codes, space and shifted space all draw as a blank. */
static uint8_t to_glyph_code(uint8_t c)
{
	if (c <= 0x20 || c == 0xA0 || (c >= 0x80 && c < 0xA0))
	{
		return 0x20;
	}
	return petscii_to_screen_code(c);
}

/* A PETSCII byte in the plain-text form of a listing. Graphics and control codes have no ASCII equivalent, so they become
   blanks and stay aligned with the glyph cells. */
static uint8_t to_ascii(uint8_t c)
{
	if (c >= 0x20 && c <= 0x5A)
	{
		return c;
	}
	if (c >= 0xC1 && c <= 0xDA)
	{
		return (uint8_t)(c - 0x80); /* shifted A-Z */
	}
	return ' ';
}

/* Trims the spaces at both ends of text, moving what is left to its front; answers the length of what is left. */
static size_t trim_spaces(dd_slice_u8 text)
{
	size_t first = 0;
	size_t last = text.len;
	while (first < text.len && text.p[first] == ' ')
	{
		++first;
	}
	while (last > first && text.p[last - 1] == ' ')
	{
		--last;
	}
	if (first != 0 && last > first)
	{
		memmove(text.p, text.p + first, last - first);
	}
	return last - first;
}

/* A name an image's header holds, in the plain text of a listing, without the padding around it, written to the start
   of out, which holds at least field.len bytes; answers its length. */
static size_t header_text(dd_view_u8 field, dd_slice_u8 out)
{
	const dd_slice_u8 text = c64_slice_u8_sub(out, 0, field.len);
	for (size_t i = 0; i < field.len; ++i)
	{
		text.p[i] = to_ascii(field.p[i]);
	}
	return trim_spaces(text);
}

/* A cartridge's name, which its header holds as ASCII, so a lower-case letter is a letter. */
static size_t ascii_header_text(dd_view_u8 field, dd_slice_u8 out)
{
	const dd_slice_u8 text = c64_slice_u8_sub(out, 0, field.len);
	for (size_t i = 0; i < field.len; ++i)
	{
		text.p[i] = field.p[i] >= 0x20 && field.p[i] < 0x7F ? field.p[i] : ' ';
	}
	return trim_spaces(text);
}

/* A name as a drive compares it: up to the first $A0 padding byte or NUL. */
static dd_view_u8 stored_name(dd_view_u8 field)
{
	size_t n = 0;
	while (n < field.len && field.p[n] != 0xA0 && field.p[n] != 0)
	{
		++n;
	}
	return c64_view_u8_sub(field, 0, n);
}

/* A file's size in disk blocks: 254 bytes of each 256-byte sector hold data. */
static uint32_t blocks_for(size_t bytes)
{
	return (uint32_t)((bytes + 253) / 254);
}

static const char* type_name(uint8_t file_type)
{
	switch (file_type)
	{
	case 0x80: return "DEL";
	case 0x81: return "SEQ";
	case 0x82: return "PRG";
	case 0x83: return "USR";
	case 0x84: return "REL";
	case C64_CARTRIDGE_TYPE: return "CRT";
	default: return "";
	}
}

/* A row's text and screen codes, built side by side. */
typedef struct row_builder
{
	dd_slice_u8 text;
	dd_slice_u8 codes;
	size_t len;
} row_builder;

static void row_push(row_builder* b, uint8_t c)
{
	C64_CHECK(b->len < b->text.len && b->len < b->codes.len);
	b->text.p[b->len] = to_ascii(c);
	b->codes.p[b->len] = to_glyph_code(c);
	++b->len;
}

static void row_push_text(row_builder* b, const char* s)
{
	for (; *s != '\0'; ++s)
	{
		row_push(b, (uint8_t)*s);
	}
}

/* Lays one file out as the C64 lists a directory: the size in blocks, the name in quotes and the type, as text and as screen
   codes from the start of each, which hold C64_LISTING_LINE_MAX bytes. Answers the row's length, and whether autostart
   runs what the row names. */
static size_t build_row(const listed_file* f, c64_media_kind kind, dd_slice_u8 text, dd_slice_u8 codes, bool* runs)
{
	row_builder b;
	char digits[16];

	b.text = text;
	b.codes = codes;
	b.len = 0;

	(void)snprintf(digits, sizeof digits, "%" PRIu32, f->blocks);
	row_push_text(&b, digits);

	/* Always at least one space, even after a four-digit 1581 block count. */
	do
	{
		row_push(&b, ' ');
	} while (b.len < 4);

	row_push(&b, '"');
	for (size_t i = 0; i < f->padded_name.len; ++i)
	{
		row_push(&b, f->padded_name.p[i]);
	}
	row_push(&b, '"');

	/* Pad out to the file-type column. A cartridge's name is 32 bytes and already runs past it, so it gets a single
	   separator rather than butting up against the type. */
	if (b.len < 23)
	{
		while (b.len < 23)
		{
			row_push(&b, ' ');
		}
	}
	else
	{
		row_push(&b, ' ');
	}
	row_push_text(&b, kind == C64_MEDIA_TAP ? "TAP" : type_name(f->file_type));

	*runs = kind == C64_MEDIA_TAPE || f->file_type == C64_CARTRIDGE_TYPE || (f->file_type & 0x07) == 2;
	return b.len;
}

static void add_file(listing_draft* d, const listed_file* f)
{
	if (f->file_type == 0 || d->file_count >= d->capacity || d->file_count >= (size_t)C64_LISTING_MAX_ROWS)
	{
		return;
	}
	d->files[d->file_count++] = *f;
}

static dd_status draft_begin(listing_draft* d, c64_media_kind kind, dd_arena* a, size_t entries)
{
	const size_t cap = entries < (size_t)C64_LISTING_MAX_ROWS ? entries : (size_t)C64_LISTING_MAX_ROWS;

	memset(d, 0, sizeof *d);
	d->kind = kind;
	d->capacity = cap;
	if (cap == 0)
	{
		return DD_OK;
	}
	d->files = (listed_file*)dd_arena_array(a, cap, sizeof(listed_file), _Alignof(listed_file));
	return d->files != NULL ? DD_OK : DD_NO_MEMORY;
}

static void listing_layout(dd_packer* p, const void* draft)
{
	const listing_draft* d = (const listing_draft*)draft;
	uint8_t text[C64_LISTING_LINE_MAX];
	uint8_t codes[C64_LISTING_LINE_MAX];
	const dd_ref root = dd_pack_space(p, sizeof(c64_listing), _Alignof(c64_listing));
	const dd_ref title = dd_pack_string(p, dd_string_make(d->title, d->title_len));
	const dd_span rows = dd_pack_array(p, d->file_count, sizeof(c64_listing_row), _Alignof(c64_listing_row));
	c64_listing_row* records = (c64_listing_row*)dd_packer_records(p, rows);
	c64_listing* l;

	for (size_t i = 0; i < d->file_count; ++i)
	{
		const listed_file* f = &d->files[i];
		bool runs = false;
		const size_t n = build_row(f, d->kind, dd_slice_u8_make(text, sizeof text),
		                           dd_slice_u8_make(codes, sizeof codes), &runs);
		const dd_ref row_text = dd_pack_string(p, dd_string_make(text, n));
		const dd_ref row_codes = dd_pack_bytes(p, dd_view_u8_make(codes, n));
		const dd_ref row_name = dd_pack_bytes(p, f->name);
		if (records != NULL)
		{
			c64_listing_row* r = &records[i];
			r->text = row_text;
			r->screen_codes = row_codes;
			r->name = row_name;
			r->file_type = f->file_type;
			r->runs = runs ? 1 : 0;
		}
	}

	l = (c64_listing*)dd_packer_at(p, root);
	if (l != NULL)
	{
		l->title = title;
		l->rows = rows;
		l->columns = d->columns;
		l->kind = (uint32_t)d->kind;
	}
}

/* Measures each row's width, then packs the listing into the caller's pack. */
static dd_status listing_pack(listing_draft* d, dd_pack* pack, const c64_listing** out)
{
	uint8_t text[C64_LISTING_LINE_MAX];
	uint8_t codes[C64_LISTING_LINE_MAX];
	const dd_block* block = NULL;
	dd_status status;

	for (size_t i = 0; i < d->file_count; ++i)
	{
		bool runs = false;
		const size_t n = build_row(&d->files[i], d->kind, dd_slice_u8_make(text, sizeof text),
		                           dd_slice_u8_make(codes, sizeof codes), &runs);
		if (n > d->columns)
		{
			d->columns = (uint32_t)n;
		}
	}
	status = dd_pack_make(listing_layout, d, C64_LISTING_MAGIC, C64_LISTING_VERSION, pack, &block);
	if (status == DD_OK)
	{
		*out = (const c64_listing*)(const void*)block;
	}
	return status;
}

/* A piece of the arena for a packed result whose size a measuring pack found: a pack into it. False when the arena
   refuses. */
static bool pack_in_arena(dd_arena* a, size_t needed, dd_pack* out)
{
	uint8_t* room = (uint8_t*)dd_arena_alloc_uninit(a, needed, 8);
	if (room == NULL)
	{
		return false;
	}
	*out = dd_pack_into(dd_slice_u8_make(room, needed));
	return true;
}

/* A disk's directory, read into the arena as a packed result of its own, then laid out. */
static dd_status list_disk(dd_view_u8 file, dd_arena* a, c64_media_kind kind, dd_pack* pack, const c64_listing** out)
{
	const c64_disk_directory* dir = NULL;
	dd_pack measure = dd_pack_into(dd_slice_u8_make(NULL, 0));
	dd_pack place;
	listing_draft d;
	dd_status status = c64_read_disk_directory(file, &measure, &dir);

	if (status != DD_TOO_SMALL)
	{
		return status;
	}
	if (!pack_in_arena(a, measure.needed, &place))
	{
		return DD_NO_MEMORY;
	}
	status = c64_read_disk_directory(file, &place, &dir);
	if (status != DD_OK)
	{
		return status;
	}
	{
		const c64_disk_entry_list entries = c64_disk_directory_entries(dir);
		status = draft_begin(&d, kind, a, entries.len);
		for (size_t i = 0; status == DD_OK && i < entries.len; ++i)
		{
			const c64_disk_entry* e = &entries.p[i];
			listed_file f;
			f.file_type = e->type;
			f.padded_name = dd_view_u8_make(e->padded_name, sizeof e->padded_name);
			f.name = dd_block_bytes(&dir->block, e->name);
			f.blocks = e->blocks;
			add_file(&d, &f);
		}
	}
	if (status != DD_OK)
	{
		return status;
	}
	d.title_len = header_text(dd_view_u8_make(dir->padded_name, sizeof dir->padded_name),
	                          dd_slice_u8_make(d.title, sizeof d.title));
	return listing_pack(&d, pack, out);
}

static dd_status list_tape(dd_view_u8 file, dd_arena* a, c64_media_kind kind, dd_pack* pack, const c64_listing** out)
{
	const c64_tape_directory* dir = NULL;
	dd_pack measure = dd_pack_into(dd_slice_u8_make(NULL, 0));
	dd_pack place;
	listing_draft d;
	dd_status status = c64_read_tape_directory(file, &measure, &dir);

	if (status != DD_TOO_SMALL)
	{
		return status;
	}
	if (!pack_in_arena(a, measure.needed, &place))
	{
		return DD_NO_MEMORY;
	}
	status = c64_read_tape_directory(file, &place, &dir);
	if (status != DD_OK)
	{
		return status;
	}
	{
		const c64_tape_entry_list entries = c64_tape_directory_entries(dir);
		status = draft_begin(&d, kind, a, entries.len);
		for (size_t i = 0; status == DD_OK && i < entries.len; ++i)
		{
			/* The load address and the data the entry says it holds, in disk blocks. */
			const c64_tape_entry* e = &entries.p[i];
			const size_t bytes = e->end_address > e->start_address ? (size_t)(e->end_address - e->start_address) : 0;
			listed_file f;
			f.file_type = e->type;
			f.padded_name = dd_view_u8_make(e->padded_name, sizeof e->padded_name);
			f.name = dd_block_bytes(&dir->block, e->name);
			f.blocks = blocks_for(bytes + 2);
			add_file(&d, &f);
		}
	}
	if (status != DD_OK)
	{
		return status;
	}
	d.title_len = header_text(dd_view_u8_make(dir->padded_name, sizeof dir->padded_name),
	                          dd_slice_u8_make(d.title, sizeof d.title));
	return listing_pack(&d, pack, out);
}

/* A listing of one file: a cartridge, a P00 or a PRG. */
static dd_status list_one(const listed_file* f, dd_arena* a, c64_media_kind kind, dd_view_u8 title, bool ascii,
                          dd_pack* pack, const c64_listing** out)
{
	listing_draft d;
	const dd_status status = draft_begin(&d, kind, a, 1);

	if (status != DD_OK)
	{
		return status;
	}
	add_file(&d, f);
	if (title.len != 0)
	{
		const dd_slice_u8 room = dd_slice_u8_make(d.title, sizeof d.title);
		d.title_len = ascii ? ascii_header_text(title, room) : header_text(title, room);
	}
	return listing_pack(&d, pack, out);
}

dd_status c64_list_media(dd_view_u8 file, dd_arena* scratch, dd_pack* pack, const c64_listing** out)
{
	const c64_media_kind kind = c64_identify(file);
	const dd_arena_mark mark = dd_arena_save(scratch);
	dd_status status;

	if (file.len == 0)
	{
		status = DD_TRUNCATED;
	}
	else if (kind == C64_MEDIA_DISK)
	{
		status = list_disk(file, scratch, kind, pack, out);
	}
	else if (kind == C64_MEDIA_TAPE)
	{
		status = list_tape(file, scratch, kind, pack, out);
	}
	else if (kind == C64_MEDIA_CARTRIDGE && file.len < (size_t)C64_CRT_HEADER_SIZE)
	{
		/* Its signature says cartridge, but it is cut inside its header. */
		status = DD_TRUNCATED;
	}
	else if (kind == C64_MEDIA_CARTRIDGE)
	{
		/* A cartridge is one item however many ROM banks it holds, so it is listed once, by name. */
		const dd_view_u8 name = c64_view_u8_sub(file, 32, 32);
		listed_file f;
		f.file_type = C64_CARTRIDGE_TYPE;
		f.padded_name = name;
		f.name = stored_name(name);
		f.blocks = blocks_for(file.len - (size_t)C64_CRT_HEADER_SIZE);
		status = list_one(&f, scratch, kind, name, true, pack, out);
	}
	else if (kind == C64_MEDIA_PROGRAM)
	{
		dd_view_u8 prg;
		dd_view_u8 name;
		status = c64_read_program(file, &prg, &name);
		if (status == DD_OK)
		{
			listed_file f;
			f.file_type = 0x82;
			f.padded_name = name.len != 0 ? name : dd_view_u8_make(listing_unnamed, sizeof listing_unnamed);
			f.name = stored_name(name);
			f.blocks = blocks_for(prg.len);
			status = list_one(&f, scratch, kind, name, false, pack, out);
		}
	}
	else if (kind == C64_MEDIA_TAP)
	{
		status = c64_check_tap(file);
		if (status == DD_OK)
		{
			/* The file the KERNAL loads first, which loads the rest; a tape whose header is unreadable has no name. */
			c64_tap_file first;
			dd_view_u8 name = {NULL, 0};
			listed_file f;
			memset(&first, 0, sizeof first);
			if (c64_tap_first_file(file, &first))
			{
				name = dd_view_u8_make(first.name, sizeof first.name);
			}
			f.file_type = 0x82;
			f.padded_name = name.len != 0 ? name : dd_view_u8_make(listing_unnamed, sizeof listing_unnamed);
			f.name = dd_view_u8_make(NULL, 0);
			f.blocks = first.end > first.start ? blocks_for((size_t)(first.end - first.start) + 2) : 0;
			status = list_one(&f, scratch, kind, name, false, pack, out);
		}
	}
	else
	{
		status = DD_UNSUPPORTED;
	}
	dd_arena_restore(scratch, mark);
	return status;
}

c64_media_kind c64_listing_kind(const c64_listing* listing)
{
	switch (listing->kind)
	{
	case C64_MEDIA_DISK: return C64_MEDIA_DISK;
	case C64_MEDIA_TAPE: return C64_MEDIA_TAPE;
	case C64_MEDIA_CARTRIDGE: return C64_MEDIA_CARTRIDGE;
	case C64_MEDIA_PROGRAM: return C64_MEDIA_PROGRAM;
	case C64_MEDIA_SID: return C64_MEDIA_SID;
	case C64_MEDIA_TAP: return C64_MEDIA_TAP;
	default: return C64_MEDIA_UNKNOWN;
	}
}

dd_string c64_listing_title(const c64_listing* listing)
{
	return dd_block_string(&listing->block, listing->title);
}

c64_listing_row_list c64_listing_rows(const c64_listing* listing)
{
	size_t count = 0;
	const void* records = dd_block_array(&listing->block, listing->rows, sizeof(c64_listing_row),
	                                     _Alignof(c64_listing_row), &count);
	c64_listing_row_list list;
	list.p = (const c64_listing_row*)records;
	list.len = count;
	return list;
}

dd_string c64_listing_row_text(const c64_listing* listing, const c64_listing_row* row)
{
	return dd_block_string(&listing->block, row->text);
}

dd_view_u8 c64_listing_row_screen_codes(const c64_listing* listing, const c64_listing_row* row)
{
	return dd_block_bytes(&listing->block, row->screen_codes);
}

dd_view_u8 c64_listing_row_name(const c64_listing* listing, const c64_listing_row* row)
{
	return dd_block_bytes(&listing->block, row->name);
}

uint32_t c64_listing_width(const c64_listing* listing)
{
	return listing->columns * 8;
}

uint32_t c64_listing_height(const c64_listing* listing)
{
	return (uint32_t)c64_listing_rows(listing).len * 8;
}

dd_status c64_draw_listing(const c64_listing* listing, dd_view_u8 characters, uint32_t foreground, uint32_t background,
                           dd_image_slice out)
{
	const size_t width = c64_listing_width(listing);
	const size_t height = c64_listing_height(listing);
	const c64_listing_row_list rows = c64_listing_rows(listing);
	const uint32_t fg = foreground & 0xFFFFFF;
	const uint32_t bg = background & 0xFFFFFF;

	if (out.format != DD_PIXEL_BGRX8 || characters.len != (size_t)C64_CHARACTER_ROM_SIZE)
	{
		return DD_INVALID_ARGUMENT;
	}
	if (width == 0 || height == 0)
	{
		return DD_OK;
	}
	if (out.pixels == NULL || out.width < 0 || out.height < 0 || (size_t)out.width < width ||
	    (size_t)out.height < height)
	{
		return DD_TOO_SMALL;
	}
	if (out.stride < (ptrdiff_t)(width * 4) || (out.stride & 3) != 0 || ((uintptr_t)out.pixels & (uintptr_t)3) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}

	for (size_t li = 0; li < rows.len; ++li)
	{
		const dd_view_u8 codes = c64_listing_row_screen_codes(listing, &rows.p[li]);
		const size_t cells = codes.len < listing->columns ? codes.len : listing->columns;

		for (size_t row = 0; row < 8; ++row)
		{
			uint32_t* const dst = (uint32_t*)(void*)(out.pixels + (ptrdiff_t)(li * 8 + row) * out.stride);
			for (size_t x = 0; x < width; ++x)
			{
				dst[x] = bg;
			}

			for (size_t ci = 0; ci < cells; ++ci)
			{
				/* The upper-case and graphics set the C64 lists a directory in. */
				const uint8_t bits = c64_view_u8_at(characters, (size_t)(codes.p[ci] & 0x7F) * 8 + row);
				uint32_t* const cell = dst + ci * 8;
				if (bits == 0)
				{
					continue; /* most rows of a directory listing are blank */
				}
				for (size_t col = 0; col < 8; ++col)
				{
					if ((bits & (0x80u >> col)) != 0)
					{
						cell[col] = fg;
					}
				}
			}
		}
	}
	return DD_OK;
}
