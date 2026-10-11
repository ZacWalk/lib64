/* lib64 by Zac Walker
 *
 * Disk images made from what packs them (lib64/media.h): a G64's tracks of GCR bits, a Zipcode disk's four parts and a
 * Lynx archive's files. The files are untrusted: every read is checked, and the work is bounded by their size.
 */

#include "disk.h"

#include "lib64/media.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum
{
	D64_SIZE = 174848,
	D64_42_TRACK_SIZE = 205312,
	D81_SIZE = 819200,

	/* A G64: the signature and version, the count of half tracks at 9 and the longest track at 10, then an offset for
	   each half track, to a track's length and its bytes. */
	G64_TRACK_COUNT = 9,
	G64_OFFSETS = 12,
	G64_MAX_TRACK = 42,
	GCR_SYNC_BITS = 10,
	GCR_HEADER = 0x08,
	GCR_DATA = 0x07,

	ZIPCODE_PARTS = 4,
	ZIPCODE_TRACKS = 35,
	ZIPCODE_PART_TRACKS = 10, /* the most tracks in one part */
	ZIPCODE_TRAILER_MAX = 256,

	LYNX_HEADER_MAX = 254, /* the stub and the archive's own lines lie in its first block */
	D64_DATA_BLOCKS = 664,
	D64_DIR_ENTRIES = 144,
	D81_DATA_BLOCKS = 3160,
	D81_DIR_ENTRIES = 296
};

/* ---- G64 ------------------------------------------------------------------------------------------------------ */

bool c64_is_g64(dd_view_u8 file)
{
	return file.len >= 8 && memcmp(file.p, "GCR-1541", 8) == 0;
}

/* A track's bits, which run round from its last to its first. */
typedef struct gcr_track
{
	dd_view_u8 bytes;
	size_t bits;
	size_t pos; /* counts on past the end: a second turn reads the block the first began inside */
} gcr_track;

static uint32_t gcr_bit(const gcr_track* t, size_t pos)
{
	const size_t at = pos % t->bits;
	return (uint32_t)(t->bytes.p[at >> 3] >> (7 - (at & 7))) & 1u;
}

/* Reads one byte, ten bits in GCR. On a group GCR does not have, stays where it is and answers false: a sync mark is one,
   so a block cut short ends at the next block's. */
static bool gcr_byte(gcr_track* t, uint8_t* out)
{
	static const uint8_t nybbles[32] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x08, 0x00,
	                                    0x01, 0xFF, 0x0C, 0x04, 0x05, 0xFF, 0xFF, 0x02, 0x03, 0xFF, 0x0F,
	                                    0x06, 0x07, 0xFF, 0x09, 0x0A, 0x0B, 0xFF, 0x0D, 0x0E, 0xFF};
	uint32_t group = 0;
	uint8_t high;
	uint8_t low;
	for (size_t i = 0; i < 10; ++i)
	{
		group = group << 1 | gcr_bit(t, t->pos + i);
	}
	high = nybbles[group >> 5];
	low = nybbles[group & 31];
	if (high == 0xFF || low == 0xFF)
	{
		return false;
	}
	t->pos += 10;
	*out = (uint8_t)(high << 4 | low);
	return true;
}

/* Moves to the first bit after the next sync mark, short of end. */
static bool gcr_sync(gcr_track* t, size_t end)
{
	size_t ones = 0;
	while (t->pos < end)
	{
		if (gcr_bit(t, t->pos) != 0)
		{
			++ones;
		}
		else if (ones >= (size_t)GCR_SYNC_BITS)
		{
			return true;
		}
		else
		{
			ones = 0;
		}
		++t->pos;
	}
	return false;
}

/* Reads a block's 256 bytes into sector, and whether its checksum holds into *good. False when the block is cut short. */
static bool gcr_data(gcr_track* t, uint8_t* sector, bool* good)
{
	uint8_t sum = 0;
	uint8_t stored = 0;
	for (size_t i = 0; i < (size_t)C64_SECTOR_SIZE; ++i)
	{
		if (!gcr_byte(t, &sector[i]))
		{
			return false;
		}
		sum = (uint8_t)(sum ^ sector[i]);
	}
	if (!gcr_byte(t, &stored))
	{
		return false;
	}
	*good = stored == sum;
	return true;
}

