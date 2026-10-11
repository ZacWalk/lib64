/* lib64 by Zac Walker
 *
 * The Commodore 64 listing (lib64/listing.h): D64, D71 and D81 directories, T64 tapes, CRT cartridges, P00 and PRG
 * programs listed as the C64 lists them, the name each gives itself, and a listing drawn in the C64's characters.
 */

#include "c64_test.h"

#include <stdio.h>
#include <string.h>

enum
{
	D64_SIZE = 174848, /* 35 tracks */
	D71_SIZE = 349696, /* 70 tracks */
	D81_SIZE = 819200, /* 80 tracks */
	/* Where the drives keep the first directory sector: track 18 sector 1 on a 1541 and a 1571, track 40 sector 3 on a
	   1581. */
	D64_DIRECTORY = 0x16600,
	D81_DIRECTORY = 0x61B00
};

/* A file built a field at a time, in memory from the test's allocator. */
typedef struct builder
{
	dd_test* t;
	uint8_t* p;
	size_t len;
	size_t cap;
} builder;

static void b_init(builder* b, dd_test* t)
{
	b->t = t;
	b->p = NULL;
	b->len = 0;
	b->cap = 0;
}

static void b_free(builder* b)
{
	dd_free(b->t->alloc, b->p, b->cap);
	b->p = NULL;
	b->len = 0;
	b->cap = 0;
}

static bool b_room(builder* b, size_t more)
{
	size_t cap = b->cap != 0 ? b->cap : 256;
	uint8_t* p;
	if (b->len + more <= b->cap)
	{
		return true;
	}
	while (cap < b->len + more)
	{
		cap *= 2;
	}
	p = (uint8_t*)dd_alloc(b->t->alloc, cap);
	if (!DD_EXPECT(b->t, p != NULL))
	{
		return false;
	}
	memset(p, 0, cap);
	if (b->len != 0)
	{
		memcpy(p, b->p, b->len);
	}
	dd_free(b->t->alloc, b->p, b->cap);
	b->p = p;
	b->cap = cap;
	return true;
}

static void b_bytes(builder* b, dd_view_u8 bytes)
{
	if (bytes.len != 0 && b_room(b, bytes.len))
	{
		memcpy(b->p + b->len, bytes.p, bytes.len);
		b->len += bytes.len;
	}
}

static void b_raw(builder* b, const char* s)
{
	b_bytes(b, c64_test_text(s));
}

static void b_u8(builder* b, uint32_t v)
{
	const uint8_t byte = (uint8_t)(v & 0xFF);
	b_bytes(b, dd_view_of(&byte, 1));
}

static void b_be16(builder* b, uint32_t v)
{
	b_u8(b, v >> 8);
	b_u8(b, v);
}

static void b_le16(builder* b, uint32_t v)
{
	b_u8(b, v);
	b_u8(b, v >> 8);
}

static void b_be32(builder* b, uint32_t v)
{
	b_be16(b, v >> 16);
	b_be16(b, v & 0xFFFF);
}

static void b_le32(builder* b, uint32_t v)
{
	b_le16(b, v & 0xFFFF);
	b_le16(b, v >> 16);
}

static void b_zeros(builder* b, size_t n)
{
	if (n != 0 && b_room(b, n))
	{
		memset(b->p + b->len, 0, n);
		b->len += n;
	}
}

static dd_view_u8 b_view(const builder* b)
{
	return dd_view_u8_make(b->p, b->len);
}

/* A directory entry in the slot'th place of the sector at sector: its type, its name padded with shifted spaces, and
   its size in blocks. */
static void put_entry(c64_test_bytes image, size_t sector, size_t slot, uint8_t type, const char* name, uint16_t blocks)
{
	const size_t at = sector + slot * 32;
	const size_t len = strlen(name);
	image.p[at + 2] = type;
	for (size_t i = 0; i < 16; ++i)
	{
		image.p[at + 5 + i] = i < len ? (uint8_t)name[i] : 0xA0;
	}
	image.p[at + 30] = (uint8_t)(blocks & 0xFF);
	image.p[at + 31] = (uint8_t)(blocks >> 8);
}

/* Points a directory sector at the next; track 0 ends the chain. */
static void link_sector(c64_test_bytes image, size_t sector, uint8_t track, uint8_t next_sector)
{
	image.p[sector] = track;
	image.p[sector + 1] = next_sector;
}

static dd_status list_into(dd_test* t, dd_view_u8 file, const c64_listing** out)
{
	dd_arena scratch;
	dd_pack pack = dd_pack_alloc(t->alloc);
	dd_status status;
	*out = NULL;
	dd_arena_init_growable(&scratch, t->alloc, 0);
	status = c64_list_media(file, &scratch, &pack, out);
	dd_arena_free(&scratch);
	return status;
}

/* The listing of a file the suite expects to list, from the test's allocator; null, with the test failed, otherwise. */
static const c64_listing* list(dd_test* t, dd_view_u8 file)
{
	const c64_listing* out = NULL;
	if (!DD_EXPECT_OK(t, list_into(t, file, &out)))
	{
		return NULL;
	}
	return out;
}

static void unlist(dd_test* t, const c64_listing* l)
{
	if (l != NULL)
	{
		dd_block_free(&l->block, t->alloc);
	}
}

/* How listing a file fails, or DD_OK, with nothing kept. */
static dd_status list_status(dd_test* t, dd_view_u8 file)
{
	const c64_listing* out = NULL;
	const dd_status status = list_into(t, file, &out);
	unlist(t, out);
	return status;
}

static size_t row_count(const c64_listing* l)
{
	return l != NULL ? c64_listing_rows(l).len : 0;
}

static const c64_listing_row* row_of(const c64_listing* l, size_t i)
{
	return &c64_listing_rows(l).p[i];
}

/* The rows a listing should read, as text. */
typedef struct row_texts
{
	const char* const* p;
	size_t len;
} row_texts;

