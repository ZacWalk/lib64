/* lib64 by Zac Walker
 *
 * C64 media as files (lib64/media.h): telling them apart, and reading a disk image's (.d64/.d71/.d81) or a tape
 * archive's (.t64) directory and files from the caller's bytes, in place.
 */

#include "lib64/media.h"

#include "disk.h"
#include "machine_state.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum
{
	/* Track and sector pairs index the visited flags with a stride of 256: sector bytes read from an image are
	   unconstrained, and a smaller stride lets distinct pairs alias in the cycle detectors. */
	C64_VISIT_STRIDE = 256,
	/* A flag a track and sector, as bits: room for a 1581's 80 tracks. */
	C64_VISIT_BYTES = (C64_MAX_TRACKS + 1) * C64_VISIT_STRIDE / 8,
	/* A T64 begins with a 64-byte header - a 32-byte description starting "C64", the version, the directory's capacity
	   and the entries used, and the tape's name - then 32-byte entries: the entry type, the 1541 file type, the start
	   and end addresses, the data's offset and a 16-byte name at 16. Writers word the description differently, but
	   every one says "tape". */
	C64_TAPE_HEADER_SIZE = 64,
	C64_TAPE_ENTRY_SIZE = 32
};

_Static_assert(sizeof(c64_disk_entry) == 36, "a disk entry record is 36 bytes");
_Static_assert(sizeof(c64_disk_directory) == 64, "a disk directory header is 64 bytes");
_Static_assert(sizeof(c64_tape_entry) == 48, "a tape entry record is 48 bytes");
_Static_assert(sizeof(c64_tape_directory) == 56, "a tape directory header is 56 bytes");

typedef struct disk_start
{
	uint32_t header_track;
	uint32_t first_track;
	uint32_t first_sector;
} disk_start;

typedef struct disk_walk
{
	const c64_disk_geometry* g;
	dd_view_u8 image;
	uint8_t* visited; /* C64_VISIT_BYTES of flags, a bit for each track and sector, cleared by each walk */
} disk_walk;

static size_t disk_visit_limit(const c64_disk_geometry* g)
{
	return ((size_t)g->tracks + 1) * (size_t)C64_VISIT_STRIDE;
}

static size_t disk_visit_index(uint32_t track, uint32_t sector)
{
	return (size_t)track * (size_t)C64_VISIT_STRIDE + sector;
}

/* Marks a track and sector visited, answering whether it was already. */
static bool disk_visit(const disk_walk* w, size_t index)
{
	const uint8_t bit = (uint8_t)(1u << (index & 7));
	const bool seen = (w->visited[index >> 3] & bit) != 0;
	w->visited[index >> 3] = (uint8_t)(w->visited[index >> 3] | bit);
	return seen;
}

uint32_t c64_sectors_on_track(const c64_disk_geometry* g, uint32_t track)
{
	if (track < 1 || track > g->tracks)
	{
		return 0;
	}
	if (g->format == C64_DISK_D81)
	{
		return 40;
	}
	if (g->format == C64_DISK_D71 && track > 35)
	{
		track -= 35;
	}
	if (track <= 17)
	{
		return 21;
	}
	if (track <= 24)
	{
		return 19;
	}
	return track <= 30 ? 18 : 17;
}

bool c64_detect_geometry(size_t size, c64_disk_geometry* g)
{
	static const struct
	{
		size_t size;
		uint32_t tracks;
	} d64_sizes[] = {
		{174848, 35}, {175531, 35}, {196608, 40}, {197376, 40}, {205312, 42}, {206114, 42},
	};
	size_t preceding = 0;

	memset(g, 0, sizeof *g);
	for (size_t i = 0; i < sizeof d64_sizes / sizeof d64_sizes[0] && !g->known; ++i)
	{
		if (size != d64_sizes[i].size)
		{
			continue;
		}
		g->known = true;
		g->format = C64_DISK_D64;
		g->tracks = d64_sizes[i].tracks;
		g->data_size = g->tracks == 35 ? 174848 : g->tracks == 40 ? 196608 : 205312;
	}
	if (!g->known)
	{
		if (size == 349696 || size == 351062)
		{
			g->known = true;
			g->format = C64_DISK_D71;
			g->tracks = 70;
			g->data_size = 349696;
		}
		else if (size == 819200 || size == 822400)
		{
			g->known = true;
			g->format = C64_DISK_D81;
			g->tracks = 80;
			g->data_size = 819200;
		}
		else
		{
			return false;
		}
	}

	for (uint32_t track = 1; track <= g->tracks; ++track)
	{
		g->sectors_before[track] = (uint16_t)preceding;
		preceding += c64_sectors_on_track(g, track);
	}
	return true;
}