/* A sector's number from a header block, or -1 for a damaged one or another track's. */
static int32_t gcr_header(gcr_track* t, uint32_t track)
{
	uint8_t field[5]; /* the checksum, the sector, the track and the disk's ID, its second byte first */
	for (size_t i = 0; i < sizeof field; ++i)
	{
		if (!gcr_byte(t, &field[i]))
		{
			return -1;
		}
	}
	if (field[0] != (uint8_t)(field[1] ^ field[2] ^ field[3] ^ field[4]) || field[2] != track)
	{
		return -1;
	}
	return field[1];
}

/* Reads a track's sectors into the image: each from the first of its blocks whose checksum holds, else from one whose
   does not. found has a bit for each sector read. */
static void read_gcr_track(gcr_track* t, const c64_disk_geometry* g, uint32_t track, dd_slice_u8 image, uint32_t* found)
{
	const uint32_t all = (1u << c64_sectors_on_track(g, track)) - 1;
	const size_t end = t->bits * 2;
	uint32_t good_sectors = 0;
	int32_t sector = -1; /* the last header's, whose data comes next */

	*found = 0;
	while (good_sectors != all && gcr_sync(t, end))
	{
		uint8_t data[C64_SECTOR_SIZE];
		uint8_t id = 0;
		bool good = false;
		size_t offset = 0;
		if (!gcr_byte(t, &id))
		{
			continue;
		}
		if (id == GCR_HEADER)
		{
			sector = gcr_header(t, track);
			continue;
		}
		if (id != GCR_DATA || sector < 0 || !c64_sector_offset(g, track, (uint32_t)sector, &offset))
		{
			continue;
		}
		if (gcr_data(t, data, &good))
		{
			const uint32_t bit = 1u << (uint32_t)sector;
			if ((good_sectors & bit) == 0 && (good || (*found & bit) == 0))
			{
				memcpy(image.p + offset, data, sizeof data);
			}
			*found |= bit;
			good_sectors |= good ? bit : 0;
		}
		sector = -1;
	}
}

static dd_status unpack_g64(dd_view_u8 file, dd_slice_u8 image)
{
	c64_disk_geometry g;
	uint32_t half_tracks;
	bool directory = false;

	if (file.len < (size_t)G64_OFFSETS)
	{
		return DD_TRUNCATED;
	}
	half_tracks = file.p[G64_TRACK_COUNT];
	if (file.len - (size_t)G64_OFFSETS < (size_t)half_tracks * 4)
	{
		return DD_TRUNCATED;
	}
	C64_CHECK(c64_detect_geometry(image.len, &g));
	c64_slice_u8_fill(image, 0);
	for (uint32_t track = 1; track <= (uint32_t)G64_MAX_TRACK && (track - 1) * 2 < half_tracks; ++track)
	{
		const uint32_t at = c64_field_u32(file, (size_t)G64_OFFSETS + (size_t)(track - 1) * 8);
		uint32_t found = 0;
		gcr_track t;
		size_t length;
		if (at == 0 || at > file.len || file.len - at < 2)
		{
			continue; /* a track the disk does not have, or one past the end of the file */
		}
		length = c64_field_u16(file, at);
		if (length == 0 || length > file.len - at - 2)
		{
			continue;
		}
		t.bytes = c64_view_u8_sub(file, (size_t)at + 2, length);
		t.bits = length * 8;
		t.pos = 0;
		read_gcr_track(&t, &g, track, image, &found);
		directory = directory || (track == (uint32_t)C64_DIR_TRACK_D64 && (found & 1u) != 0);
	}
	return directory ? DD_OK : DD_MALFORMED;
}

/* ---- Zipcode -------------------------------------------------------------------------------------------------- */

typedef struct zipcode_part
{
	uint32_t index;
	uint32_t first;
	uint32_t last;
} zipcode_part;

/* Which part file is, by its load address and first track: the first loads at $03FE, with the disk's ID before its
   sectors, and the rest at $0400. */