/* Whether the listing's rows read expected, printing them when they do not. */
static bool texts_are(dd_test* t, const c64_listing* l, row_texts expected)
{
	bool same = l != NULL && row_count(l) == expected.len;
	for (size_t i = 0; i < expected.len && same; ++i)
	{
		same = c64_test_string_is(c64_listing_row_text(l, row_of(l, i)), expected.p[i]);
	}
	if (!same && l != NULL)
	{
		for (size_t i = 0; i < row_count(l); ++i)
		{
			char line[128];
			const dd_string text = c64_listing_row_text(l, row_of(l, i));
			(void)snprintf(line, sizeof line, "row: '%.*s'", (int)text.len, (const char*)text.p);
			dd_test_note(t, line);
		}
	}
	return same;
}

/* Lists file, checks its rows read expected, and frees the listing. */
static bool lists_as(dd_test* t, dd_view_u8 file, row_texts expected)
{
	const c64_listing* l = list(t, file);
	const bool same = texts_are(t, l, expected);
	unlist(t, l);
	return same;
}

typedef struct t64_entry
{
	uint8_t type;
	uint8_t type_1541;
	uint16_t start;
	uint16_t end;
	const char* name;
} t64_entry;

typedef struct t64_entries
{
	const t64_entry* p;
	size_t len;
} t64_entries;

/* A T64 whose description is description, with room for room entries and used of them used. */
static void make_t64(builder* t64, const char* description, uint16_t room, uint16_t used, t64_entries entries)
{
	b_raw(t64, description);
	b_zeros(t64, 32 - strlen(description));
	b_le16(t64, 0x0101);
	b_le16(t64, room);
	b_le16(t64, used);
	b_zeros(t64, 2);
	b_raw(t64, "TAPE");
	b_zeros(t64, 20);
	for (size_t i = 0; i < entries.len; ++i)
	{
		const t64_entry* e = &entries.p[i];
		b_u8(t64, e->type);
		b_u8(t64, e->type_1541);
		b_le16(t64, e->start);
		b_le16(t64, e->end);
		b_le16(t64, 0);
		b_le32(t64, 0);
		b_le32(t64, 0);
		b_raw(t64, e->name);
		for (size_t n = strlen(e->name); n < 16; ++n)
		{
			b_u8(t64, 0x20);
		}
	}
}

static void crt_header(builder* crt, const char* name)
{
	b_raw(crt, "C64 CARTRIDGE   ");
	b_be32(crt, 0x40);
	b_be16(crt, 0x0100);
	b_be16(crt, 0);
	b_u8(crt, 0);
	b_u8(crt, 1);
	b_zeros(crt, 6);
	b_raw(crt, name);
	b_zeros(crt, 32 - strlen(name));
}

static void test_d64_directory(dd_test* t)
{
	static const char* const rows[] = {"12  \"HELLO           \" PRG", "3   \"DATA            \" SEQ"};
	static const uint8_t codes[] = {0x31, 0x32, 0x20, 0x20, 0x22, 0x08, 0x05, 0x0C, 0x0C, 0x0F, 0x20, 0x20, 0x20,
	                                0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x22, 0x20, 0x10, 0x12, 0x07};
	c64_test_bytes image = c64_test_bytes_alloc(t, D64_SIZE);
	const c64_listing* l;
	if (image.p == NULL)
	{
		return;
	}
	link_sector(image, D64_DIRECTORY, 0, 0xFF);
	put_entry(image, D64_DIRECTORY, 0, 0x82, "HELLO", 12);
	put_entry(image, D64_DIRECTORY, 2, 0x81, "DATA", 3); /* slot 1 is empty, and skipped */
	l = list(t, c64_test_bytes_view(image));
	(void)dd_test_expect(t, texts_are(t, l, (row_texts){rows, 2}), "listing: a D64's directory as the C64 lists it",
	                     __FILE__, __LINE__);
	if (l != NULL)
	{
		(void)dd_test_expect(t,
		                     c64_listing_kind(l) == C64_MEDIA_DISK && l->columns == 26 && c64_listing_width(l) == 208 &&
		                         c64_listing_height(l) == 16,
		                     "listing: a disk's listing is eight pixels a character", __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     row_count(l) == 2 && dd_view_u8_eq(c64_listing_row_screen_codes(l, row_of(l, 0)),
		                                                        dd_view_of(codes, sizeof codes)),
		                     "listing: a row's screen codes are what the C64 draws", __FILE__, __LINE__);
		(void)dd_test_expect(t, row_count(l) == 2 && row_of(l, 0)->runs != 0 && row_of(l, 1)->runs == 0,
		                     "listing: a disk's program runs and its data file does not", __FILE__, __LINE__);
	}
	unlist(t, l);
	c64_test_bytes_free(t, &image);
}