bool c64_sector_offset(const c64_disk_geometry* g, uint32_t track, uint32_t sector, size_t* result)
{
	const uint32_t count = c64_sectors_on_track(g, track);
	if (sector >= count)
	{
		return false;
	}
	*result = ((size_t)g->sectors_before[track] + sector) * 256;
	return *result + 256 <= g->data_size;
}

/* Where the header the C64 lists above the directory sits - the disk's name, its ID and its BAM - and where the directory
   itself starts. A drive goes to that first sector whatever the header's link says. */
static disk_start directory_of(const c64_disk_geometry* g)
{
	disk_start s;
	if (g->format == C64_DISK_D81)
	{
		s.header_track = C64_DIR_TRACK_D81;
		s.first_track = C64_DIR_TRACK_D81;
		s.first_sector = 3;
	}
	else
	{
		s.header_track = C64_DIR_TRACK_D64;
		s.first_track = C64_DIR_TRACK_D64;
		s.first_sector = 1;
	}
	return s;
}

/* A directory entry: the 30 bytes after a 32-byte slot's link. */
typedef void disk_entry_fn(void* ctx, dd_view_u8 entry);

/* Calls visit with each directory entry, in the order a drive reads them. A chain that loops or leaves the disk ends
   there, keeping the entries before it. */
static void walk_directory(const disk_walk* w, disk_entry_fn* visit, void* ctx)
{
	const disk_start start = directory_of(w->g);
	const size_t limit = disk_visit_limit(w->g);
	uint32_t track = start.first_track;
	uint32_t sector = start.first_sector;

	memset(w->visited, 0, (size_t)C64_VISIT_BYTES);
	while (track != 0)
	{
		const size_t index = disk_visit_index(track, sector);
		size_t offset = 0;
		if (index >= limit || disk_visit(w, index) || !c64_sector_offset(w->g, track, sector, &offset))
		{
			break;
		}
		for (size_t slot = 0; slot < 8; ++slot)
		{
			visit(ctx, c64_view_u8_sub(w->image, offset + slot * 32 + 2, 30));
		}
		track = c64_view_u8_at(w->image, offset);
		sector = c64_view_u8_at(w->image, offset + 1);
	}
}

/* A name's bytes up to the padding CBM DOS writes after it: $A0, and for a tape archive's names spaces too. */
static size_t unpadded_len(dd_view_u8 field, bool spaces_pad)
{
	size_t end = 0;
	while (end < field.len && c64_view_u8_at(field, end) != 0xA0 && c64_view_u8_at(field, end) != 0)
	{
		++end;
	}
	if (spaces_pad)
	{
		while (end > 0 && c64_view_u8_at(field, end - 1) == 0x20)
		{
			--end;
		}
	}
	return end;
}

/* PETSCII as printable ASCII for display, stopping at a NUL or the $A0 padding, and trimming trailing spaces, written to
   the start of out, which holds at least field.len bytes. Answers the text's length. */
static size_t petscii_to_ascii(dd_view_u8 field, dd_slice_u8 text)
{
	uint8_t* const out = c64_slice_u8_sub(text, 0, field.len).p;
	size_t n = 0;
	for (size_t i = 0; i < field.len; ++i)
	{
		uint8_t value = c64_view_u8_at(field, i);
		if (value == 0 || value == 0xA0)
		{
			break;
		}
		if (value >= 0xC1 && value <= 0xDA)
		{
			value = (uint8_t)(value & 0x7F);
		}
		out[n++] = (uint8_t)(value >= 0x20 && value <= 0x7E ? value : '?');
	}
	while (n > 0 && out[n - 1] == ' ')
	{
		--n;
	}
	return n;
}

/* CBM DOS pattern matching over PETSCII bytes: '?' matches any single character and '*' the rest of the name. */
static bool name_matches(dd_view_u8 pattern, dd_view_u8 name)
{
	size_t n = 0;
	for (size_t p = 0; p < pattern.len; ++p, ++n)
	{
		const uint8_t c = c64_view_u8_at(pattern, p);
		if (c == '*')
		{
			return true;
		}
		if (n >= name.len || (c != '?' && c != c64_view_u8_at(name, n)))
		{
			return false;
		}
	}
	return n == name.len;
}

static bool name_is_first_when_typed(dd_view_u8 name, c64_name_match match)
{
	return match == C64_MATCH_PATTERN && (name.len == 0 || (name.len == 1 && name.p[0] == '*'));
}

static bool is_tape(dd_view_u8 file)
{
	if (file.len <= 32 || memcmp(file.p, "C64", 3) != 0)
	{
		return false;
	}
	for (size_t i = 0; i + 4 <= 32; ++i)
	{
		if (memcmp(file.p + i, "tape", 4) == 0)
		{
			return true;
		}
	}
	return false;
}