static bool zipcode_part_of(dd_view_u8 file, zipcode_part* part, size_t* data)
{
	static const zipcode_part parts[ZIPCODE_PARTS] = {{0, 1, 8}, {1, 9, 16}, {2, 17, 25}, {3, 26, 35}};
	uint32_t track;
	if (file.len < 6)
	{
		return false;
	}
	if (file.p[0] == 0xFE && file.p[1] == 0x03)
	{
		*data = 4;
	}
	else if (file.p[0] == 0x00 && file.p[1] == 0x04)
	{
		*data = 2;
	}
	else
	{
		return false;
	}
	track = file.p[*data] & 0x3Fu;
	for (size_t i = 0; i < (size_t)ZIPCODE_PARTS; ++i)
	{
		if (parts[i].first == track && (i == 0) == (*data == 4))
		{
			*part = parts[i];
			return true;
		}
	}
	return false;
}

/* Reads one sector's 256 bytes, packed as the top two bits of its track say, into sector. */
static bool zipcode_sector(dd_reader* r, uint32_t packing, uint8_t* sector)
{
	if (packing == 0)
	{
		const dd_view_u8 bytes = dd_read_bytes(r, C64_SECTOR_SIZE);
		if (r->failed)
		{
			return false;
		}
		memcpy(sector, bytes.p, C64_SECTOR_SIZE);
		return true;
	}
	if (packing == 1)
	{
		memset(sector, dd_read_u8(r), C64_SECTOR_SIZE);
		return !r->failed;
	}
	if (packing == 2)
	{
		/* The packed length and the byte that stands for a run, which its count and the byte repeated follow. */
		const size_t length = dd_read_u8(r);
		const uint8_t mark = dd_read_u8(r);
		dd_reader packed = dd_reader_make(dd_read_bytes(r, length));
		size_t n = 0;
		while (!r->failed && dd_reader_left(&packed) != 0)
		{
			const uint8_t c = dd_read_u8(&packed);
			const size_t run = c == mark ? dd_read_u8(&packed) : 1;
			const uint8_t value = c == mark ? dd_read_u8(&packed) : c;
			if (packed.failed || run > (size_t)C64_SECTOR_SIZE - n)
			{
				return false;
			}
			memset(sector + n, value, run);
			n += run;
		}
		return !r->failed && n == (size_t)C64_SECTOR_SIZE;
	}
	return false;
}

/* Reads a part whole, into the image where there is one, and says which it is. */
static bool read_zipcode_part(dd_view_u8 file, const c64_disk_geometry* g, dd_slice_u8 image, uint32_t* index)
{
	uint32_t seen[ZIPCODE_PART_TRACKS] = {0};
	zipcode_part part;
	size_t data = 0;
	uint32_t left = 0;
	dd_reader r;

	if (!zipcode_part_of(file, &part, &data))
	{
		return false;
	}
	for (uint32_t track = part.first; track <= part.last; ++track)
	{
		left += c64_sectors_on_track(g, track);
	}
	r = dd_reader_make(c64_view_u8_from(file, data));
	for (; left != 0; --left)
	{
		uint8_t bytes[C64_SECTOR_SIZE];
		const uint8_t head = dd_read_u8(&r);
		const uint32_t sector = dd_read_u8(&r);
		const uint32_t track = head & 0x3Fu;
		size_t offset = 0;
		if (r.failed || track < part.first || track > part.last || !c64_sector_offset(g, track, sector, &offset) ||
		    (seen[track - part.first] & 1u << sector) != 0 || !zipcode_sector(&r, (uint32_t)head >> 6, bytes))
		{
			return false;
		}
		seen[track - part.first] |= 1u << sector;
		if (image.len != 0)
		{
			memcpy(image.p + offset, bytes, sizeof bytes);
		}
	}
	*index = part.index;
	return file.len - data - r.pos < (size_t)ZIPCODE_TRAILER_MAX;
}

bool c64_is_zipcode_part(dd_view_u8 file)
{
	c64_disk_geometry g;
	uint32_t index = 0;
	C64_CHECK(c64_detect_geometry(D64_SIZE, &g));
	return read_zipcode_part(file, &g, dd_slice_u8_make(NULL, 0), &index);
}