static void test_row_names(dd_test* t)
{
	static const t64_entry shoot[] = {{1, 0x82, 0x0801, 0x0900, "SHOOT"}};
	static const uint8_t program_bytes[] = {0x01, 0x08, 0x60};
	c64_test_bytes image = c64_test_bytes_alloc(t, D64_SIZE);
	builder tape;
	const c64_listing* l;
	const c64_listing* tape_listing;
	const c64_listing* program;
	if (image.p == NULL)
	{
		return;
	}
	link_sector(image, D64_DIRECTORY, 0, 0xFF);
	put_entry(image, D64_DIRECTORY, 0, 0x82, "GAME", 40);
	put_entry(image, D64_DIRECTORY, 1, 0x80, "\x60\x60\x60", 0); /* directory art: graphics characters */
	/* A shifted space ends the name a drive compares, whatever follows it. */
	put_entry(image, D64_DIRECTORY, 2, 0x82, "TRICK\xA0,8,1", 2);
	l = list(t, c64_test_bytes_view(image));
	(void)dd_test_expect(t,
	                     row_count(l) == 3 &&
	                         dd_view_u8_eq(c64_listing_row_name(l, row_of(l, 0)), c64_test_text("GAME")) &&
	                         row_of(l, 0)->file_type == 0x82 &&
	                         dd_view_u8_eq(c64_listing_row_name(l, row_of(l, 1)), c64_test_text("\x60\x60\x60")) &&
	                         row_of(l, 1)->file_type == 0x80 &&
	                         dd_view_u8_eq(c64_listing_row_name(l, row_of(l, 2)), c64_test_text("TRICK")),
	                     "listing: each row gives the stored name and type a loader asks for", __FILE__, __LINE__);
	unlist(t, l);
	c64_test_bytes_free(t, &image);

	/* A tape pads with spaces, which are not part of the name; a PRG has no name at all. */
	b_init(&tape, t);
	make_t64(&tape, "C64S tape image file", 1, 1, (t64_entries){shoot, 1});
	tape_listing = list(t, b_view(&tape));
	(void)dd_test_expect(t,
	                     row_count(tape_listing) == 1 &&
	                         dd_view_u8_eq(c64_listing_row_name(tape_listing, row_of(tape_listing, 0)),
	                                       c64_test_text("SHOOT")),
	                     "listing: a tape's names are without their padding spaces", __FILE__, __LINE__);
	unlist(t, tape_listing);
	b_free(&tape);
	program = list(t, dd_view_u8_make(program_bytes, sizeof program_bytes));
	(void)dd_test_expect(t,
	                     row_count(program) == 1 && c64_listing_row_name(program, row_of(program, 0)).len == 0 &&
	                         row_of(program, 0)->file_type == 0x82,
	                     "listing: a PRG is one unnamed program", __FILE__, __LINE__);
	unlist(t, program);
}

static void test_file_types(dd_test* t)
{
	static const char* const rows[] = {"1   \"A               \" DEL", "1   \"B               \" SEQ",
	                                   "1   \"C               \" PRG", "1   \"D               \" USR",
	                                   "1   \"E               \" REL", "1   \"F               \" ",
	                                   "1   \"G               \" "};
	c64_test_bytes image = c64_test_bytes_alloc(t, D64_SIZE);
	const c64_listing* l;
	if (image.p == NULL)
	{
		return;
	}
	put_entry(image, D64_DIRECTORY, 0, 0x80, "A", 1);
	put_entry(image, D64_DIRECTORY, 1, 0x81, "B", 1);
	put_entry(image, D64_DIRECTORY, 2, 0x82, "C", 1);
	put_entry(image, D64_DIRECTORY, 3, 0x83, "D", 1);
	put_entry(image, D64_DIRECTORY, 4, 0x84, "E", 1);
	put_entry(image, D64_DIRECTORY, 5, 0xC2, "F", 1); /* a locked PRG, which has no name here */
	put_entry(image, D64_DIRECTORY, 6, 0x98, "G", 1); /* a damaged type, which nothing runs */
	l = list(t, c64_test_bytes_view(image));
	(void)dd_test_expect(t, texts_are(t, l, (row_texts){rows, 7}) && l->columns == 26,
	                     "listing: each file type as the C64 names it", __FILE__, __LINE__);
	(void)dd_test_expect(t, row_count(l) == 7 && row_of(l, 5)->runs != 0 && row_of(l, 6)->runs == 0,
	                     "listing: a locked program still runs, a damaged type does not", __FILE__, __LINE__);
	unlist(t, l);
	c64_test_bytes_free(t, &image);
}

static void test_damaged_chains(dd_test* t)
{
	static const char* const looped_rows[] = {"1   \"FIRST           \" PRG", "2   \"SECOND          \" PRG"};
	static const char* const kept[] = {"1   \"KEPT            \" PRG"};
	static const char* const first[] = {"1   \"FIRST           \" PRG"};
	static const size_t sizes[] = {D64_SIZE, 196608};
	c64_test_bytes looped = c64_test_bytes_alloc(t, D64_SIZE);
	c64_test_bytes stray = c64_test_bytes_alloc(t, D64_SIZE);
	c64_test_bytes misled = c64_test_bytes_alloc(t, D64_SIZE);
	if (looped.p != NULL && stray.p != NULL && misled.p != NULL)
	{
		/* (18,1) leads to (18,4), which leads back: each sector is read once. */
		link_sector(looped, D64_DIRECTORY, 18, 4);
		link_sector(looped, 0x16900, 18, 1);
		put_entry(looped, D64_DIRECTORY, 0, 0x82, "FIRST", 1);
		put_entry(looped, 0x16900, 0, 0x82, "SECOND", 2);
		(void)dd_test_expect(t, lists_as(t, c64_test_bytes_view(looped), (row_texts){looped_rows, 2}),
		                     "listing: a directory chain that loops is read once", __FILE__, __LINE__);

		/* Track 40 sector 0 lies past a 35-track disk's end, but within a 40-track one. */
		for (size_t i = 0; i < 2; ++i)
		{
			c64_test_bytes image = c64_test_bytes_alloc(t, sizes[i]);
			if (image.p != NULL)
			{
				const c64_listing* l;
				link_sector(image, D64_DIRECTORY, 40, 0);
				put_entry(image, D64_DIRECTORY, 0, 0x82, "NEAR", 1);
				if (sizes[i] > D64_SIZE)
				{
					put_entry(image, 0x2EF00, 0, 0x82, "FAR", 2);
				}
				l = list(t, c64_test_bytes_view(image));
				(void)dd_test_expect(t, row_count(l) == (sizes[i] > D64_SIZE ? 2u : 1u),
				                     sizes[i] > D64_SIZE
				                         ? "listing: a 40-track disk's chain reaches track 40"
				                         : "listing: a 35-track disk's chain ends where it leaves the disk",
				                     __FILE__, __LINE__);
				unlist(t, l);
			}
			c64_test_bytes_free(t, &image);
		}

		/* A link to a sector its track does not have ends the chain there, as a drive's read would fail. */
		link_sector(stray, D64_DIRECTORY, 18, 19); /* track 18 has sectors 0-18 */
		put_entry(stray, D64_DIRECTORY, 0, 0x82, "KEPT", 1);
		put_entry(stray, D64_DIRECTORY + 256 * 18, 0, 0x82, "NOT READ", 1);
		(void)dd_test_expect(t, lists_as(t, c64_test_bytes_view(stray), (row_texts){kept, 1}),
		                     "listing: a chain that strays off its track ends there", __FILE__, __LINE__);

		/* The header's link is not followed: a drive starts the directory at track 18 sector 1. */
		link_sector(misled, D64_DIRECTORY - 256, 18, 2);
		put_entry(misled, D64_DIRECTORY, 0, 0x82, "FIRST", 1);
		put_entry(misled, D64_DIRECTORY + 256, 0, 0x82, "ELSEWHERE", 1);
		(void)dd_test_expect(t, lists_as(t, c64_test_bytes_view(misled), (row_texts){first, 1}),
		                     "listing: a disk's directory starts at track 18 sector 1, wherever its header points",
		                     __FILE__, __LINE__);
	}
	c64_test_bytes_free(t, &looped);
	c64_test_bytes_free(t, &stray);
	c64_test_bytes_free(t, &misled);
}