static bool has_prefix(dd_view_u8 file, dd_string prefix)
{
	return file.len >= prefix.len && memcmp(file.p, prefix.p, prefix.len) == 0;
}

c64_media_kind c64_identify(dd_view_u8 file)
{
	c64_disk_geometry g;
	if (file.len == 0)
	{
		return C64_MEDIA_UNKNOWN;
	}
	if (has_prefix(file, dd_string_cstr("C64File")))
	{
		return C64_MEDIA_PROGRAM;
	}
	if (is_tape(file))
	{
		return C64_MEDIA_TAPE;
	}
	/* The signature alone names a cartridge: a short one is a truncated cartridge for c64_cart_load to refuse, not a
	   PRG. */
	if (has_prefix(file, dd_string_cstr("C64 CARTRIDGE   ")))
	{
		return C64_MEDIA_CARTRIDGE;
	}
	if (has_prefix(file, dd_string_cstr("C64-TAPE-RAW")))
	{
		return C64_MEDIA_TAP;
	}
	if (c64_is_g64(file))
	{
		return C64_MEDIA_G64;
	}
	if (c64_detect_geometry(file.len, &g))
	{
		return C64_MEDIA_DISK;
	}
	if (has_prefix(file, dd_string_cstr("PSID")) || has_prefix(file, dd_string_cstr("RSID")))
	{
		return C64_MEDIA_SID;
	}
	/* Either of these could be taken for a PRG: a Lynx archive is one, whose program says to use Lynx. */
	if (c64_is_lynx(file))
	{
		return C64_MEDIA_LYNX;
	}
	if (c64_is_zipcode_part(file))
	{
		return C64_MEDIA_ZIPCODE;
	}
	/* A PRG cannot be larger than a C64's memory and its load address. */
	return file.len <= 65538 ? C64_MEDIA_PROGRAM : C64_MEDIA_UNKNOWN;
}

dd_string c64_disk_entry_type_name(const c64_disk_entry* entry)
{
	static const dd_string names[8] = {DD_STR("DEL"), DD_STR("SEQ"), DD_STR("PRG"), DD_STR("USR"),
	                                   DD_STR("REL"), DD_STR("CBM"), DD_STR("DIR"), DD_STR("???")};
	return names[entry->type & 0x07];
}

bool c64_disk_entry_closed(const c64_disk_entry* entry)
{
	return (entry->type & 0x80) != 0;
}

bool c64_disk_entry_locked(const c64_disk_entry* entry)
{
	return (entry->type & 0x40) != 0;
}

c64_disk_entry_list c64_disk_directory_entries(const c64_disk_directory* directory)
{
	size_t count = 0;
	const void* records = dd_block_array(&directory->block, directory->entries, sizeof(c64_disk_entry),
	                                     _Alignof(c64_disk_entry), &count);
	c64_disk_entry_list list;
	list.p = (const c64_disk_entry*)records;
	list.len = count;
	return list;
}

/* ---- Disk directories ----------------------------------------------------------------------------------------- */

static uint16_t disk_free_blocks(const c64_disk_geometry* g, dd_view_u8 image, size_t header_offset)
{
	uint32_t free_blocks = 0;

	if (g->format == C64_DISK_D81)
	{
		/* D81 keeps two BAM sectors (tracks 1-40 and 41-80) at 40/1 and 40/2. */
		for (uint32_t half = 0; half < 2; ++half)
		{
			size_t bam = 0;
			if (!c64_sector_offset(g, C64_DIR_TRACK_D81, half + 1, &bam))
			{
				continue;
			}
			for (uint32_t track = 1; track <= 40; ++track)
			{
				if (half * 40 + track != 40)
				{
					free_blocks += c64_view_u8_at(image, bam + 0x10 + (size_t)(track - 1) * 6);
				}
			}
		}
	}
	else
	{
		/* Free sectors per track live in the BAM: one entry per track, the directory track never counted. */
		for (uint32_t track = 1; track <= 35; ++track)
		{
			if (track != 18)
			{
				free_blocks += c64_view_u8_at(image, header_offset + 0x04 + (size_t)(track - 1) * 4);
			}
		}
		if (g->format == C64_DISK_D71)
		{
			for (uint32_t track = 36; track <= 70; ++track)
			{
				if (track != 53)
				{
					free_blocks += c64_view_u8_at(image, header_offset + 0xDD + (size_t)(track - 36));
				}
			}
		}
	}
	return (uint16_t)free_blocks;
}

typedef struct disk_dir_draft
{
	disk_walk walk;
	size_t header_offset;
	size_t name_offset;
	size_t id_offset;
	c64_disk_format format;
	uint16_t free_blocks;
} disk_dir_draft;

static void count_entry(void* ctx, dd_view_u8 entry)
{
	size_t* count = (size_t*)ctx;
	if (c64_view_u8_at(entry, 0) != 0)
	{
		++*count; /* a scratched entry's type byte is 0 */
	}
}