static dd_status unpack_zipcode(c64_disk_parts parts, dd_slice_u8 image)
{
	c64_disk_geometry g;
	uint32_t held = 0;

	C64_CHECK(c64_detect_geometry(image.len, &g));
	for (size_t i = 0; i < parts.len; ++i)
	{
		uint32_t index = 0;
		if (!read_zipcode_part(parts.p[i], &g, image, &index))
		{
			return DD_UNSUPPORTED;
		}
		held |= 1u << index;
	}
	return held == (1u << (uint32_t)ZIPCODE_PARTS) - 1 ? DD_OK : DD_TRUNCATED;
}

/* ---- Lynx ----------------------------------------------------------------------------------------------------- */

/* An archive read a file at a time. */
typedef struct lynx_archive
{
	dd_view_u8 file;
	dd_reader entries; /* the directory, from the next file's name to the end of the header's blocks */
	uint32_t files;    /* still to read */
	size_t data;       /* where the next file's bytes lie */
} lynx_archive;

typedef struct lynx_file
{
	uint8_t name[16]; /* padded with $A0 */
	uint8_t type;     /* as a directory holds it */
	dd_view_u8 bytes;
	uint32_t blocks; /* on a disk, at least one */
} lynx_file;

/* Reads up to the next return, which is taken, into the start of out, and its length to *len: the rest of a longer line
   is dropped. */
static bool lynx_line(dd_reader* r, dd_slice_u8 out, size_t* len)
{
	*len = 0;
	while (!r->failed)
	{
		const uint8_t c = dd_read_u8(r);
		if (r->failed)
		{
			break;
		}
		if (c == 0x0D)
		{
			return true;
		}
		if (*len < out.len)
		{
			out.p[(*len)++] = c;
		}
	}
	return false;
}

/* The number a line starts with, among spaces. */
static bool lynx_number(dd_view_u8 line, uint32_t* value)
{
	size_t i = 0;
	bool any = false;
	*value = 0;
	while (i < line.len && line.p[i] == ' ')
	{
		++i;
	}
	for (; i < line.len && line.p[i] >= '0' && line.p[i] <= '9' && *value < 100000; ++i)
	{
		*value = *value * 10 + (uint32_t)(line.p[i] - '0');
		any = true;
	}
	return any && (i == line.len || line.p[i] == ' ');
}

static bool lynx_number_line(dd_reader* r, uint32_t* value)
{
	uint8_t text[16];
	size_t len = 0;
	return lynx_line(r, dd_slice_u8_make(text, sizeof text), &len) && lynx_number(dd_view_u8_make(text, len), value);
}

/* Reads the archive's own lines: the blocks its directory takes and the name of the program that made it, which says
   LYNX, then the count of files. A BASIC program that asks for Lynx may come first. */
static bool lynx_open(dd_view_u8 file, lynx_archive* a)
{
	const size_t head = file.len < (size_t)LYNX_HEADER_MAX ? file.len : (size_t)LYNX_HEADER_MAX;
	uint8_t text[64];
	size_t len = 0;
	size_t start = 0;
	uint32_t blocks = 0;
	size_t header;
	bool named = false;

	if (head >= 4 && file.p[0] == 0x01 && file.p[1] == 0x08)
	{
		start = 4;
		while (start + 3 <= head && (file.p[start] | file.p[start + 1] | file.p[start + 2]) != 0)
		{
			++start;
		}
		start += 3;
	}
	if (start < head && file.p[start] == 0x0D)
	{
		++start;
	}
	if (start >= head)
	{
		return false;
	}
	a->entries = dd_reader_make(c64_view_u8_sub(file, start, head - start));
	if (!lynx_line(&a->entries, dd_slice_u8_make(text, sizeof text), &len) ||
	    !lynx_number(dd_view_u8_make(text, len), &blocks) || blocks == 0)
	{
		return false;
	}
	for (size_t i = 0; i + 4 <= len && !named; ++i)
	{
		named = memcmp(text + i, "LYNX", 4) == 0;
	}
	if (!named || !lynx_number_line(&a->entries, &a->files))
	{
		return false;
	}
	/* The first lines read, the directory runs on through all the header's blocks. */
	start += a->entries.pos;
	header = (size_t)blocks * (size_t)C64_SECTOR_DATA;
	a->file = file;
	a->data = header;
	a->entries = dd_reader_make(c64_view_u8_sub(file, start, (header < file.len ? header : file.len) - start));
	return true;
}