static void test_d71_d81_and_error_bytes(dd_test* t)
{
	static const char* const sides[] = {"1   \"SIDE ONE        \" PRG", "2   \"SIDE TWO        \" PRG"};
	static const char* const big[] = {"3000 \"BIG FILE        \" PRG"};
	static const char* const errors[] = {"5   \"ERRORS          \" PRG"};
	static const size_t sizes[] = {175531, 196608, 197376, 351062};
	c64_test_bytes d71 = c64_test_bytes_alloc(t, D71_SIZE);
	c64_test_bytes d81 = c64_test_bytes_alloc(t, D81_SIZE);
	bool all = true;
	if (d71.p != NULL && d81.p != NULL)
	{
		const c64_listing* l;
		/* A 1571's second side starts at track 36 and mirrors the first side's zones: track 53 sector 0, where it
		   keeps its second BAM, is 0x41000 into the image. */
		link_sector(d71, D64_DIRECTORY, 53, 0);
		put_entry(d71, D64_DIRECTORY, 0, 0x82, "SIDE ONE", 1);
		put_entry(d71, 0x41000, 0, 0x82, "SIDE TWO", 2);
		(void)dd_test_expect(t, lists_as(t, c64_test_bytes_view(d71), (row_texts){sides, 2}),
		                     "listing: a D71's directory runs on to its second side", __FILE__, __LINE__);

		/* A 1581 keeps its directory on track 40, and its block counts can run to four digits. */
		put_entry(d81, D81_DIRECTORY, 0, 0x82, "BIG FILE", 3000);
		l = list(t, c64_test_bytes_view(d81));
		(void)dd_test_expect(t, texts_are(t, l, (row_texts){big, 1}) && l->columns == 27,
		                     "listing: a D81's directory, on track 40", __FILE__, __LINE__);
		unlist(t, l);
	}
	/* The sizes with a byte of error information for each sector are disks too. */
	for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i)
	{
		c64_test_bytes image = c64_test_bytes_alloc(t, sizes[i]);
		if (image.p != NULL)
		{
			put_entry(image, D64_DIRECTORY, 0, 0x82, "ERRORS", 5);
			all = lists_as(t, c64_test_bytes_view(image), (row_texts){errors, 1}) && all;
		}
		c64_test_bytes_free(t, &image);
	}
	(void)dd_test_expect(t, all, "listing: disks with error bytes and 40 tracks list too", __FILE__, __LINE__);
	c64_test_bytes_free(t, &d71);
	c64_test_bytes_free(t, &d81);
}

/* Seventy sectors of a 1581's tracks 40 and 41 chained in order: 560 entries. */
static void test_row_limit(dd_test* t)
{
	c64_test_bytes d81 = c64_test_bytes_alloc(t, D81_SIZE);
	const c64_listing* l;
	if (d81.p == NULL)
	{
		return;
	}
	for (size_t s = 0; s < 70; ++s)
	{
		const size_t sector = D81_DIRECTORY + s * 256;
		const size_t next = s + 4; /* the sector after this one, counted from track 40 sector 0 */
		if (s + 1 < 70)
		{
			link_sector(d81, sector, (uint8_t)(40 + next / 40), (uint8_t)(next % 40));
		}
		for (size_t slot = 0; slot < 8; ++slot)
		{
			put_entry(d81, sector, slot, 0x82, "ENTRY", 1);
		}
	}
	l = list(t, c64_test_bytes_view(d81));
	(void)dd_test_expect(t, row_count(l) == C64_LISTING_MAX_ROWS,
	                     "listing: at most 512 rows, however long the directory", __FILE__, __LINE__);
	unlist(t, l);
	c64_test_bytes_free(t, &d81);
}

static const t64_entry tape_entries[] = {
	{1, 0x82, 0x0801, 0x0801 + 1000, "GAME"},
	{0, 0x82, 0x0801, 0x0900, "FREE"},      /* a free entry, skipped */
	{1, 0x00, 0xC000, 0xC000 + 10, "TOOL"}, /* no 1541 type: a PRG */
	{1, 0x81, 0x1000, 0x0800, "NOTES"},     /* ends before it starts: no data */
};

static const char* const tape_rows[] = {"4   \"GAME            \" PRG", "1   \"TOOL            \" PRG",
                                        "1   \"NOTES           \" SEQ"};