typedef struct disk_pack_entries
{
	dd_packer* p;
	c64_disk_entry* records; /* null while measuring */
	size_t next;
} disk_pack_entries;

static void pack_entry(void* ctx, dd_view_u8 entry)
{
	disk_pack_entries* k = (disk_pack_entries*)ctx;
	const dd_view_u8 padded = c64_view_u8_sub(entry, 3, 16);
	uint8_t text[16];
	size_t name_len;
	size_t n;
	dd_ref filename;
	dd_ref name;

	if (c64_view_u8_at(entry, 0) == 0)
	{
		return;
	}
	name_len = unpadded_len(padded, false);
	n = petscii_to_ascii(c64_view_u8_sub(padded, 0, name_len), dd_slice_u8_make(text, sizeof text));
	filename = dd_pack_string(k->p, dd_string_make(text, n));
	name = dd_pack_string(k->p, dd_string_of_bytes(c64_view_u8_sub(padded, 0, name_len)));
	if (k->records != NULL)
	{
		c64_disk_entry* r = &k->records[k->next];
		r->filename = filename;
		r->name = name;
		c64_slice_u8_copy(dd_slice_of(r->padded_name, sizeof r->padded_name), padded);
		r->type = c64_view_u8_at(entry, 0);
		r->blocks = (uint16_t)(c64_view_u8_at(entry, 28) | (uint32_t)c64_view_u8_at(entry, 29) << 8);
	}
	++k->next;
}

static void disk_directory_layout(dd_packer* p, const void* draft)
{
	const disk_dir_draft* d = (const disk_dir_draft*)draft;
	const dd_view_u8 header = c64_view_u8_sub(d->walk.image, d->header_offset, 256);
	uint8_t text[16];
	size_t count = 0;
	size_t n;
	dd_ref name;
	dd_ref id;
	dd_span entries;
	disk_pack_entries k;
	c64_disk_directory* dir;
	const dd_ref root = dd_pack_space(p, sizeof(c64_disk_directory), _Alignof(c64_disk_directory));

	n = petscii_to_ascii(c64_view_u8_sub(header, d->name_offset, 16), dd_slice_u8_make(text, sizeof text));
	name = dd_pack_string(p, dd_string_make(text, n));
	n = petscii_to_ascii(c64_view_u8_sub(header, d->id_offset, 2), dd_slice_u8_make(text, sizeof text));
	id = dd_pack_string(p, dd_string_make(text, n));
	walk_directory(&d->walk, count_entry, &count);
	entries = dd_pack_array(p, count, sizeof(c64_disk_entry), _Alignof(c64_disk_entry));

	dir = (c64_disk_directory*)dd_packer_at(p, root);
	if (dir != NULL)
	{
		dir->name = name;
		dir->id = id;
		dir->entries = entries;
		dir->format = (uint32_t)d->format;
		dir->free_blocks = d->free_blocks;
		c64_slice_u8_copy(dd_slice_of(dir->padded_name, sizeof dir->padded_name),
		                  c64_view_u8_sub(header, d->name_offset, sizeof dir->padded_name));
	}

	k.p = p;
	k.records = (c64_disk_entry*)dd_packer_records(p, entries);
	k.next = 0;
	walk_directory(&d->walk, pack_entry, &k);
}

dd_status c64_read_disk_directory(dd_view_u8 image, dd_pack* pack, const c64_disk_directory** out)
{
	uint8_t visited[C64_VISIT_BYTES];
	c64_disk_geometry g;
	disk_dir_draft d;
	disk_start start;
	size_t header_offset = 0;
	const dd_block* block = NULL;
	dd_status status;

	if (image.len == 0)
	{
		return DD_TRUNCATED;
	}
	if (!c64_detect_geometry(image.len, &g))
	{
		return DD_UNSUPPORTED;
	}
	start = directory_of(&g);
	if (!c64_sector_offset(&g, start.header_track, 0, &header_offset))
	{
		return DD_MALFORMED;
	}
	d.walk.g = &g;
	d.walk.image = image;
	d.walk.visited = visited;
	d.header_offset = header_offset;
	d.name_offset = g.format == C64_DISK_D81 ? 0x04 : 0x90;
	d.id_offset = g.format == C64_DISK_D81 ? 0x16 : 0xA2;
	d.format = g.format;
	d.free_blocks = disk_free_blocks(&g, image, header_offset);
	status = dd_pack_make(disk_directory_layout, &d, C64_DISK_DIRECTORY_MAGIC, C64_DISK_DIRECTORY_VERSION, pack,
	                      &block);
	if (status == DD_OK)
	{
		*out = (const c64_disk_directory*)(const void*)block;
	}
	return status;
}

/* ---- Disk files ----------------------------------------------------------------------------------------------- */