bool c64_is_lynx(dd_view_u8 file)
{
	lynx_archive a;
	return lynx_open(file, &a);
}

/* The next file whose bytes, or some of them, are there; false at the end of the directory or of the archive. */
static bool lynx_next(lynx_archive* a, lynx_file* f)
{
	uint8_t text[8];
	size_t len = 0;
	uint32_t blocks = 0;
	uint32_t last = 0; /* the last block's bytes used, and one */
	size_t size = 0;
	size_t here;

	if (a->files == 0)
	{
		return false;
	}
	--a->files;
	memset(f->name, 0xA0, sizeof f->name);
	if (!lynx_line(&a->entries, dd_slice_u8_make(f->name, sizeof f->name), &len) ||
	    !lynx_number_line(&a->entries, &blocks) || !lynx_line(&a->entries, dd_slice_u8_make(text, sizeof text), &len) ||
	    len == 0)
	{
		return false;
	}
	switch (text[0])
	{
	case 'D': f->type = 0x80; break;
	case 'S': f->type = 0x81; break;
	case 'U': f->type = 0x83; break;
	case 'R':
	{
		uint32_t record = 0;
		f->type = 0x84;
		if (!lynx_number_line(&a->entries, &record))
		{
			return false;
		}
		break;
	}
	default: f->type = 0x82; break;
	}
	if (!lynx_number_line(&a->entries, &last))
	{
		/* Early archives leave out the last file's, which then runs to the archive's end. */
		if (a->files != 0)
		{
			return false;
		}
		last = (uint32_t)C64_SECTOR_DATA + 1;
	}
	if (a->data > a->file.len || (blocks != 0 && a->data == a->file.len))
	{
		return false;
	}
	if (blocks != 0)
	{
		const size_t used = last >= 2 && last <= (uint32_t)C64_SECTOR_DATA + 1 ? last - 1 : (size_t)C64_SECTOR_DATA;
		size = (size_t)(blocks - 1) * (size_t)C64_SECTOR_DATA + used;
	}
	here = a->file.len - a->data;
	f->bytes = c64_view_u8_sub(a->file, a->data, size < here ? size : here);
	f->blocks = f->bytes.len == 0 ? 1
	                              : (uint32_t)((f->bytes.len + (size_t)C64_SECTOR_DATA - 1) / (size_t)C64_SECTOR_DATA);
	a->data += (size_t)blocks * (size_t)C64_SECTOR_DATA;
	return true;
}

/* The size of the disk an archive's files fit. */
static dd_status lynx_disk_size(dd_view_u8 file, size_t* size)
{
	lynx_archive a;
	lynx_file f;
	uint32_t files = 0;
	uint32_t blocks = 0;

	if (!lynx_open(file, &a))
	{
		return DD_UNSUPPORTED;
	}
	while (lynx_next(&a, &f))
	{
		++files;
		blocks += f.blocks;
		if (files > (uint32_t)D81_DIR_ENTRIES || blocks > (uint32_t)D81_DATA_BLOCKS)
		{
			return DD_TOO_LARGE;
		}
	}
	if (files == 0)
	{
		return DD_TRUNCATED;
	}
	*size = files <= (uint32_t)D64_DIR_ENTRIES && blocks <= (uint32_t)D64_DATA_BLOCKS ? D64_SIZE : D81_SIZE;
	return DD_OK;
}

/* A disk being filled: its files take its sectors in order, passing the directory's track. */
typedef struct disk_writer
{
	c64_disk_geometry g;
	dd_slice_u8 image;
	uint32_t directory_track;
	uint32_t directory_sector; /* the directory's sector in use, and its entries */
	uint32_t directory_used;
	uint32_t track; /* the next free sector */
	uint32_t sector;
} disk_writer;

static uint8_t* disk_sector(const disk_writer* w, uint32_t track, uint32_t sector)
{
	size_t offset = 0;
	C64_CHECK(c64_sector_offset(&w->g, track, sector, &offset));
	C64_CHECK(offset <= w->image.len && w->image.len - offset >= C64_SECTOR_SIZE);
	return w->image.p + offset;
}