static bool tape_lists_as(dd_test* t, const char* description, uint16_t room, uint16_t used, row_texts expected)
{
	builder tape;
	bool same;
	b_init(&tape, t);
	make_t64(&tape, description, room, used, (t64_entries){tape_entries, sizeof tape_entries / sizeof tape_entries[0]});
	same = lists_as(t, b_view(&tape), expected);
	b_free(&tape);
	return same;
}

static void test_tapes(dd_test* t)
{
	static const char* const descriptions[] = {"C64S tape image file", "C64 tape image file", "C64S tape file"};
	static const char* const program[] = {"1   \"                \" PRG"};
	builder tape;
	const c64_listing* l;
	bool every = true;
	/* The descriptions writers use differ, but all say "tape". */
	for (size_t i = 0; i < sizeof descriptions / sizeof descriptions[0]; ++i)
	{
		every = tape_lists_as(t, descriptions[i], 30, 4, (row_texts){tape_rows, 3}) && every;
	}
	(void)dd_test_expect(t, every, "listing: a T64's directory, whichever description its writer gave it", __FILE__,
	                     __LINE__);

	b_init(&tape, t);
	make_t64(&tape, "C64S tape image file", 30, 4,
	         (t64_entries){tape_entries, sizeof tape_entries / sizeof tape_entries[0]});
	l = list(t, b_view(&tape));
	(void)dd_test_expect(t,
	                     l != NULL && c64_listing_kind(l) == C64_MEDIA_TAPE && row_count(l) == 3 &&
	                         row_of(l, 0)->runs != 0 && row_of(l, 1)->runs != 0 && row_of(l, 2)->runs != 0,
	                     "listing: every file on a tape runs", __FILE__, __LINE__);
	unlist(t, l);
	b_free(&tape);

	/* The entries used, but no more than there is room for; a room of 0 sets no limit. */
	(void)dd_test_expect(t, tape_lists_as(t, "C64S tape image file", 2, 4, (row_texts){tape_rows, 1}),
	                     "listing: a tape lists no more entries than it has room for", __FILE__, __LINE__);
	(void)dd_test_expect(t, tape_lists_as(t, "C64S tape image file", 0, 4, (row_texts){tape_rows, 3}),
	                     "listing: a tape with no room set lists every entry used", __FILE__, __LINE__);
	/* Some archives leave the count used at 0, so the first entry is listed, as it is run. */
	(void)dd_test_expect(t, tape_lists_as(t, "C64S tape image file", 30, 0, (row_texts){tape_rows, 1}),
	                     "listing: a tape that says it uses none lists its first entry", __FILE__, __LINE__);
	/* Entries claimed past the end of the file are not read. */
	(void)dd_test_expect(t, tape_lists_as(t, "C64S tape image file", 30, 10, (row_texts){tape_rows, 3}),
	                     "listing: entries claimed past a tape's end are not read", __FILE__, __LINE__);
	/* "C64" without "tape" is no tape, so it is taken for a program. */
	(void)dd_test_expect(t, tape_lists_as(t, "C64 cassette image", 30, 4, (row_texts){program, 1}),
	                     "listing: a C64 file that is no tape is a program", __FILE__, __LINE__);
}

static void test_cartridges(dd_test* t)
{
	static const char* const rows[] = {"33  \"SUPER GAME                      \" CRT"};
	builder crt;
	const c64_listing* l;
	b_init(&crt, t);
	crt_header(&crt, "SUPER GAME");
	b_raw(&crt, "CHIP");
	b_be32(&crt, 0x2010);
	b_be16(&crt, 0);
	b_be16(&crt, 0);
	b_be16(&crt, 0x8000);
	b_be16(&crt, 0x2000);
	b_zeros(&crt, 0x2000);
	l = list(t, b_view(&crt));
	(void)dd_test_expect(t,
	                     texts_are(t, l, (row_texts){rows, 1}) && l->columns == 42 &&
	                         c64_listing_kind(l) == C64_MEDIA_CARTRIDGE && row_of(l, 0)->file_type == 0x99 &&
	                         row_of(l, 0)->runs != 0,
	                     "listing: a CRT cartridge is listed once, by its name, and runs", __FILE__, __LINE__);
	unlist(t, l);
	/* Cut inside its header, its signature still says cartridge: it is truncated, not taken for a program. */
	DD_EXPECT_STATUS(t, DD_TRUNCATED, list_status(t, dd_view_u8_make(crt.p, 40)));
	DD_EXPECT_STATUS(t, DD_TRUNCATED, list_status(t, dd_view_u8_make(crt.p, 16)));
	b_free(&crt);
}

static void make_p00(builder* p00, dd_view_u8 name, size_t name_pad, size_t tail)
{
	b_bytes(p00, dd_view_of("C64File\0", 8));
	b_bytes(p00, name);
	b_zeros(p00, name_pad);
	b_u8(p00, 0);
	b_u8(p00, 0);
	b_zeros(p00, tail);
}