typedef struct disk_pick
{
	c64_name_match match;
	dd_view_u8 name;
	bool first_when_typed;
	dd_view_u8 chosen;  /* the first file the name picks */
	dd_view_u8 program; /* the first program */
	dd_view_u8 first;   /* the first file */
} disk_pick;

static void pick_entry(void* ctx, dd_view_u8 entry)
{
	disk_pick* k = (disk_pick*)ctx;
	const uint8_t type = (uint8_t)(c64_view_u8_at(entry, 0) & 0x07);

	/* A DEL or empty slot, or one with no first block, is not a file. */
	if (type == 0 || c64_view_u8_at(entry, 1) == 0)
	{
		return;
	}
	if (k->first.p == NULL)
	{
		k->first = entry;
	}
	if (k->program.p == NULL && type == 2)
	{
		k->program = entry;
	}
	if (k->chosen.p == NULL && !k->first_when_typed)
	{
		const dd_view_u8 padded = c64_view_u8_sub(entry, 3, 16);
		const dd_view_u8 stored = c64_view_u8_sub(padded, 0, unpadded_len(padded, false));
		const bool hit = k->match == C64_MATCH_EXACT ? dd_view_u8_eq(stored, k->name) : name_matches(k->name, stored);
		if (hit)
		{
			k->chosen = entry;
		}
	}
}

/* The file a name picks: empty when none. As a pattern, "*" or nothing is the first program, else the first file the
   pattern matches. As an entry's name, the first entry stored under exactly those bytes, '*' and '?' included. */
static dd_view_u8 disk_choose(const disk_walk* w, dd_view_u8 name, c64_name_match match)
{
	disk_pick k;
	memset(&k, 0, sizeof k);
	k.match = match;
	k.name = name;
	k.first_when_typed = name_is_first_when_typed(name, match);
	walk_directory(w, pick_entry, &k);
	if (k.first_when_typed)
	{
		return k.program.p != NULL ? k.program : k.first;
	}
	return k.chosen;
}

/* The bytes of a file's chain of sectors from its first block, written to out when it is not empty - it then holds them
   all - and their number. */
static size_t disk_chain_bytes(const disk_walk* w, uint32_t track, uint32_t sector, dd_slice_u8 out)
{
	const c64_disk_geometry* g = w->g;
	const size_t limit = disk_visit_limit(g);
	size_t n = 0;

	memset(w->visited, 0, (size_t)C64_VISIT_BYTES);
	while (track != 0)
	{
		const size_t index = disk_visit_index(track, sector);
		size_t offset = 0;
		uint32_t next_track;
		uint32_t next_sector;
		size_t last;

		if (index >= limit || disk_visit(w, index) || !c64_sector_offset(g, track, sector, &offset))
		{
			break;
		}
		next_track = c64_view_u8_at(w->image, offset);
		next_sector = c64_view_u8_at(w->image, offset + 1);
		/* A last block's second byte is the index of its last used byte; a value of 1 is a legitimate empty final
		   block. */
		last = next_track == 0 ? next_sector : 255;
		for (size_t i = 2; i <= last; ++i)
		{
			if (out.len != 0)
			{
				C64_CHECK(n < out.len);
				out.p[n] = c64_view_u8_at(w->image, offset + i);
			}
			++n;
		}
		if (next_track == 0)
		{
			break;
		}
		track = next_track;
		sector = next_sector;
	}
	return n;
}

/* The PRG form of the file name picks: counted into size, and written into out when write is set. */
static dd_status disk_file(dd_view_u8 image, dd_view_u8 name, c64_name_match match, bool write, dd_slice_u8 out,
                           size_t* size)
{
	uint8_t visited[C64_VISIT_BYTES];
	c64_disk_geometry g;
	disk_walk w;
	dd_view_u8 entry;
	size_t n;

	if (image.len == 0)
	{
		return DD_TRUNCATED;
	}
	if (!c64_detect_geometry(image.len, &g))
	{
		return DD_UNSUPPORTED;
	}
	w.g = &g;
	w.image = image;
	w.visited = visited;
	entry = disk_choose(&w, name, match);
	if (entry.p == NULL)
	{
		return DD_NOT_FOUND;
	}
	n = disk_chain_bytes(&w, c64_view_u8_at(entry, 1), c64_view_u8_at(entry, 2), dd_slice_u8_make(NULL, 0));
	if (n == 0)
	{
		return DD_MALFORMED;
	}
	if (write && out.len < n)
	{
		return DD_TOO_SMALL;
	}
	if (write)
	{
		(void)disk_chain_bytes(&w, c64_view_u8_at(entry, 1), c64_view_u8_at(entry, 2), c64_slice_u8_sub(out, 0, n));
	}
	*size = n;
	return DD_OK;
}

