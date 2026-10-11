/* lib64 by Zac Walker
 *
 * The packed disks and the pulses of a tape: a G64, a Zipcode set and a Lynx archive, each built here from a disk or
 * files that unpacking must give back, and a TAP written as the KERNAL's SAVE writes one, listed, and loaded by the
 * KERNAL's own LOAD from the deck.
 */

#include "c64_test.h"

#include "tap.h"

#include <string.h>

enum
{
	D64_TRACKS = 35,
	SECTOR = 256,
	G64_TRACK_BYTES = 7928,
	G64_SIZE = 12 + 84 * 8 + D64_TRACKS * (2 + G64_TRACK_BYTES),
	UNPACKED_G64_SIZE = 205312,
	D81_SIZE = 819200,
	PART_CAP = 80000,
	/* A tape of the test's: its two blocks, each written twice, of at most this many bytes, 20 pulses a byte. */
	TAPE_CAP = 60000,
	TAPE_LEADER = 3000,
	TAPE_FRAMES = 4000
};

/* ---- Disks ------------------------------------------------------------------------------------------------------ */

static uint32_t sectors_on(uint32_t track)
{
	return track <= 17 ? 21 : track <= 24 ? 19 : track <= 30 ? 18 : 17;
}

/* A disk with a program and, in every other sector, bytes of its own: some plain, some all one byte and some of runs. */
static c64_test_bytes make_disk(dd_test* t)
{
	uint8_t prg[64];
	const size_t len = c64_test_basic_print("UNPACKED OK", dd_slice_u8_make(prg, sizeof prg));
	const c64_test_disk_file file = {"HELLO", {prg, len}};
	const c64_test_disk_files files = {&file, 1};
	c64_test_bytes disk = c64_test_make_d64(t, files);
	size_t at = 21 * (size_t)SECTOR; /* the program is on track 1 */
	if (disk.p == NULL)
	{
		return disk;
	}
	for (uint32_t track = 2; track <= (uint32_t)D64_TRACKS; ++track)
	{
		for (uint32_t sector = 0; sector < sectors_on(track); ++sector, at += SECTOR)
		{
			if (track == 18)
			{
				continue;
			}
			for (size_t i = 0; i < (size_t)SECTOR; ++i)
			{
				const size_t step = sector % 3 == 0 ? 1 : sector % 3 == 1 ? SECTOR : 32;
				disk.p[at + i] = (uint8_t)(i / step * 7 + track + sector);
			}
		}
	}
	return disk;
}

/* The disk made of parts, in memory from the test's allocator; empty, with the status in *status, when it cannot be. */
static c64_test_bytes unpack(dd_test* t, const dd_view_u8* parts, size_t count, dd_status* status)
{
	const c64_disk_parts set = {parts, count};
	c64_test_bytes out = {NULL, 0};
	size_t size = 0;
	size_t written = 0;
	*status = c64_unpacked_disk_size(set, &size);
	if (*status != DD_OK)
	{
		return out;
	}
	out = c64_test_bytes_alloc(t, size);
	if (out.p == NULL)
	{
		*status = DD_NO_MEMORY;
		return out;
	}
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_unpack_disk(set, dd_slice_u8_make(out.p, size - 1), &written));
	*status = c64_unpack_disk(set, dd_slice_u8_make(out.p, size), &written);
	if (*status != DD_OK)
	{
		c64_test_bytes_free(t, &out);
		return out;
	}
	DD_EXPECT_EQ_U64(t, size, written);
	return out;
}

static dd_status unpack_status(dd_test* t, const dd_view_u8* parts, size_t count)
{
	dd_status status = DD_OK;
	c64_test_bytes disk = unpack(t, parts, count, &status);
	c64_test_bytes_free(t, &disk);
	return status;
}