static void test_programs(dd_test* t)
{
	static const char* const hello[] = {"3   \"HELLO           \" PRG"};
	static const char* const four[] = {"4   \"                \" PRG"};
	static const char* const big[] = {"259 \"                \" PRG"};
	builder p00;
	c64_test_bytes small = c64_test_bytes_alloc(t, 1002);
	c64_test_bytes full = c64_test_bytes_alloc(t, 65538);
	c64_test_bytes over = c64_test_bytes_alloc(t, 65539);
	c64_test_bytes blank = c64_test_bytes_alloc(t, D64_SIZE);
	builder sid;
	b_init(&p00, t);
	make_p00(&p00, c64_test_text("HELLO"), 11, 600);
	(void)dd_test_expect(t, lists_as(t, b_view(&p00), (row_texts){hello, 1}), "listing: a P00 is one program", __FILE__,
	                     __LINE__);
	/* A P00 too short for its header lists nothing. */
	(void)dd_test_expect(t, list_status(t, dd_view_u8_make(p00.p, 20)) == DD_TRUNCATED,
	                     "listing: a P00 cut inside its header is truncated", __FILE__, __LINE__);
	DD_EXPECT_STATUS(t, DD_TRUNCATED, list_status(t, dd_view_u8_make(p00.p, 28)));
	b_free(&p00);
	if (small.p != NULL && full.p != NULL && over.p != NULL && blank.p != NULL)
	{
		const uint8_t one = 0x11;
		const c64_listing* l;
		memset(small.p, 0x11, small.len);
		memset(full.p, 0x11, full.len);
		full.p[0] = full.p[1] = 0;
		memset(over.p, 0x11, over.len);
		/* A PRG has no name; its load address counts towards its blocks. */
		(void)dd_test_expect(t,
		                     lists_as(t, c64_test_bytes_view(small), (row_texts){four, 1}) &&
		                         lists_as(t, c64_test_bytes_view(full), (row_texts){big, 1}),
		                     "listing: a PRG's load address counts towards its blocks", __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     list_status(t, c64_test_bytes_view(over)) == DD_UNSUPPORTED &&
		                         list_status(t, dd_view_u8_make(&one, 1)) == DD_TRUNCATED &&
		                         list_status(t, dd_view_u8_make(NULL, 0)) == DD_TRUNCATED,
		                     "listing: too large for a program, too short for one, or nothing at all lists nothing",
		                     __FILE__, __LINE__);
		/* A disk with nothing in its directory lists nothing. */
		l = list(t, c64_test_bytes_view(blank));
		(void)dd_test_expect(t, l != NULL && row_count(l) == 0, "listing: an empty disk lists no rows", __FILE__,
		                     __LINE__);
		unlist(t, l);
	}
	/* A SID tune is no listing. */
	b_init(&sid, t);
	b_raw(&sid, "PSID");
	b_zeros(&sid, 200);
	(void)dd_test_expect(t, list_status(t, b_view(&sid)) == DD_UNSUPPORTED, "listing: a SID tune is not listed",
	                     __FILE__, __LINE__);
	b_free(&sid);
	c64_test_bytes_free(t, &small);
	c64_test_bytes_free(t, &full);
	c64_test_bytes_free(t, &over);
	c64_test_bytes_free(t, &blank);
}

/* A disk image whose header names it: a 1541 keeps its name at 0x90 of track 18 sector 0, padded with shifted spaces,
   and a 1581 at 4 of track 40 sector 0. */
static c64_test_bytes named_disk(dd_test* t, size_t size, size_t at, const char* name)
{
	c64_test_bytes image = c64_test_bytes_alloc(t, size);
	const size_t len = strlen(name);
	if (image.p != NULL)
	{
		for (size_t i = 0; i < 16; ++i)
		{
			image.p[at + i] = i < len ? (uint8_t)name[i] : 0xA0;
		}
	}
	return image;
}

static bool title_is(dd_test* t, dd_view_u8 file, const char* title)
{
	const c64_listing* l = list(t, file);
	const bool same = l != NULL && c64_test_string_is(c64_listing_title(l), title);
	unlist(t, l);
	return same;
}

static void test_titles(dd_test* t)
{
	static const char* const hello[] = {"12  \"HELLO           \" PRG"};
	static const t64_entry shoot[] = {{1, 0x82, 0x0801, 0x0900, "SHOOT"}};
	c64_test_bytes d64 = named_disk(t, D64_SIZE, D64_DIRECTORY - 256 + 0x90, "GAMES DISK");
	c64_test_bytes d71 = named_disk(t, D71_SIZE, D64_DIRECTORY - 256 + 0x90, "SIDES");
	c64_test_bytes d81 = named_disk(t, D81_SIZE, D81_DIRECTORY - 3 * 256 + 4, "TOOLS");
	c64_test_bytes art = named_disk(t, D64_SIZE, D64_DIRECTORY - 256 + 0x90, "\x60\xC4\xC5\xCD\xCF\x60");
	c64_test_bytes plain = c64_test_bytes_alloc(t, D64_SIZE);
	c64_test_bytes prg = c64_test_bytes_alloc(t, 1002);
	builder tape;
	builder crt;
	builder p00;
	if (d64.p != NULL && d71.p != NULL && d81.p != NULL && art.p != NULL && plain.p != NULL && prg.p != NULL)
	{
		const c64_listing* disk;
		const c64_listing* untitled;
		put_entry(d64, D64_DIRECTORY, 0, 0x82, "HELLO", 12);
		disk = list(t, c64_test_bytes_view(d64));
		(void)dd_test_expect(t,
		                     disk != NULL && c64_test_string_is(c64_listing_title(disk), "GAMES DISK") &&
		                         texts_are(t, disk, (row_texts){hello, 1}),
		                     "listing: a disk's name from its header", __FILE__, __LINE__);
		unlist(t, disk);
		(void)dd_test_expect(t,
		                     title_is(t, c64_test_bytes_view(d71), "SIDES") &&
		                         title_is(t, c64_test_bytes_view(d81), "TOOLS"),
		                     "listing: a D71's and a D81's names from their headers", __FILE__, __LINE__);
		/* Shifted letters are letters, as in the rows; graphics characters and the padding are not. */
		untitled = list(t, c64_test_bytes_view(plain));
		(void)dd_test_expect(t,
		                     title_is(t, c64_test_bytes_view(art), "DEMO") && untitled != NULL &&
		                         c64_listing_title(untitled).len == 0,
		                     "listing: a title keeps letters and drops graphics and padding", __FILE__, __LINE__);
		unlist(t, untitled);
	}
	/* A tape's name follows its counts, to the end of its header. */
	b_init(&tape, t);
	make_t64(&tape, "C64S tape image file", 1, 1, (t64_entries){shoot, 1});
	(void)dd_test_expect(t, title_is(t, b_view(&tape), "TAPE"), "listing: a tape's name from its header", __FILE__,
	                     __LINE__);
	b_free(&tape);

	b_init(&crt, t);
	crt_header(&crt, "SUPER GAME");
	(void)dd_test_expect(t, title_is(t, b_view(&crt), "SUPER GAME"), "listing: a cartridge's name", __FILE__, __LINE__);
	b_free(&crt);
	/* A cartridge's header holds its name as ASCII, where a lower-case letter is a letter rather than a graphic. */
	b_init(&crt, t);
	crt_header(&crt, "Super Game");
	(void)dd_test_expect(t, title_is(t, b_view(&crt), "Super Game"), "listing: a cartridge's name in its own case",
	                     __FILE__, __LINE__);
	b_free(&crt);

	b_init(&p00, t);
	make_p00(&p00, c64_test_text("HELLO"), 11, 600);
	if (prg.p != NULL)
	{
		const c64_listing* program;
		memset(prg.p, 0x11, prg.len);
		program = list(t, c64_test_bytes_view(prg));
		(void)dd_test_expect(t,
		                     title_is(t, b_view(&p00), "HELLO") && program != NULL &&
		                         c64_listing_title(program).len == 0,
		                     "listing: a P00's name, and none for a PRG", __FILE__, __LINE__);
		unlist(t, program);
	}
	b_free(&p00);
	c64_test_bytes_free(t, &d64);
	c64_test_bytes_free(t, &d71);
	c64_test_bytes_free(t, &d81);
	c64_test_bytes_free(t, &art);
	c64_test_bytes_free(t, &plain);
	c64_test_bytes_free(t, &prg);
}