dd_status c64_disk_file_size(dd_view_u8 image, dd_view_u8 name, c64_name_match match, size_t* size)
{
	return disk_file(image, name, match, false, dd_slice_u8_make(NULL, 0), size);
}

dd_status c64_read_disk_file(dd_view_u8 image, dd_view_u8 name, c64_name_match match, dd_slice_u8 out, size_t* written)
{
	return disk_file(image, name, match, true, out, written);
}

/* ---- Tape archives ------------------------------------------------------------------------------------------- */

/* One entry in use, its data worked out. */
typedef struct tape_item
{
	dd_view_u8 entry; /* the entry's 32 bytes in the archive */
	size_t offset;    /* of its data */
	size_t length;    /* the data the archive holds for it */
	size_t name_len;  /* its name, without its padding */
} tape_item;

static uint32_t tape_le32(dd_view_u8 entry, size_t at)
{
	return (uint32_t)c64_view_u8_at(entry, at) | (uint32_t)c64_view_u8_at(entry, at + 1) << 8 |
	       (uint32_t)c64_view_u8_at(entry, at + 2) << 16 | (uint32_t)c64_view_u8_at(entry, at + 3) << 24;
}

static uint16_t tape_le16(dd_view_u8 entry, size_t at)
{
	return (uint16_t)(c64_view_u8_at(entry, at) | (uint32_t)c64_view_u8_at(entry, at + 1) << 8);
}

/* Whether tape is an archive whose header can be read: DD_OK, with the directory's slots, the entries it uses but no
   more than it has room for, in *slots. A room of 0 sets no limit, and some archives leave the count used at 0, so their
   first entry is read. */
static dd_status tape_slots(dd_view_u8 tape, size_t* slots)
{
	size_t room;
	size_t used;
	size_t n;

	if (tape.len == 0)
	{
		return DD_TRUNCATED;
	}
	if (!is_tape(tape))
	{
		return DD_UNSUPPORTED;
	}
	if (tape.len < (size_t)C64_TAPE_HEADER_SIZE)
	{
		return DD_TRUNCATED;
	}
	room = tape_le16(tape, 34);
	used = tape_le16(tape, 36);
	n = room == 0 || room > used ? used : room;
	if (n == 0)
	{
		n = 1;
	}
	if (n > (tape.len - (size_t)C64_TAPE_HEADER_SIZE) / (size_t)C64_TAPE_ENTRY_SIZE)
	{
		n = (tape.len - (size_t)C64_TAPE_HEADER_SIZE) / (size_t)C64_TAPE_ENTRY_SIZE;
	}
	*slots = n;
	return DD_OK;
}

static dd_view_u8 tape_slot(dd_view_u8 tape, size_t i)
{
	return c64_view_u8_sub(tape, (size_t)C64_TAPE_HEADER_SIZE + i * (size_t)C64_TAPE_ENTRY_SIZE,
	                       (size_t)C64_TAPE_ENTRY_SIZE);
}

/* The data's offset an entry states. */
static size_t tape_data_offset(dd_view_u8 entry)
{
	return tape_le32(entry, 8);
}

/* Slot i, when it is in use (a free slot has no type): where its data is, and how much of it the archive holds. Many
   archives carry a wrong end address, so a file is cut to what the archive holds, and tape_item_cut cuts it again where
   the data of another entry stored after it begins. A length is 0 only for data outside the archive, cut or not. */
static bool tape_item_at(dd_view_u8 tape, size_t i, tape_item* out)
{
	const dd_view_u8 entry = tape_slot(tape, i);
	size_t offset;
	size_t length = 0;

	if (c64_view_u8_at(entry, 0) == 0)
	{
		return false;
	}
	offset = tape_data_offset(entry);
	if (offset < tape.len)
	{
		const size_t available = tape.len - offset;
		const size_t start = tape_le16(entry, 2);
		const size_t end = tape_le16(entry, 4);
		length = end > start ? end - start : available;
		if (length > available)
		{
			length = available;
		}
	}
	out->entry = entry;
	out->offset = offset;
	out->length = length;
	out->name_len = unpadded_len(c64_view_u8_sub(entry, 16, 16), true);
	return true;
}

/* An item's data never runs into the data of another entry stored after it. A pass over every slot, so a name is
   matched first and only the item it picks is cut; the directory cuts its records together, in tape_records_cut. */
static void tape_item_cut(dd_view_u8 tape, size_t slots, tape_item* item)
{
	for (size_t j = 0; j < slots; ++j)
	{
		const dd_view_u8 other = tape_slot(tape, j);
		const size_t other_offset = tape_data_offset(other);
		if (c64_view_u8_at(other, 0) != 0 && other_offset > item->offset && other_offset - item->offset < item->length)
		{
			item->length = other_offset - item->offset;
		}
	}
}