/* A packed file is refused where an image is wanted, and says what it is. */
static void expect_packed(dd_test* t, dd_view_u8 file, c64_media_kind kind)
{
	c64_machine* m = c64_test_machine(t);
	DD_EXPECT_EQ_U64(t, (uint64_t)kind, (uint64_t)c64_identify(file));
	if (m != NULL)
	{
		DD_EXPECT_STATUS(t, DD_UNSUPPORTED, c64_machine_autostart(m, file, dd_view_u8_make(NULL, 0)));
		c64_test_free(t, m);
	}
}

/* ---- G64 ------------------------------------------------------------------------------------------------------ */

/* A track's bits as they are written. */
typedef struct gcr_writer
{
	uint8_t* p;
	size_t bits;
} gcr_writer;

static void gcr_raw(gcr_writer* w, uint8_t byte, size_t count)
{
	for (size_t i = 0; i < count; ++i, w->bits += 8)
	{
		w->p[w->bits >> 3] = (uint8_t)(w->p[w->bits >> 3] | byte >> (w->bits & 7));
		if ((w->bits & 7) != 0)
		{
			w->p[(w->bits >> 3) + 1] = (uint8_t)(byte << (8 - (w->bits & 7)));
		}
	}
}

static void gcr_put(gcr_writer* w, uint8_t byte)
{
	static const uint8_t groups[16] = {0x0A, 0x0B, 0x12, 0x13, 0x0E, 0x0F, 0x16, 0x17,
	                                   0x09, 0x19, 0x1A, 0x1B, 0x0D, 0x1D, 0x1E, 0x15};
	const uint32_t bits = (uint32_t)groups[byte >> 4] << 5 | groups[byte & 15];
	for (uint32_t i = 0; i < 10; ++i, ++w->bits)
	{
		const uint32_t bit = bits >> (9 - i) & 1u;
		w->p[w->bits >> 3] = (uint8_t)(w->p[w->bits >> 3] | bit << (7 - (w->bits & 7)));
	}
}

static void gcr_sector(gcr_writer* w, uint32_t track, uint32_t sector, const uint8_t* data)
{
	const uint8_t header[8] =
		{0x08, (uint8_t)(sector ^ track ^ 'B' ^ 'A'), (uint8_t)sector, (uint8_t)track, 'B', 'A', 0x0F, 0x0F};
	uint8_t sum = 0;
	gcr_raw(w, 0xFF, 5);
	for (size_t i = 0; i < sizeof header; ++i)
	{
		gcr_put(w, header[i]);
	}
	gcr_raw(w, 0x55, 9);
	gcr_raw(w, 0xFF, 5);
	gcr_put(w, 0x07);
	for (size_t i = 0; i < (size_t)SECTOR; ++i)
	{
		gcr_put(w, data[i]);
		sum = (uint8_t)(sum ^ data[i]);
	}
	gcr_put(w, sum);
	gcr_put(w, 0);
	gcr_put(w, 0);
	gcr_raw(w, 0x55, 8);
}