static void test_petscii(dd_test* t)
{
	static const uint8_t name[] = {0x41, 0xC1, 0x61, 0xFF, 0x5B, 0x0D, 0xA0, 0x40,
	                               0x85, 0xB0, 0x31, 0x20, 0x5A, 0xDA, 0xDB, 0x1F};
	static const uint8_t name_codes[] = {0x01, 0x41, 0x41, 0x5E, 0x1B, 0x20, 0x20, 0x00,
	                                     0x20, 0x70, 0x31, 0x20, 0x1A, 0x5A, 0x5B, 0x20};
	builder p00;
	const c64_listing* l;
	b_init(&p00, t);
	make_p00(&p00, dd_view_of(name, sizeof name), 0, 3);
	l = list(t, b_view(&p00));
	if (!dd_test_expect(t, row_count(l) == 1, "listing: a P00 with any name lists one row", __FILE__, __LINE__))
	{
		unlist(t, l);
		b_free(&p00);
		return;
	}
	{
		const c64_listing_row* row = row_of(l, 0);
		const dd_string text = c64_listing_row_text(l, row);
		const dd_view_u8 codes = c64_listing_row_screen_codes(l, row);
		(void)dd_test_expect(t, c64_test_string_is(text, "1   \"AA     @  1 ZZ  \" PRG") && text.len == codes.len,
		                     "listing: PETSCII names as text, a character for each screen code", __FILE__, __LINE__);
		/* Shifted letters are letters as text, but graphics characters when drawn. */
		(void)dd_test_expect(t,
		                     codes.len >= 21 && dd_view_u8_eq(dd_view_u8_make(codes.p + 5, 16),
		                                                      dd_view_of(name_codes, sizeof name_codes)),
		                     "listing: PETSCII names as screen codes", __FILE__, __LINE__);
	}
	unlist(t, l);
	b_free(&p00);
}

/* The pixel at x, y of pixels whose rows are stride pixels apart. */
static uint32_t pixel_at(dd_view_u32 pixels, size_t stride, size_t x, size_t y)
{
	C64_CHECK(x < stride && y < pixels.len / stride);
	return pixels.p[y * stride + x];
}