/* The order tape_records_cut sorts records into: by offset, then by slot, or by slot alone. While they are sorted, each
   record's start_address holds its slot, which a T64's 16-bit count of slots keeps below 65535. */
static bool tape_record_before(const c64_tape_entry* a, const c64_tape_entry* b, bool by_slot)
{
	if (!by_slot && a->offset != b->offset)
	{
		return a->offset < b->offset;
	}
	return a->start_address < b->start_address;
}

static void tape_record_sift(c64_tape_entry* r, size_t root, size_t n, bool by_slot)
{
	for (;;)
	{
		size_t child = root * 2 + 1;
		c64_tape_entry swap;
		if (child >= n)
		{
			return;
		}
		if (child + 1 < n && tape_record_before(&r[child], &r[child + 1], by_slot))
		{
			child += 1;
		}
		if (!tape_record_before(&r[root], &r[child], by_slot))
		{
			return;
		}
		swap = r[root];
		r[root] = r[child];
		r[child] = swap;
		root = child;
	}
}

/* A heap sort, in place: the directory has no memory of its own to sort in. */
static void tape_records_sort(c64_tape_entry* r, size_t n, bool by_slot)
{
	for (size_t i = n / 2; i-- > 0;)
	{
		tape_record_sift(r, i, n, by_slot);
	}
	for (size_t end = n; end > 1; --end)
	{
		const c64_tape_entry swap = r[0];
		r[0] = r[end - 1];
		r[end - 1] = swap;
		tape_record_sift(r, 0, end - 1, by_slot);
	}
}

/* Cuts every record as tape_item_cut cuts one, in O(n log n) rather than a pass over the slots for each: sorted by
   offset, each record's next greater offset is found walking back from the last, and the records are sorted back into
   slot order, their start addresses read again from their entries. */
static void tape_records_cut(dd_view_u8 tape, c64_tape_entry* r, size_t n)
{
	uint32_t next = 0;
	bool has_next = false;

	tape_records_sort(r, n, false);
	for (size_t i = n; i-- > 0;)
	{
		if (i + 1 < n && r[i + 1].offset > r[i].offset)
		{
			next = r[i + 1].offset;
			has_next = true;
		}
		if (has_next && next - r[i].offset < r[i].length)
		{
			r[i].length = next - r[i].offset;
		}
	}
	tape_records_sort(r, n, true);
	for (size_t i = 0; i < n; ++i)
	{
		r[i].start_address = tape_le16(tape_slot(tape, r[i].start_address), 2);
	}
}

typedef struct tape_dir_draft
{
	dd_view_u8 tape;
	size_t slots;
} tape_dir_draft;

static void tape_directory_layout(dd_packer* p, const void* draft)
{
	const tape_dir_draft* d = (const tape_dir_draft*)draft;
	const dd_view_u8 tape_name = c64_view_u8_sub(d->tape, 40, 24);
	uint8_t text[24];
	const size_t n = petscii_to_ascii(c64_view_u8_sub(tape_name, 0, unpadded_len(tape_name, true)),
	                                  dd_slice_u8_make(text, sizeof text));
	size_t live = 0;
	size_t k = 0;
	tape_item item;
	const dd_ref root = dd_pack_space(p, sizeof(c64_tape_directory), _Alignof(c64_tape_directory));
	const dd_ref name = dd_pack_string(p, dd_string_make(text, n));
	dd_span entries;
	c64_tape_entry* records;
	c64_tape_directory* dir;

	for (size_t i = 0; i < d->slots; ++i)
	{
		live += tape_item_at(d->tape, i, &item) ? 1 : 0;
	}
	entries = dd_pack_array(p, live, sizeof(c64_tape_entry), _Alignof(c64_tape_entry));
	records = (c64_tape_entry*)dd_packer_records(p, entries);

	for (size_t i = 0; i < d->slots; ++i)
	{
		uint8_t file_text[16];
		dd_view_u8 stored;
		size_t m;
		dd_ref filename;
		dd_ref file_name;

		if (!tape_item_at(d->tape, i, &item))
		{
			continue;
		}
		stored = c64_view_u8_sub(item.entry, 16, item.name_len);
		m = petscii_to_ascii(stored, dd_slice_u8_make(file_text, sizeof file_text));
		filename = dd_pack_string(p, dd_string_make(file_text, m));
		file_name = dd_pack_string(p, dd_string_of_bytes(stored));
		if (records != NULL)
		{
			c64_tape_entry* r = &records[k];
			C64_CHECK(i <= UINT16_MAX);
			r->filename = filename;
			r->name = file_name;
			c64_slice_u8_copy(dd_slice_of(r->padded_name, sizeof r->padded_name), c64_view_u8_sub(item.entry, 16, 16));
			r->offset = (uint32_t)item.offset;
			r->length = (uint32_t)item.length;
			r->start_address = (uint16_t)i; /* the slot, until tape_records_cut reads the address */
			r->end_address = tape_le16(item.entry, 4);
			r->type = c64_view_u8_at(item.entry, 1) != 0 ? c64_view_u8_at(item.entry, 1) : 0x82;
		}
		++k;
	}
	if (records != NULL)
	{
		tape_records_cut(d->tape, records, k);
	}

	dir = (c64_tape_directory*)dd_packer_at(p, root);
	if (dir != NULL)
	{
		dir->name = name;
		dir->entries = entries;
		c64_slice_u8_copy(dd_slice_of(dir->padded_name, sizeof dir->padded_name), tape_name);
	}
}