/* Marks a sector used in the map of free ones: a count and a bit a sector for each track, in 18/0 of a D64 and in 40/1
   and 40/2 of a D81. */
static void disk_use(const disk_writer* w, uint32_t track, uint32_t sector)
{
	const bool d81 = w->g.format == C64_DISK_D81;
	uint8_t* map = d81 ? disk_sector(w, C64_DIR_TRACK_D81, track <= 40 ? 1 : 2) + 0x10 + (size_t)((track - 1) % 40) * 6
	                   : disk_sector(w, C64_DIR_TRACK_D64, 0) + (size_t)track * 4;
	const uint8_t bit = (uint8_t)(1u << (sector & 7));
	C64_CHECK((map[1 + (sector >> 3)] & bit) != 0);
	map[1 + (sector >> 3)] = (uint8_t)(map[1 + (sector >> 3)] & ~bit);
	--map[0];
}

static void disk_free_all(const disk_writer* w)
{
	const bool d81 = w->g.format == C64_DISK_D81;
	for (uint32_t track = 1; track <= w->g.tracks; ++track)
	{
		const uint32_t sectors = c64_sectors_on_track(&w->g, track);
		uint8_t* map = d81 ? disk_sector(w, C64_DIR_TRACK_D81, track <= 40 ? 1 : 2) + 0x10 +
		                         (size_t)((track - 1) % 40) * 6
		                   : disk_sector(w, C64_DIR_TRACK_D64, 0) + (size_t)track * 4;
		map[0] = (uint8_t)sectors;
		for (uint32_t sector = 0; sector < sectors; ++sector)
		{
			map[1 + (sector >> 3)] = (uint8_t)(map[1 + (sector >> 3)] | 1u << (sector & 7));
		}
	}
}

/* Formats the disk, as a drive's NEW does, and opens its directory. */
static void disk_begin(disk_writer* w, dd_slice_u8 image, dd_view_u8 name)
{
	static const uint8_t id[5] = {'L', 'X', 0xA0, '2', 'A'};
	static const uint8_t id_d81[5] = {'L', 'X', 0xA0, '3', 'D'};
	uint8_t* header;

	C64_CHECK(c64_detect_geometry(image.len, &w->g));
	c64_slice_u8_fill(image, 0);
	w->image = image;
	w->track = 1;
	w->sector = 0;
	w->directory_used = 0;
	if (w->g.format == C64_DISK_D81)
	{
		w->directory_track = C64_DIR_TRACK_D81;
		w->directory_sector = 3;
		header = disk_sector(w, C64_DIR_TRACK_D81, 0);
		header[0] = C64_DIR_TRACK_D81;
		header[1] = 3;
		header[2] = 'D';
		memset(header + 4, 0xA0, 25);
		memcpy(header + 4, name.p, name.len);
		memcpy(header + 0x16, id_d81, sizeof id_d81);
		for (uint32_t half = 1; half <= 2; ++half)
		{
			uint8_t* map = disk_sector(w, C64_DIR_TRACK_D81, half);
			map[0] = half == 1 ? C64_DIR_TRACK_D81 : 0;
			map[1] = half == 1 ? 2 : 0xFF;
			map[2] = 'D';
			map[3] = 0xBB;
			map[4] = id_d81[0];
			map[5] = id_d81[1];
			map[6] = 0xC0;
		}
	}
	else
	{
		w->directory_track = C64_DIR_TRACK_D64;
		w->directory_sector = 1;
		header = disk_sector(w, C64_DIR_TRACK_D64, 0);
		header[0] = C64_DIR_TRACK_D64;
		header[1] = 1;
		header[2] = 'A';
		memset(header + 0x90, 0xA0, 27);
		memcpy(header + 0x90, name.p, name.len);
		memcpy(header + 0xA2, id, sizeof id);
	}
	disk_free_all(w);
	for (uint32_t sector = 0; sector <= w->directory_sector; ++sector)
	{
		disk_use(w, w->directory_track, sector);
	}
	disk_sector(w, w->directory_track, w->directory_sector)[1] = 0xFF;
}