static void put_u32(uint8_t* p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* The disk as a 1541 writes it, each track begun part way through a sector, as a real one's bits are. */
static c64_test_bytes make_g64(dd_test* t, const uint8_t* disk)
{
	c64_test_bytes g64 = c64_test_bytes_alloc(t, G64_SIZE);
	c64_test_bytes line = c64_test_bytes_alloc(t, G64_TRACK_BYTES + 1);
	size_t at = 12 + 84 * 8;
	if (g64.p != NULL && line.p != NULL)
	{
		memcpy(g64.p, "GCR-1541", 8);
		g64.p[9] = 84;
		g64.p[10] = (uint8_t)(G64_TRACK_BYTES & 0xFF);
		g64.p[11] = (uint8_t)(G64_TRACK_BYTES >> 8);
		for (uint32_t track = 1; track <= (uint32_t)D64_TRACKS; ++track, at += 2 + (size_t)G64_TRACK_BYTES)
		{
			const size_t turn = 200 + track * 40;
			gcr_writer w = {line.p, 0};
			memset(line.p, 0, line.len);
			for (uint32_t sector = 0; sector < sectors_on(track); ++sector, disk += SECTOR)
			{
				gcr_sector(&w, track, sector, disk);
			}
			gcr_raw(&w, 0x55, ((size_t)G64_TRACK_BYTES * 8 - w.bits) / 8);
			put_u32(g64.p + 12 + (size_t)(track - 1) * 8, (uint32_t)at);
			g64.p[at] = (uint8_t)(G64_TRACK_BYTES & 0xFF);
			g64.p[at + 1] = (uint8_t)(G64_TRACK_BYTES >> 8);
			memcpy(g64.p + at + 2, line.p + turn, (size_t)G64_TRACK_BYTES - turn);
			memcpy(g64.p + at + 2 + (size_t)G64_TRACK_BYTES - turn, line.p, turn);
		}
	}
	c64_test_bytes_free(t, &line);
	return g64;
}

static void test_g64(dd_test* t)
{
	c64_test_bytes disk = make_disk(t);
	c64_test_bytes g64 = disk.p != NULL ? make_g64(t, disk.p) : disk;
	if (disk.p != NULL && g64.p != NULL)
	{
		dd_view_u8 file = c64_test_bytes_view(g64);
		uint8_t* directory = g64.p + 12 + 17 * 8;
		uint8_t kept[4];
		dd_status status = DD_OK;
		c64_test_bytes made = unpack(t, &file, 1, &status);
		expect_packed(t, file, C64_MEDIA_G64);
		DD_EXPECT_STATUS(t, DD_OK, status);
		if (made.p != NULL && DD_EXPECT_EQ_U64(t, UNPACKED_G64_SIZE, made.len))
		{
			(void)dd_test_expect(t, memcmp(made.p, disk.p, disk.len) == 0,
			                     "a G64's sectors are the disk's, the one its track's end cuts in two as well",
			                     __FILE__, __LINE__);
			(void)dd_test_expect(t, c64_identify(c64_test_bytes_view(made)) == C64_MEDIA_DISK,
			                     "the disk it makes is one lib64 reads", __FILE__, __LINE__);
		}
		c64_test_bytes_free(t, &made);

		/* A track missing leaves its sectors empty; without the directory's there is no disk. */
		memcpy(kept, g64.p + 12 + 34 * 8, sizeof kept);
		memset(g64.p + 12 + 34 * 8, 0, 4);
		DD_EXPECT_STATUS(t, DD_OK, unpack_status(t, &file, 1));
		memcpy(g64.p + 12 + 34 * 8, kept, sizeof kept);
		memset(directory, 0xFF, 4);
		DD_EXPECT_STATUS(t, DD_MALFORMED, unpack_status(t, &file, 1));
		file.len = 100;
		DD_EXPECT_STATUS(t, DD_TRUNCATED, unpack_status(t, &file, 1));
	}
	c64_test_bytes_free(t, &g64);
	c64_test_bytes_free(t, &disk);
}

/* ---- Zipcode -------------------------------------------------------------------------------------------------- */

/* One part of a Zipcode set: its sectors the odd ones after the even, each packed the shortest way. */
static c64_test_bytes make_zipcode_part(dd_test* t, const uint8_t* disk, uint32_t part)
{
	static const uint32_t firsts[5] = {1, 9, 17, 26, 36};
	c64_test_bytes out = c64_test_bytes_alloc(t, PART_CAP);
	uint8_t* p = out.p;
	const uint8_t* track_at = disk;
	if (p == NULL)
	{
		return out;
	}
	*p++ = part == 0 ? 0xFE : 0x00;
	*p++ = part == 0 ? 0x03 : 0x04;
	if (part == 0)
	{
		*p++ = 'A';
		*p++ = 'B';
	}
	for (uint32_t track = 1; track < firsts[part + 1]; ++track)
	{
		const uint32_t count = sectors_on(track);
		for (uint32_t i = 0; track >= firsts[part] && i < count; ++i)
		{
			const uint32_t sector = i < (count + 1) / 2 ? i * 2 : (i - (count + 1) / 2) * 2 + 1;
			const uint8_t* s = track_at + (size_t)sector * SECTOR;
			uint8_t packed[SECTOR];
			size_t len = 0;
			size_t at = 0;
			while (at < (size_t)SECTOR && len + 3 < sizeof packed)
			{
				size_t run = 1;
				while (at + run < (size_t)SECTOR && run < 255 && s[at + run] == s[at])
				{
					++run;
				}
				packed[len++] = 0xFB; /* every byte as a run, its mark none of these sectors' */
				packed[len++] = (uint8_t)run;
				packed[len++] = s[at];
				at += run;
			}
			if (memcmp(s, s + 1, (size_t)SECTOR - 1) == 0)
			{
				*p++ = (uint8_t)(0x40 | track);
				*p++ = (uint8_t)sector;
				*p++ = s[0];
			}
			else if (at == (size_t)SECTOR)
			{
				*p++ = (uint8_t)(0x80 | track);
				*p++ = (uint8_t)sector;
				*p++ = (uint8_t)len;
				*p++ = 0xFB;
				memcpy(p, packed, len);
				p += len;
			}
			else
			{
				*p++ = (uint8_t)track;
				*p++ = (uint8_t)sector;
				memcpy(p, s, SECTOR);
				p += SECTOR;
			}
		}
		track_at += (size_t)count * SECTOR;
	}
	{
		c64_test_bytes cut = c64_test_bytes_copy(t, dd_view_u8_make(out.p, (size_t)(p - out.p)));
		c64_test_bytes_free(t, &out);
		return cut;
	}
}

static void test_zipcode(dd_test* t)
{
	c64_test_bytes disk = make_disk(t);
	c64_test_bytes parts[4];
	dd_view_u8 set[4]; /* in no order */
	memset(parts, 0, sizeof parts);
	for (uint32_t i = 0; i < 4 && disk.p != NULL; ++i)
	{
		parts[i] = make_zipcode_part(t, disk.p, i);
		set[(i * 3 + 1) % 4] = c64_test_bytes_view(parts[i]);
	}
	if (disk.p != NULL && parts[0].p != NULL && parts[1].p != NULL && parts[2].p != NULL && parts[3].p != NULL)
	{
		dd_status status = DD_OK;
		c64_test_bytes made = unpack(t, set, 4, &status);
		dd_view_u8 bad[4];
		for (size_t i = 0; i < 4; ++i)
		{
			expect_packed(t, set[i], C64_MEDIA_ZIPCODE);
		}
		DD_EXPECT_STATUS(t, DD_OK, status);
		(void)dd_test_expect(t, made.p != NULL && made.len == disk.len && memcmp(made.p, disk.p, disk.len) == 0,
		                     "four parts, in any order, are the disk they were made of", __FILE__, __LINE__);
		c64_test_bytes_free(t, &made);

		DD_EXPECT_STATUS(t, DD_TRUNCATED, unpack_status(t, set, 3));
		memcpy(bad, set, sizeof bad);
		bad[2] = bad[1];
		DD_EXPECT_STATUS(t, DD_TRUNCATED, unpack_status(t, bad, 4));
		/* Cut short, or with a sector its tracks do not have, a part is not one: two bytes are too little to tell by. */
		memcpy(bad, set, sizeof bad);
		bad[2].len -= 1;
		DD_EXPECT(t, c64_identify(bad[2]) != C64_MEDIA_ZIPCODE);
		DD_EXPECT_STATUS(t, DD_UNSUPPORTED, unpack_status(t, bad, 4));
		parts[1].p[3] = 40;
		DD_EXPECT(t, c64_identify(c64_test_bytes_view(parts[1])) != C64_MEDIA_ZIPCODE);
	}
	for (size_t i = 0; i < 4; ++i)
	{
		c64_test_bytes_free(t, &parts[i]);
	}
	c64_test_bytes_free(t, &disk);
}

/* ---- Lynx ----------------------------------------------------------------------------------------------------- */

typedef struct lynx_member
{
	const char* name;
	char type;
	uint32_t blocks;
	uint32_t last; /* the last block's bytes, and one */
} lynx_member;

static void put_string(uint8_t** p, const char* text)
{
	const size_t len = strlen(text);
	memcpy(*p, text, len);
	*p += len;
}

static void put_number(uint8_t** p, uint32_t value)
{
	char digits[12];
	size_t at = sizeof digits;
	digits[--at] = 0;
	do
	{
		digits[--at] = (char)('0' + value % 10);
		value /= 10;
	} while (value != 0);
	put_string(p, " ");
	put_string(p, digits + at);
	put_string(p, " \r");
}

/* An archive as Lynx writes one, behind the BASIC program that asks for it: each file's bytes the letter of its name. */
static c64_test_bytes make_lynx(dd_test* t, const lynx_member* files, size_t count)
{
	static const uint8_t stub[] = {0x01, 0x08, 0x0B, 0x08, 0x0A, 0x00, 0x99, '"', 'L', '"', 0x00, 0x00, 0x00, 0x0D};
	const size_t header = 254 * 2;
	size_t blocks = 0;
	c64_test_bytes out;
	uint8_t* p;
	for (size_t i = 0; i < count; ++i)
	{
		blocks += files[i].blocks;
	}
	out = c64_test_bytes_alloc(t, header + blocks * 254);
	if (out.p == NULL)
	{
		return out;
	}
	p = out.p;
	memcpy(p, stub, sizeof stub);
	p += sizeof stub;
	put_string(&p, " 2  *LYNX XV  BY WILL CORLEY\r");
	put_number(&p, (uint32_t)count);
	for (size_t i = 0; i < count; ++i)
	{
		uint8_t name[16];
		memset(name, 0xA0, sizeof name);
		memcpy(name, files[i].name, strlen(files[i].name));
		memcpy(p, name, sizeof name);
		p += sizeof name;
		put_string(&p, "\r");
		put_number(&p, files[i].blocks);
		*p++ = (uint8_t)files[i].type;
		*p++ = '\r';
		put_number(&p, files[i].last);
	}
	p = out.p + header;
	for (size_t i = 0; i < count; ++i)
	{
		memset(p, files[i].name[0], (size_t)files[i].blocks * 254);
		p += (size_t)files[i].blocks * 254;
	}
	return out;
}

static void test_lynx(dd_test* t)
{
	/* A line drawn in the directory, as many archives have, is an entry with nothing in it. */
	static const lynx_member files[] = {{"----------------", 'D', 0, 0}, {"MAIN", 'P', 30, 11}, {"NOTES", 'S', 1, 101}};
	static const struct
	{
		const char* name;
		size_t len;
	} expected[] = {{"MAIN", 29 * 254 + 10}, {"NOTES", 100}};
	c64_test_bytes lynx = make_lynx(t, files, sizeof files / sizeof files[0]);
	dd_view_u8 file = c64_test_bytes_view(lynx);
	c64_test_bytes made;
	dd_status status = DD_OK;
	if (lynx.p == NULL)
	{
		return;
	}
	expect_packed(t, file, C64_MEDIA_LYNX);
	made = unpack(t, &file, 1, &status);
	DD_EXPECT_STATUS(t, DD_OK, status);
	if (made.p != NULL && DD_EXPECT_EQ_U64(t, C64_TEST_D64_SIZE, made.len))
	{
		const dd_view_u8 disk = c64_test_bytes_view(made);
		const c64_disk_directory* d = c64_test_read_disk_directory(t, disk);
		c64_machine* m = c64_test_machine(t);
		if (d != NULL)
		{
			(void)dd_test_expect(t, c64_disk_directory_entries(d).len == 3 && d->free_blocks == 664 - 32,
			                     "the disk lists the archive's files, and the blocks they leave", __FILE__, __LINE__);
			dd_block_free(&d->block, t->alloc);
		}
		for (size_t i = 0; i < sizeof expected / sizeof expected[0]; ++i)
		{
			const c64_test_name name = c64_test_petscii(expected[i].name);
			c64_test_file read = c64_test_read_disk_file(t, disk, c64_test_name_view(&name), C64_MATCH_EXACT);
			(void)dd_test_expect(t,
			                     read.status == DD_OK && read.len == expected[i].len &&
			                         read.p[0] == expected[i].name[0] && read.p[read.len - 1] == expected[i].name[0],
			                     expected[i].name, __FILE__, __LINE__);
			c64_test_file_free(t, &read);
		}
		if (m != NULL)
		{
			(void)dd_test_expect(t, c64_machine_autostart(m, disk, dd_view_u8_make(NULL, 0)) == DD_OK,
			                     "its first program starts, past the line drawn before it", __FILE__, __LINE__);
			c64_test_free(t, m);
		}
		c64_test_bytes_free(t, &made);
	}
	/* A file cut short keeps what is there; an archive cut inside its directory holds nothing. */
	file.len -= 1000;
	DD_EXPECT_STATUS(t, DD_OK, unpack_status(t, &file, 1));
	file.len = 60;
	DD_EXPECT_STATUS(t, DD_TRUNCATED, unpack_status(t, &file, 1));
	c64_test_bytes_free(t, &lynx);
}

/* More than a D64 holds goes on a D81, and more than that nowhere. */
static void test_lynx_sizes(dd_test* t)
{
	static const lynx_member large[] = {{"ALPHA", 'P', 400, 255}, {"BETA", 'P', 400, 255}};
	static const lynx_member too_large[] = {{"ALPHA", 'P', 2000, 255}, {"BETA", 'P', 2000, 255}};
	c64_test_bytes lynx = make_lynx(t, large, 2);
	dd_view_u8 file = c64_test_bytes_view(lynx);
	dd_status status = DD_OK;
	if (lynx.p != NULL)
	{
		c64_test_bytes made = unpack(t, &file, 1, &status);
		DD_EXPECT_STATUS(t, DD_OK, status);
		if (made.p != NULL && DD_EXPECT_EQ_U64(t, D81_SIZE, made.len))
		{
			const c64_test_name name = c64_test_petscii("BETA");
			c64_test_file read = c64_test_read_disk_file(t, c64_test_bytes_view(made), c64_test_name_view(&name),
			                                             C64_MATCH_EXACT);
			DD_EXPECT(t, read.status == DD_OK && read.len == 400 * 254 && read.p[read.len - 1] == 'B');
			c64_test_file_free(t, &read);
		}
		c64_test_bytes_free(t, &made);
		c64_test_bytes_free(t, &lynx);
	}
	lynx = make_lynx(t, too_large, 2);
	file = c64_test_bytes_view(lynx);
	if (lynx.p != NULL)
	{
		DD_EXPECT_STATUS(t, DD_TOO_LARGE, unpack_status(t, &file, 1));
		c64_test_bytes_free(t, &lynx);
	}
}

/* ---- Tapes ---------------------------------------------------------------------------------------------------- */

static void tape_pulses(c64_test_bytes* tap, uint8_t length, size_t count)
{
	memset(tap->p + tap->len, length, count);
	tap->len += count;
}

static void tape_byte(c64_test_bytes* tap, uint8_t byte)
{
	bool odd = true;
	tape_pulses(tap, 0x56, 1);
	tape_pulses(tap, 0x42, 1);
	for (uint32_t i = 0; i < 9; ++i)
	{
		const bool one = i < 8 ? (byte >> i & 1) != 0 : odd;
		odd = odd != (i < 8 && one);
		tape_pulses(tap, one ? 0x42 : 0x30, 1);
		tape_pulses(tap, one ? 0x30 : 0x42, 1);
	}
}

/* A block as SAVE writes one: a leader, then its bytes and their sum twice, each behind a countdown. */
static void tape_block(c64_test_bytes* tap, dd_view_u8 bytes)
{
	tape_pulses(tap, 0x30, TAPE_LEADER);
	for (uint32_t copy = 0; copy < 2; ++copy)
	{
		uint8_t sum = 0;
		for (uint8_t i = 9; i > 0; --i)
		{
			tape_byte(tap, (uint8_t)((copy == 0 ? 0x80 : 0) | i));
		}
		for (size_t i = 0; i < bytes.len; ++i)
		{
			tape_byte(tap, bytes.p[i]);
			sum = (uint8_t)(sum ^ bytes.p[i]);
		}
		tape_byte(tap, sum);
		tape_pulses(tap, 0x56, 1);
		tape_pulses(tap, 0x30, 79);
	}
}

/* A tape of one program that prints TAPE OK, behind half a second of silence, which a version 1 TAP counts in cycles. */
static c64_test_bytes make_tape(dd_test* t)
{
	c64_test_bytes tap = c64_test_bytes_alloc(t, TAPE_CAP);
	c64_test_bytes made = {NULL, 0};
	uint8_t header[192];
	uint8_t prg[64];
	const size_t len = c64_test_basic_print("TAPE OK", dd_slice_u8_make(prg, sizeof prg));
	static const uint8_t silence[4] = {0, 0x20, 0xA1, 0x07};
	if (tap.p == NULL)
	{
		return made;
	}
	memcpy(tap.p, "C64-TAPE-RAW", 12);
	tap.p[12] = 1;
	tap.len = C64_TAP_HEADER_SIZE;
	memcpy(tap.p + tap.len, silence, sizeof silence);
	tap.len += sizeof silence;

	memset(header, ' ', sizeof header);
	header[0] = 1;
	header[1] = prg[0];
	header[2] = prg[1];
	header[3] = (uint8_t)(0x01 + (len - 2));
	header[4] = 0x08;
	memcpy(header + 5, "TEST TAPE", 9);
	tape_block(&tap, dd_view_u8_make(header, sizeof header));
	memcpy(tap.p + tap.len, silence, sizeof silence);
	tap.len += sizeof silence;
	tape_block(&tap, dd_view_u8_make(prg + 2, len - 2));

	made = c64_test_bytes_copy(t, c64_test_bytes_view(tap));
	tap.len = TAPE_CAP;
	c64_test_bytes_free(t, &tap);
	return made;
}

static const c64_listing* list_tape(dd_test* t, dd_view_u8 tape, dd_status* status)
{
	const c64_listing* out = NULL;
	dd_arena scratch;
	dd_pack pack = dd_pack_alloc(t->alloc);
	dd_arena_init_growable(&scratch, t->alloc, 0);
	*status = c64_list_media(tape, &scratch, &pack, &out);
	dd_arena_free(&scratch);
	return out;
}

/* A tape lists as one row, which starts it, by the name of the file the KERNAL finds first. */
static void test_tape_listing(dd_test* t)
{
	c64_test_bytes tape = make_tape(t);
	dd_view_u8 file = c64_test_bytes_view(tape);
	dd_status status = DD_OK;
	const c64_listing* l;
	if (tape.p == NULL)
	{
		return;
	}
	DD_EXPECT_EQ_U64(t, C64_MEDIA_TAP, (uint64_t)c64_identify(file));
	for (uint32_t pass = 0; pass < 2; ++pass)
	{
		l = list_tape(t, file, &status);
		if (DD_EXPECT_OK(t, status))
		{
			const c64_listing_row_list rows = c64_listing_rows(l);
			(void)dd_test_expect(t,
			                     c64_test_string_is(c64_listing_title(l), pass == 0 ? "TEST TAPE" : "") &&
			                         c64_listing_kind(l) == C64_MEDIA_TAP,
			                     pass == 0 ? "a tape's title is its first file's name"
			                               : "one without a header has none",
			                     __FILE__, __LINE__);
			DD_EXPECT(t, rows.len == 1 && rows.p[0].runs != 0 && c64_listing_row_name(l, &rows.p[0]).len == 0);
			dd_block_free(&l->block, t->alloc);
		}
		/* Then without its header block: the leader and the data alone. */
		memset(tape.p + C64_TAP_HEADER_SIZE + 4, 0x30, tape.len / 2);
	}
	tape.p[12] = 2;
	DD_EXPECT(t, list_tape(t, file, &status) == NULL && status == DD_UNSUPPORTED);
	tape.p[12] = 1;
	file.len = C64_TAP_HEADER_SIZE;
	DD_EXPECT(t, list_tape(t, file, &status) == NULL && status == DD_TRUNCATED);
	c64_test_bytes_free(t, &tape);
}

/* A zero length byte: in version 0 a pause of no known length, in version 1 its cycles in the three bytes after it. */
static void test_tape_gaps(dd_test* t)
{
	uint8_t tap[26] = "C64-TAPE-RAW";
	const dd_view_u8 file = {tap, sizeof tap};
	uint64_t pos = C64_TAP_HEADER_SIZE;
	int32_t cycles = 0;
	tap[21] = 0x34;
	tap[22] = 0x12;
	tap[24] = 0x30;
	DD_EXPECT(t, c64_tap_pulse(file, &pos, &cycles) && cycles == 20000 && pos == 21);
	pos = C64_TAP_HEADER_SIZE;
	tap[12] = 1;
	DD_EXPECT(t, c64_tap_pulse(file, &pos, &cycles) && cycles == 0x1234 && pos == 24);
	DD_EXPECT(t, c64_tap_pulse(file, &pos, &cycles) && cycles == 0x30 * 8);
	DD_EXPECT(t, !c64_tap_pulse(file, &pos, &cycles)); /* a pause cut short */
	DD_EXPECT(t, !c64_tap_pulse(file, &pos, &cycles));
}

/* The KERNAL loads the tape from the deck and the program runs. A snapshot made half way through the tape goes on from
   there in another machine that holds it. */
static void test_tape_autostart(dd_test* t)
{
	c64_test_bytes tape = make_tape(t);
	c64_machine* m = c64_test_machine(t);
	c64_machine* other = c64_test_machine(t);
	c64_test_bytes saved = c64_test_bytes_alloc(t, m != NULL ? c64_machine_snapshot_size(m) : 0);
	const dd_view_u8 none = {NULL, 0};
	size_t written = 0;
	int32_t frames = 0;
	if (tape.p != NULL && m != NULL && other != NULL && saved.p != NULL &&
	    DD_EXPECT_OK(t, c64_machine_autostart(m, c64_test_bytes_view(tape), none)))
	{
		(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "FOUND TEST TAPE", TAPE_FRAMES * 19656),
		                     "the KERNAL finds the tape's file", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_machine_autostarting(m), "the tape is still loading", __FILE__, __LINE__);
		DD_EXPECT_OK(t, c64_machine_save(m, dd_slice_u8_make(saved.p, saved.len), &written));
		DD_EXPECT_STATUS(t, DD_CHANGED, c64_machine_restore(other, c64_test_bytes_view(saved)));
		DD_EXPECT_OK(t, c64_machine_autostart(other, c64_test_bytes_view(tape), none));
		DD_EXPECT_OK(t, c64_machine_restore(other, c64_test_bytes_view(saved)));
		for (; frames < TAPE_FRAMES && c64_machine_autostarting(other); ++frames)
		{
			c64_machine_exec_frame(other);
		}
		(void)dd_test_expect(t, c64_test_run_until_screen_contains(other, "TAPE OK", C64_TEST_COMMAND_CYCLE_LIMIT),
		                     "the program the tape holds runs, loaded from the snapshot on", __FILE__, __LINE__);
		DD_EXPECT(t, !c64_machine_autostarting(other));
	}
	c64_test_free(t, m);
	c64_test_free(t, other);
	c64_test_bytes_free(t, &saved);
	c64_test_bytes_free(t, &tape);
}

static const dd_test_case cases[] = {
	{"g64", test_g64},
	{"zipcode", test_zipcode},
	{"lynx", test_lynx},
	{"lynx_sizes", test_lynx_sizes},
	{"tape_listing", test_tape_listing},
	{"tape_gaps", test_tape_gaps},
	{"tape_autostart", test_tape_autostart},
};

const dd_test_suite c64_formats_suite = {"formats", cases, sizeof cases / sizeof cases[0]};