c64_tape_entry_list c64_tape_directory_entries(const c64_tape_directory* directory)
{
	size_t count = 0;
	const void* records = dd_block_array(&directory->block, directory->entries, sizeof(c64_tape_entry),
	                                     _Alignof(c64_tape_entry), &count);
	c64_tape_entry_list list;
	list.p = (const c64_tape_entry*)records;
	list.len = count;
	return list;
}

dd_status c64_read_tape_directory(dd_view_u8 tape, dd_pack* pack, const c64_tape_directory** out)
{
	tape_dir_draft d;
	const dd_block* block = NULL;
	dd_status status = tape_slots(tape, &d.slots);

	if (status != DD_OK)
	{
		return status;
	}
	if (tape.len > UINT32_MAX)
	{
		return DD_TOO_LARGE; /* an entry's offset and length are 32-bit */
	}
	d.tape = tape;
	status = dd_pack_make(tape_directory_layout, &d, C64_TAPE_DIRECTORY_MAGIC, C64_TAPE_DIRECTORY_VERSION, pack,
	                      &block);
	if (status == DD_OK)
	{
		*out = (const c64_tape_directory*)(const void*)block;
	}
	return status;
}

/* The entry a name picks, among those whose data the archive holds. */
static dd_status tape_choose(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, tape_item* out)
{
	const bool first_when_typed = name_is_first_when_typed(name, match);
	size_t slots = 0;
	const dd_status status = tape_slots(tape, &slots);

	if (status != DD_OK)
	{
		return status;
	}
	for (size_t i = 0; i < slots; ++i)
	{
		tape_item item;
		dd_view_u8 stored;
		if (!tape_item_at(tape, i, &item) || item.length == 0)
		{
			continue;
		}
		stored = c64_view_u8_sub(item.entry, 16, item.name_len);
		if ((match == C64_MATCH_EXACT && dd_view_u8_eq(stored, name)) ||
		    (match == C64_MATCH_PATTERN && (first_when_typed || name_matches(name, stored))))
		{
			tape_item_cut(tape, slots, &item);
			*out = item;
			return DD_OK;
		}
	}
	return DD_NOT_FOUND;
}

dd_status c64_tape_file_locate(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, uint16_t* load, dd_view_u8* data)
{
	tape_item item;
	const dd_status status = tape_choose(tape, name, match, &item);

	if (status != DD_OK)
	{
		return status;
	}
	*load = tape_le16(item.entry, 2);
	*data = c64_view_u8_sub(tape, item.offset, item.length);
	return DD_OK;
}

/* The PRG form of the file name picks: its start address, then its data. */
static dd_status tape_file(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, bool write, dd_slice_u8 out,
                           size_t* size)
{
	tape_item item;
	const dd_status status = tape_choose(tape, name, match, &item);

	if (status != DD_OK)
	{
		return status;
	}
	if (write && out.len < item.length + 2)
	{
		return DD_TOO_SMALL;
	}
	if (write)
	{
		out.p[0] = c64_view_u8_at(item.entry, 2);
		out.p[1] = c64_view_u8_at(item.entry, 3);
		c64_slice_u8_copy(c64_slice_u8_sub(out, 2, item.length), c64_view_u8_sub(tape, item.offset, item.length));
	}
	*size = item.length + 2;
	return DD_OK;
}

dd_status c64_tape_file_size(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, size_t* size)
{
	return tape_file(tape, name, match, false, dd_slice_u8_make(NULL, 0), size);
}

dd_status c64_read_tape_file(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, dd_slice_u8 out, size_t* written)
{
	return tape_file(tape, name, match, true, out, written);
}

/* ---- Typed text ----------------------------------------------------------------------------------------------- */

dd_status c64_to_petscii(dd_string text, dd_slice_u8 out, size_t* written)
{
	if (out.len < text.len)
	{
		return DD_TOO_SMALL;
	}
	for (size_t i = 0; i < text.len; ++i)
	{
		const uint8_t c = text.p[i];
		out.p[i] = (uint8_t)(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
	}
	*written = text.len;
	return DD_OK;
}