/* Moves to the next free sector, which there is: the disk was chosen to hold every file. */
static void disk_advance(disk_writer* w)
{
	if (++w->sector == c64_sectors_on_track(&w->g, w->track))
	{
		w->sector = 0;
		++w->track;
		w->track += w->track == w->directory_track ? 1u : 0u;
	}
}

static void disk_add(disk_writer* w, const lynx_file* f)
{
	uint8_t* entry;
	size_t at = 0;

	if (w->directory_used == 8)
	{
		uint8_t* full = disk_sector(w, w->directory_track, w->directory_sector);
		full[0] = (uint8_t)w->directory_track;
		full[1] = (uint8_t)++w->directory_sector;
		w->directory_used = 0;
		disk_use(w, w->directory_track, w->directory_sector);
		disk_sector(w, w->directory_track, w->directory_sector)[1] = 0xFF;
	}
	entry = disk_sector(w, w->directory_track, w->directory_sector) + (size_t)w->directory_used++ * 32;
	entry[2] = f->type;
	entry[3] = (uint8_t)w->track;
	entry[4] = (uint8_t)w->sector;
	memcpy(entry + 5, f->name, sizeof f->name);
	entry[30] = (uint8_t)(f->blocks & 0xFF);
	entry[31] = (uint8_t)(f->blocks >> 8);
	for (uint32_t block = 0; block < f->blocks; ++block)
	{
		uint8_t* sector = disk_sector(w, w->track, w->sector);
		const size_t left = f->bytes.len - at;
		const size_t take = left < (size_t)C64_SECTOR_DATA ? left : (size_t)C64_SECTOR_DATA;
		disk_use(w, w->track, w->sector);
		disk_advance(w);
		/* A link to the next sector, or none and where the last one's bytes end. */
		sector[0] = block + 1 < f->blocks ? (uint8_t)w->track : 0;
		sector[1] = block + 1 < f->blocks ? (uint8_t)w->sector : (uint8_t)(take + 1);
		if (take != 0)
		{
			memcpy(sector + 2, f->bytes.p + at, take);
		}
		at += take;
	}
}

static dd_status unpack_lynx(dd_view_u8 file, dd_slice_u8 image)
{
	lynx_archive a;
	lynx_file f;
	disk_writer w;
	if (!lynx_open(file, &a))
	{
		return DD_UNSUPPORTED;
	}
	disk_begin(&w, image, dd_view_of("LYNX ARCHIVE", 12));
	while (lynx_next(&a, &f))
	{
		disk_add(&w, &f);
	}
	return DD_OK;
}

/* ---- Unpacking ------------------------------------------------------------------------------------------------ */

dd_status c64_unpacked_disk_size(c64_disk_parts parts, size_t* size)
{
	if (parts.len == 0)
	{
		return DD_TRUNCATED;
	}
	if (parts.len == 1 && c64_is_g64(parts.p[0]))
	{
		*size = D64_42_TRACK_SIZE;
		return DD_OK;
	}
	if (parts.len == 1 && c64_is_lynx(parts.p[0]))
	{
		return lynx_disk_size(parts.p[0], size);
	}
	for (size_t i = 0; i < parts.len; ++i)
	{
		if (!c64_is_zipcode_part(parts.p[i]))
		{
			return DD_UNSUPPORTED;
		}
	}
	*size = D64_SIZE;
	return DD_OK;
}

dd_status c64_unpack_disk(c64_disk_parts parts, dd_slice_u8 out, size_t* written)
{
	size_t size = 0;
	dd_status status = c64_unpacked_disk_size(parts, &size);
	dd_slice_u8 image;
	if (status != DD_OK)
	{
		return status;
	}
	if (out.len < size)
	{
		return DD_TOO_SMALL;
	}
	image = c64_slice_u8_sub(out, 0, size);
	if (c64_is_g64(parts.p[0]))
	{
		status = unpack_g64(parts.p[0], image);
	}
	else if (c64_is_lynx(parts.p[0]))
	{
		status = unpack_lynx(parts.p[0], image);
	}
	else
	{
		status = unpack_zipcode(parts, image);
	}
	if (status == DD_OK)
	{
		*written = size;
	}
	return status;
}