static void test_draw(dd_test* t)
{
	const uint32_t foreground = 0x5F53FE;
	const uint32_t background = 0x211BAE;
	const dd_view_u8 rom = c64_roms_builtin().characters;
	c64_test_bytes image = c64_test_bytes_alloc(t, D64_SIZE);
	const c64_listing* l;
	size_t width;
	size_t height;
	size_t stride;
	size_t bytes;
	uint32_t* memory;
	dd_view_u32 pixels;
	dd_image_slice out;
	if (image.p == NULL)
	{
		return;
	}
	put_entry(image, D64_DIRECTORY, 0, 0x82, "1", 1);
	put_entry(image, D64_DIRECTORY, 1, 0xC2, "2\x60", 1); /* three cells shorter: no type */
	l = list(t, c64_test_bytes_view(image));
	c64_test_bytes_free(t, &image);
	if (!dd_test_expect(t, l != NULL && l->columns == 26 && row_count(l) == 2, "listing: drawn rows of 26 columns",
	                    __FILE__, __LINE__))
	{
		unlist(t, l);
		return;
	}

	/* Twelve pixels of padding after each row, which must not be touched. */
	width = c64_listing_width(l);
	height = c64_listing_height(l);
	stride = width + 12;
	bytes = stride * height * sizeof(uint32_t);
	memory = (uint32_t*)dd_alloc(t->alloc, bytes);
	if (!DD_EXPECT(t, memory != NULL))
	{
		unlist(t, l);
		return;
	}
	memset(memory, 0xAB, bytes);
	pixels = dd_view_u32_make(memory, stride * height);
	out.pixels = (uint8_t*)memory;
	out.stride = (ptrdiff_t)(stride * sizeof(uint32_t));
	out.width = (int32_t)width;
	out.height = (int32_t)height;
	out.format = DD_PIXEL_BGRX8;
	out.chroma = NULL;
	out.chroma_stride = 0;

	/* Too small a picture, the wrong format or the wrong character ROM: nothing drawn. */
	{
		dd_image_slice short_picture = out;
		dd_image_slice other_format = out;
		bool untouched = true;
		short_picture.height = (int32_t)height - 1;
		other_format.format = DD_PIXEL_BGRA8;
		(void)dd_test_expect(t,
		                     c64_draw_listing(l, rom, foreground, background, short_picture) == DD_TOO_SMALL &&
		                         c64_draw_listing(l, rom, foreground, background, other_format) ==
		                             DD_INVALID_ARGUMENT &&
		                         c64_draw_listing(l, dd_view_u8_make(rom.p, rom.len - 1), foreground, background,
		                                          out) == DD_INVALID_ARGUMENT,
		                     "listing: too little memory is too small, and nothing is drawn", __FILE__, __LINE__);
		for (size_t i = 0; i < stride * height; ++i)
		{
			untouched = untouched && memory[i] == 0xABABABABu;
		}
		(void)DD_EXPECT(t, untouched);
	}

	(void)dd_test_expect(t, c64_draw_listing(l, rom, foreground, background, out) == DD_OK,
	                     "listing: drawn into pixels that hold it", __FILE__, __LINE__);
	{
		bool padding_kept = true;
		bool only_two_colours = true;
		bool graphic = true;
		bool past_end_blank = true;
		int32_t fg_in_first_cell = 0;
		for (size_t y = 0; y < height; ++y)
		{
			for (size_t x = width; x < stride; ++x)
			{
				padding_kept = padding_kept && pixel_at(pixels, stride, x, y) == 0xABABABABu;
			}
			for (size_t x = 0; x < width; ++x)
			{
				const uint32_t p = pixel_at(pixels, stride, x, y);
				only_two_colours = only_two_colours && (p == foreground || p == background);
				if (y < 8 && x < 8 && p == foreground)
				{
					++fg_in_first_cell;
				}
			}
		}
		(void)dd_test_expect(t, padding_kept && only_two_colours,
		                     "listing: drawn in two colours, nothing written past its rows", __FILE__, __LINE__);
		/* The first cell is '1': 0x18, 0x18, 0x38, 0x18, 0x18, 0x18, 0x7E, 0x00, the leftmost pixel the most
		   significant bit. */
		(void)dd_test_expect(t,
		                     fg_in_first_cell == 19 && pixel_at(pixels, stride, 3, 0) == foreground &&
		                         pixel_at(pixels, stride, 4, 0) == foreground &&
		                         pixel_at(pixels, stride, 2, 0) == background &&
		                         pixel_at(pixels, stride, 5, 0) == background &&
		                         pixel_at(pixels, stride, 1, 6) == foreground &&
		                         pixel_at(pixels, stride, 7, 6) == background &&
		                         pixel_at(pixels, stride, 0, 7) == background,
		                     "listing: each character the C64's own glyph", __FILE__, __LINE__);
		/* The second row's name holds a graphics character, drawn as the C64 draws it: $60 is screen code $40, a
		   horizontal bar across the middle of its cell. */
		for (size_t y = 0; y < 8; ++y)
		{
			for (size_t x = 0; x < 8; ++x)
			{
				graphic = graphic && (pixel_at(pixels, stride, 6 * 8 + x, 8 + y) == foreground) ==
				                         ((rom.p[0x40 * 8 + y] & (0x80u >> x)) != 0);
			}
		}
		(void)dd_test_expect(t, graphic && rom.p[0x40 * 8 + 3] != 0,
		                     "listing: a graphics character is drawn from the character ROM", __FILE__, __LINE__);
		/* The second row's last three cells lie past its end: background. */
		for (size_t y = 8; y < 16; ++y)
		{
			for (size_t x = 23 * 8; x < width; ++x)
			{
				past_end_blank = past_end_blank && pixel_at(pixels, stride, x, y) == background;
			}
		}
		(void)dd_test_expect(t, past_end_blank, "listing: past a row's end is background", __FILE__, __LINE__);
	}
	dd_free(t->alloc, memory, bytes);
	unlist(t, l);
}

static dd_status make_listing(void* ctx, const dd_allocator* alloc, dd_pack* pack, const dd_block** out)
{
	const dd_view_u8* file = (const dd_view_u8*)ctx;
	dd_arena scratch;
	const c64_listing* l = NULL;
	dd_status status;
	dd_arena_init_growable(&scratch, alloc, 4096);
	status = c64_list_media(*file, &scratch, pack, &l);
	dd_arena_free(&scratch);
	*out = l != NULL ? &l->block : NULL;
	return status;
}

/* A listing, each way a caller takes a packed result: a disk's, whose directory takes scratch, and a tape's. */
static void test_listing_packed(dd_test* t)
{
	dd_view_u8 file = dd_test_fixture(t, "1942.d64");
	builder tape;
	c64_test_packed(t, make_listing, &file, C64_LISTING_MAGIC, C64_LISTING_VERSION);
	b_init(&tape, t);
	make_t64(&tape, "C64S tape image file", 30, 4,
	         (t64_entries){tape_entries, sizeof tape_entries / sizeof tape_entries[0]});
	file = b_view(&tape);
	c64_test_packed(t, make_listing, &file, C64_LISTING_MAGIC, C64_LISTING_VERSION);
	b_free(&tape);
}

static const dd_test_case cases[] = {
	{"d64_directory", test_d64_directory},
	{"row_names", test_row_names},
	{"file_types", test_file_types},
	{"damaged_chains", test_damaged_chains},
	{"d71_d81_and_error_bytes", test_d71_d81_and_error_bytes},
	{"row_limit", test_row_limit},
	{"tapes", test_tapes},
	{"cartridges", test_cartridges},
	{"programs", test_programs},
	{"titles", test_titles},
	{"petscii", test_petscii},
	{"draw", test_draw},
	{"listing_packed", test_listing_packed},
};

const dd_test_suite c64_listing_suite = {"listing", cases, sizeof cases / sizeof cases[0]};
