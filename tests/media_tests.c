/* lib64 by Zac Walker
 *
 * Media as files and as the machine holds them: a disk's directory and files, device 8 serving the KERNAL's LOAD,
 * autostarting disks and programs, T64 tapes, telling media apart, media held together and given back, typing's limit,
 * and snapshots of a machine that holds media.
 */

#include "c64_test.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	D71_SIZE = 349696,
	D81_SIZE = 819200
};

static uint16_t load_address(dd_view_u8 prg)
{
	return prg.len >= 2 ? (uint16_t)(prg.p[0] | (uint32_t)prg.p[1] << 8) : 0;
}

static bool recognizes_empty_disk(dd_test* t, size_t size, c64_disk_format expected)
{
	c64_test_bytes image = c64_test_bytes_alloc(t, size);
	const c64_disk_directory* directory;
	bool recognised;
	if (image.p == NULL)
	{
		return false;
	}
	directory = c64_test_read_disk_directory(t, c64_test_bytes_view(image));
	recognised = directory != NULL && directory->format == (uint32_t)expected;
	if (directory != NULL)
	{
		dd_block_free(&directory->block, t->alloc);
	}
	c64_test_bytes_free(t, &image);
	return recognised;
}

static void test_disk_directory(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_disk_directory* disk = c64_test_read_disk_directory(t, d64);
	(void)dd_test_expect(t, disk != NULL, "lists 1942.d64 directory", __FILE__, __LINE__);
	if (disk != NULL)
	{
		const c64_disk_entry_list entries = c64_disk_directory_entries(disk);
		char note[96];
		(void)dd_test_expect(t, disk->format == (uint32_t)C64_DISK_D64, "detects D64 format", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_test_string_is(dd_block_string(&disk->block, disk->name), "1986 ELITE"),
		                     "reads D64 disk name", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_test_has_entry_starting_with(disk, "1942"), "finds 1942 program on disk", __FILE__,
		                     __LINE__);
		(void)dd_test_expect(t, disk->free_blocks > 0 && disk->free_blocks < 664, "counts free blocks from the BAM",
		                     __FILE__, __LINE__);
		(void)snprintf(note, sizeof note, "1942.d64: %zu entries, %" PRIu32 " blocks free", entries.len,
		               (uint32_t)disk->free_blocks);
		dd_test_note(t, note);
		dd_block_free(&disk->block, t->alloc);
	}
	(void)dd_test_expect(t, recognizes_empty_disk(t, D71_SIZE, C64_DISK_D71), "detects D71 format", __FILE__, __LINE__);
	(void)dd_test_expect(t, recognizes_empty_disk(t, D81_SIZE, C64_DISK_D81), "detects D81 format", __FILE__, __LINE__);
	{
		dd_pack pack = dd_pack_alloc(t->alloc);
		const c64_disk_directory* none = NULL;
		DD_EXPECT_STATUS(t, DD_UNSUPPORTED, c64_read_disk_directory(dd_view_u8_make(d64.p, d64.len - 1), &pack, &none));
		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_read_disk_directory(dd_view_u8_make(NULL, 0), &pack, &none));
	}
}

typedef struct disk_ctx
{
	dd_view_u8 image;
	bool tape;
} disk_ctx;

static dd_status make_directory(void* ctx, const dd_allocator* alloc, dd_pack* pack, const dd_block** out)
{
	const disk_ctx* c = (const disk_ctx*)ctx;
	(void)alloc;
	if (c->tape)
	{
		const c64_tape_directory* d = NULL;
		const dd_status status = c64_read_tape_directory(c->image, pack, &d);
		*out = d != NULL ? &d->block : NULL;
		return status;
	}
	{
		const c64_disk_directory* d = NULL;
		const dd_status status = c64_read_disk_directory(c->image, pack, &d);
		*out = d != NULL ? &d->block : NULL;
		return status;
	}
}

/* A disk's directory, each way a caller takes a packed result. */
static void test_disk_directory_packed(dd_test* t)
{
	disk_ctx ctx;
	ctx.image = dd_test_fixture(t, "1942.d64");
	ctx.tape = false;
	c64_test_packed(t, make_directory, &ctx, C64_DISK_DIRECTORY_MAGIC, C64_DISK_DIRECTORY_VERSION);
}

/* The first program off the disk, as LOAD"*",8 takes it, and files by name and pattern. */
static void test_disk_files(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_test_name star = c64_test_petscii("*");
	const c64_test_name prefix = c64_test_petscii("1942*");
	const c64_test_name glob = c64_test_petscii("19?2 D*");
	c64_test_file first = c64_test_read_disk_file(t, d64, c64_test_name_view(&star), C64_MATCH_PATTERN);
	c64_test_file by_name = c64_test_read_disk_file(t, d64, c64_test_name_view(&prefix), C64_MATCH_PATTERN);
	c64_test_file by_glob = c64_test_read_disk_file(t, d64, c64_test_name_view(&glob), C64_MATCH_PATTERN);
	uint8_t small[4];
	size_t size = 0;
	size_t written = 0;
	(void)dd_test_expect(t, first.status == DD_OK && first.len > 2, "extracts first program from 1942.d64", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t,
	                     by_name.status == DD_OK && by_name.len != 0 &&
	                         dd_view_u8_eq(c64_test_file_view(&by_name), c64_test_file_view(&first)),
	                     "extracts disk file by name pattern", __FILE__, __LINE__);
	/* CBM DOS wildcards: '?' matches one character, '*' the rest of the name. */
	(void)dd_test_expect(t,
	                     by_glob.status == DD_OK && by_glob.len != 0 &&
	                         !dd_view_u8_eq(c64_test_file_view(&by_glob), c64_test_file_view(&first)),
	                     "matches a ? wildcard mid-pattern", __FILE__, __LINE__);
	DD_EXPECT_OK(t, c64_disk_file_size(d64, c64_test_name_view(&star), C64_MATCH_PATTERN, &size));
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 c64_read_disk_file(d64, c64_test_name_view(&star), C64_MATCH_PATTERN,
	                                    dd_slice_u8_make(small, sizeof small), &written));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, c64_disk_file_size(d64, c64_test_text("NO SUCH FILE"), C64_MATCH_PATTERN, &size));
	c64_test_file_free(t, &first);
	c64_test_file_free(t, &by_name);
	c64_test_file_free(t, &by_glob);
}

static void test_device_8(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	(void)dd_test_expect(t, c64_machine_insert_disk(m, d64) == DD_OK, "inserts a disk image into device 8", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, c64_machine_has_disk(m), "reports the drive as loaded", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_machine_insert_disk(m, prg) == DD_UNSUPPORTED,
	                     "rejects a non-disk image as unrecognised", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_machine_has_disk(m) && m->media[C64_MEDIUM_DISK].p == d64.p,
	                     "a refused image leaves the disk the drive holds, in place", __FILE__, __LINE__);
	c64_machine_eject_disk(m);
	(void)dd_test_expect(t, !c64_machine_has_disk(m), "reports the drive as empty after eject", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A machine with the disk in device 8, booted to READY. */
static c64_machine* machine_with_disk(dd_test* t, dd_view_u8 d64)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return NULL;
	}
	(void)c64_machine_insert_disk(m, d64);
	(void)c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT);
	return m;
}

/* A machine-code routine calling SETNAM, SETLFS and LOAD gets the documented results back: carry clear, X and Y the
   end address plus one, and the file in RAM. */
static void test_kernal_load(dd_test* t)
{
	static const char name[] = "1942 D*";
	static const uint8_t routine[] = {
		0xA9, (uint8_t)(sizeof name - 1), /* LDA #len */
		0xA2, 0x00,
		0xA0, 0xC1, /* LDX, LDY: $C100 */
		0x20, 0xBD,
		0xFF, /* JSR SETNAM */
		0xA9, 0x01,
		0xA2, 0x08,
		0xA0, 0x01, /* file 1, device 8, secondary 1 */
		0x20, 0xBA,
		0xFF,       /* JSR SETLFS */
		0xA9, 0x00, /* LDA #0: load, not verify */
		0x20, 0xD5,
		0xFF, /* JSR LOAD */
		0x08, /* PHP */
		0x86, 0xFB,
		0x84, 0xFC, /* STX $FB, STY $FC: the end address */
		0x68, 0x85,
		0xFD, /* PLA, STA $FD: the flags */
		0x60, /* RTS */
	};
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_test_name petscii = c64_test_petscii(name);
	c64_test_file expected = c64_test_read_disk_file(t, d64, c64_test_name_view(&petscii), C64_MATCH_PATTERN);
	c64_machine* m = c64_test_machine(t);
	if (m != NULL && expected.status == DD_OK && expected.len > 2)
	{
		uint16_t load;
		uint16_t end;
		(void)c64_machine_insert_disk(m, d64);
		(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT),
		                     "boots with a disk inserted", __FILE__, __LINE__);
		memcpy(m->st.RAM + 0xC100, name, sizeof name - 1);
		memcpy(m->st.RAM + 0xC000, routine, sizeof routine);
		c64_test_type_line(m, "SYS 49152");
		c64_machine_exec(m, C64_TEST_COMMAND_CYCLE_LIMIT);
		load = load_address(c64_test_file_view(&expected));
		end = (uint16_t)(m->st.RAM[0xFB] | (uint32_t)m->st.RAM[0xFC] << 8);
		(void)dd_test_expect(t, expected.len > 2, "reads the file the routine asks for", __FILE__, __LINE__);
		(void)dd_test_expect(t, (m->st.RAM[0xFD] & C64_FLAG_CARRY) == 0, "kernal LOAD reports success", __FILE__,
		                     __LINE__);
		(void)dd_test_expect(t, end == (uint16_t)(load + expected.len - 2),
		                     "kernal LOAD returns the end address in X/Y", __FILE__, __LINE__);
		(void)dd_test_expect(t, memcmp(expected.p + 2, m->st.RAM + load, expected.len - 2) == 0,
		                     "kernal LOAD copies the file into RAM", __FILE__, __LINE__);
	}
	else
	{
		(void)dd_test_expect(t, false, "reads the file the routine asks for", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_file_free(t, &expected);
}

/* LOAD"$",8 makes a listable BASIC program, and a missing file comes back through the KERNAL's error path. */
static void test_load_directory_and_missing(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	c64_machine* dir = machine_with_disk(t, d64);
	c64_machine* missing;
	if (dir == NULL)
	{
		return;
	}
	c64_test_type_line(dir, "LOAD\"$\",8");
	c64_machine_exec(dir, C64_TEST_COMMAND_CYCLE_LIMIT);
	c64_test_type_line(dir, "LIST");
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(dir, "1986 ELITE", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "LOAD\"$\",8 lists the disk directory", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(dir, "BLOCKS FREE", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "directory listing ends with the free block count", __FILE__, __LINE__);
	c64_test_free(t, dir);

	missing = machine_with_disk(t, d64);
	if (missing == NULL)
	{
		return;
	}
	c64_test_type_line(missing, "LOAD\"NOSUCHFILE\",8");
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(missing, "FILE NOT FOUND", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "a missing file reports FILE NOT FOUND", __FILE__, __LINE__);
	c64_test_free(t, missing);
}

/* A relocating load, without ",1", leaves BASIC's start of variables at the end address, and a device the machine does
   not model falls through to the ROM. */
static void test_relocating_load(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_test_name petscii = c64_test_petscii("1942 D*");
	c64_test_file expected = c64_test_read_disk_file(t, d64, c64_test_name_view(&petscii), C64_MATCH_PATTERN);
	c64_machine* m = machine_with_disk(t, d64);
	c64_machine* other;
	if (m != NULL && expected.len > 2)
	{
		const uint16_t end = (uint16_t)(0x0801 + expected.len - 2);
		uint16_t vars;
		c64_test_type_line(m, "LOAD\"1942 D*\",8");
		c64_machine_exec(m, C64_TEST_COMMAND_CYCLE_LIMIT);
		vars = (uint16_t)(m->st.RAM[0x2D] | (uint32_t)m->st.RAM[0x2E] << 8);
		(void)dd_test_expect(t, vars == end, "a relocating load leaves BASIC's start-of-variables at the end address",
		                     __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_file_free(t, &expected);

	other = machine_with_disk(t, d64);
	if (other == NULL)
	{
		return;
	}
	c64_test_type_line(other, "LOAD\"1942 D*\",9");
	(void)dd_test_expect(t,
	                     c64_test_run_until_screen_contains(other, "DEVICE NOT PRESENT", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "a load from a device we do not model falls through to the ROM", __FILE__, __LINE__);
	c64_test_free(t, other);
}

/* The directory lists DEL entries, as a drive does, with each name's bytes. */
static void test_del_entries_and_names(dd_test* t)
{
	static const uint8_t first_name[] = {'1', '9', '4', '2', ' ', '+', '8', 'D',
	                                     'F', 'H', ' ', ' ', '[', 'N', '0', ']'};
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_disk_directory* dir = c64_test_read_disk_directory(t, d64);
	c64_disk_entry_list entries = {NULL, 0};
	bool lists_del = false;
	if (dir != NULL)
	{
		entries = c64_disk_directory_entries(dir);
	}
	for (size_t i = 0; i < entries.len; ++i)
	{
		lists_del = lists_del ||
		            (entries.p[i].type == 0x80 && c64_test_string_is(c64_disk_entry_type_name(&entries.p[i]), "DEL"));
	}
	(void)dd_test_expect(t, lists_del, "the directory lists DEL entries as a drive does", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     entries.len != 0 && dd_view_u8_eq(dd_block_bytes(&dir->block, entries.p[0].name),
	                                                       dd_view_of(first_name, sizeof first_name)),
	                     "a directory entry carries its PETSCII name without the padding", __FILE__, __LINE__);
	if (dir != NULL)
	{
		dd_block_free(&dir->block, t->alloc);
	}
}

/* Autostarting a disk types LOAD"name",8,1 and RUN as a user would. */
static void test_autostart_disk(dd_test* t)
{
	static const uint8_t nope[] = {'N', 'O', 'P', 'E'};
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const c64_test_name petscii = c64_test_petscii("1942 D*");
	const c64_disk_directory* dir = c64_test_read_disk_directory(t, d64);
	c64_test_file expected = c64_test_read_disk_file(t, d64, c64_test_name_view(&petscii), C64_MATCH_PATTERN);
	c64_test_file first_file = c64_test_read_disk_file(t, d64, dd_view_u8_make(NULL, 0), C64_MATCH_PATTERN);
	c64_machine* m = c64_test_machine(t);
	c64_machine* untouched = c64_test_machine(t);
	c64_machine* first_program = c64_test_machine(t);
	c64_disk_entry_list entries = {NULL, 0};
	if (dir != NULL)
	{
		entries = c64_disk_directory_entries(dir);
	}
	if (m != NULL && untouched != NULL && first_program != NULL && entries.len > 1 && expected.len > 66 &&
	    first_file.len > 66)
	{
		/* "1942 DOCS   [N0]" */
		const dd_view_u8 docs_name = dd_block_bytes(&dir->block, entries.p[1].name);
		const bool started = c64_machine_autostart_disk(m, d64, docs_name) == DD_OK;
		const uint16_t load = load_address(c64_test_file_view(&expected));
		const uint16_t first_load = load_address(c64_test_file_view(&first_file));
		int32_t frames = 0;
		bool ran = false;
		bool started_first;
		char note[64];
		while (c64_machine_autostarting(m) && frames < 1000)
		{
			c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
			++frames;
		}
		(void)snprintf(note, sizeof note, "autostart took %" PRId32 " frames", frames);
		dd_test_note(t, note);
		(void)dd_test_expect(t, started && frames < 400, "an autostart is over within a few seconds of emulated time",
		                     __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_test_screen_contains(m, "LOAD\"1942 DOCS   "),
		                     "an autostart types the LOAD a user would", __FILE__, __LINE__);
		(void)dd_test_expect(t, memcmp(expected.p + 2, m->st.RAM + load, 64) == 0,
		                     "an autostart loads the file it names", __FILE__, __LINE__);
		for (int i = 0; i < 50 && !ran; ++i)
		{
			ran = c64_test_screen_contains(m, "RUN");
			c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
		}
		(void)dd_test_expect(t, ran, "an autostart runs a BASIC program with RUN", __FILE__, __LINE__);

		(void)dd_test_expect(t,
		                     c64_machine_autostart_disk(untouched, d64, dd_view_u8_make(nope, sizeof nope)) ==
		                             DD_NOT_FOUND &&
		                         !c64_machine_has_disk(untouched),
		                     "an autostart of a file the disk does not hold leaves the machine alone", __FILE__,
		                     __LINE__);

		/* With no name, the first program, as LOAD"*",8,1 loads it. */
		started_first = c64_machine_autostart_disk(first_program, d64, dd_view_u8_make(NULL, 0)) == DD_OK;
		for (int i = 0; c64_machine_autostarting(first_program) && i < 1000; ++i)
		{
			c64_machine_exec(first_program, C64_PAL_CYCLES_PER_FRAME);
		}
		(void)dd_test_expect(t,
		                     started_first && c64_test_screen_contains(first_program, "LOAD\"*\",8,1") &&
		                         memcmp(first_file.p + 2, first_program->st.RAM + first_load, 64) == 0,
		                     "an autostart with no name loads the disk's first program", __FILE__, __LINE__);
	}
	else
	{
		(void)dd_test_expect(t, false, "an autostart is over within a few seconds of emulated time", __FILE__,
		                     __LINE__);
	}
	c64_test_free(t, m);
	c64_test_free(t, untouched);
	c64_test_free(t, first_program);
	c64_test_file_free(t, &expected);
	c64_test_file_free(t, &first_file);
	if (dir != NULL)
	{
		dd_block_free(&dir->block, t->alloc);
	}
}

/* Whether autostarting name starts THE NAMED FILE, and not THE FIRST FILE. */
static bool starts_named(dd_test* t, dd_view_u8 d64, const char* name)
{
	const c64_test_name petscii = c64_test_petscii(name);
	c64_machine* m = c64_test_machine(t);
	bool named = false;
	if (m == NULL)
	{
		return false;
	}
	if (c64_machine_autostart_disk(m, d64, c64_test_name_view(&petscii)) == DD_OK)
	{
		for (int frames = 0; c64_machine_autostarting(m) && frames < 1000; ++frames)
		{
			c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
		}
		named = c64_test_run_until_screen_contains(m, "THE NAMED FILE", C64_TEST_COMMAND_CYCLE_LIMIT) &&
		        !c64_test_screen_contains(m, "THE FIRST FILE");
	}
	c64_test_free(t, m);
	return named;
}

/* An autostart starts the entry it names, though a drive takes the name it types as a pattern: '*' matches the rest of
   any name, and '?' - typed for what cannot be typed between quotes, such as a comma - any one character. */
static void test_autostart_names_its_entry(dd_test* t)
{
	uint8_t first[64];
	uint8_t named[64];
	const size_t first_len = c64_test_basic_print("THE FIRST FILE", dd_slice_u8_make(first, sizeof first));
	const size_t named_len = c64_test_basic_print("THE NAMED FILE", dd_slice_u8_make(named, sizeof named));
	const c64_test_disk_file star_files[] = {{"GAME", {first, first_len}}, {"*INTRO*", {named, named_len}}};
	const c64_test_disk_file comma_files[] = {{"GAMEX2", {first, first_len}}, {"GAME,2", {named, named_len}}};
	const c64_test_name intro = c64_test_petscii("*INTRO*");
	c64_test_bytes stars = c64_test_make_d64(t, (c64_test_disk_files){star_files, 2});
	c64_test_bytes comma = c64_test_make_d64(t, (c64_test_disk_files){comma_files, 2});
	if (stars.p != NULL && comma.p != NULL)
	{
		c64_test_file as_pattern = c64_test_read_disk_file(t, c64_test_bytes_view(stars), c64_test_name_view(&intro),
		                                                   C64_MATCH_PATTERN);
		c64_test_file as_name = c64_test_read_disk_file(t, c64_test_bytes_view(stars), c64_test_name_view(&intro),
		                                                C64_MATCH_EXACT);
		(void)dd_test_expect(t, dd_view_u8_eq(c64_test_file_view(&as_pattern), dd_view_u8_make(first, first_len)),
		                     "as a pattern, a name holding '*' matches a file listed before it", __FILE__, __LINE__);
		(void)dd_test_expect(t, dd_view_u8_eq(c64_test_file_view(&as_name), dd_view_u8_make(named, named_len)),
		                     "as an entry's name it reads that entry", __FILE__, __LINE__);
		(void)dd_test_expect(t, starts_named(t, c64_test_bytes_view(stars), "*INTRO*"),
		                     "an autostart starts the entry whose name holds '*'", __FILE__, __LINE__);
		(void)dd_test_expect(t, starts_named(t, c64_test_bytes_view(comma), "GAME,2"),
		                     "and the entry whose name cannot be typed", __FILE__, __LINE__);
		c64_test_file_free(t, &as_pattern);
		c64_test_file_free(t, &as_name);
	}
	c64_test_bytes_free(t, &stars);
	c64_test_bytes_free(t, &comma);
}

/* Autostarting a program puts it in memory once BASIC is ready, then runs it; a P00's program too. */
static void test_autostart_prg(dd_test* t)
{
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	c64_machine* m = c64_test_machine(t);
	c64_machine* from_p00 = c64_test_machine(t);
	c64_test_bytes p00 = c64_test_bytes_alloc(t, 26 + prg.len);
	if (m != NULL && from_p00 != NULL && p00.p != NULL)
	{
		const bool started = c64_machine_autostart_prg(m, prg) == DD_OK;
		int32_t frames = 0;
		while (c64_machine_autostarting(m) && frames < 1000)
		{
			c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
			++frames;
		}
		(void)dd_test_expect(t, started && frames < 400, "an autostarted program is placed within a few seconds",
		                     __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "HELLO WORLD", C64_TEST_COMMAND_CYCLE_LIMIT),
		                     "an autostarted program runs", __FILE__, __LINE__);
		(void)dd_test_expect(t, !c64_machine_autostarting(m) && m->st.media[C64_MEDIUM_PROGRAM].len == 0,
		                     "a placed program is no longer held", __FILE__, __LINE__);

		memcpy(p00.p, "C64File", 7);
		memcpy(p00.p + 26, prg.p, prg.len);
		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_autostart_prg(from_p00, dd_view_u8_make(p00.p, 8)));
		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_autostart_prg(from_p00, dd_view_u8_make(p00.p, 28)));
		DD_EXPECT(t, !c64_machine_autostarting(from_p00));
		(void)dd_test_expect(t, c64_machine_autostart_prg(from_p00, c64_test_bytes_view(p00)) == DD_OK,
		                     "an autostart accepts a .p00's program", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_free(t, from_p00);
	c64_test_bytes_free(t, &p00);
}

/* A T64 with one entry, EXAMPLE, its PRG's program at offset 96. */
static c64_test_bytes make_t64(dd_test* t, dd_view_u8 prg)
{
	c64_test_bytes t64 = c64_test_bytes_alloc(t, 64 + 32 + prg.len - 2);
	uint8_t* entry;
	if (t64.p == NULL)
	{
		return t64;
	}
	memcpy(t64.p, "C64S tape image file", 20);
	t64.p[34] = 1; /* room for one entry */
	t64.p[36] = 1; /* one used */
	entry = t64.p + 64;
	entry[0] = 1;    /* a normal tape file */
	entry[1] = 0x82; /* a PRG */
	entry[2] = 0x01;
	entry[3] = 0x08; /* starting at $0801 */
	entry[4] = 0xC6;
	entry[5] = 0xC3; /* a bogus end address, as many archives have */
	entry[8] = 96;   /* the data's offset */
	c64_test_put_text(dd_slice_u8_make(t64.p, t64.len), 64 + 16, "EXAMPLE         ");
	memcpy(t64.p + 96, prg.p + 2, prg.len - 2);
	return t64;
}

/* A T64's files come out in PRG form. */
static void test_t64(dd_test* t)
{
	static const uint8_t stored[] = {'E', 'X', 'A', 'M', 'P', 'L', 'E'};
	static const uint8_t folded[] = {'e', 'x', 'a', 'm', 'p', 'l', 'e'};
	static const uint8_t pattern[] = {'E', 'X', '*'};
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	const c64_test_name lower = c64_test_petscii("example");
	c64_test_bytes t64 = make_t64(t, prg);
	c64_test_bytes two;
	c64_test_bytes none_used;
	const c64_tape_directory* tape;
	if (t64.p == NULL)
	{
		return;
	}
	tape = c64_test_read_tape_directory(t, c64_test_bytes_view(t64));
	if (tape != NULL)
	{
		const c64_tape_entry_list entries = c64_tape_directory_entries(tape);
		(void)dd_test_expect(t,
		                     entries.len == 1 &&
		                         c64_test_string_is(dd_block_string(&tape->block, entries.p[0].filename), "EXAMPLE") &&
		                         entries.p[0].length == prg.len - 2,
		                     "a .t64 lists its files, cut to the data it holds", __FILE__, __LINE__);
		dd_block_free(&tape->block, t->alloc);
	}
	else
	{
		(void)dd_test_expect(t, false, "a .t64 lists its files, cut to the data it holds", __FILE__, __LINE__);
	}
	{
		c64_test_file example = c64_test_read_tape_file(t, c64_test_bytes_view(t64), c64_test_name_view(&lower),
		                                                C64_MATCH_PATTERN);
		c64_test_file by_stored = c64_test_read_tape_file(t, c64_test_bytes_view(t64),
		                                                  dd_view_u8_make(stored, sizeof stored), C64_MATCH_PATTERN);
		c64_test_file by_folded = c64_test_read_tape_file(t, c64_test_bytes_view(t64),
		                                                  dd_view_u8_make(folded, sizeof folded), C64_MATCH_PATTERN);
		c64_test_file exact = c64_test_read_tape_file(t, c64_test_bytes_view(t64),
		                                              dd_view_u8_make(stored, sizeof stored), C64_MATCH_EXACT);
		c64_test_file exact_pattern = c64_test_read_tape_file(t, c64_test_bytes_view(t64),
		                                                      dd_view_u8_make(pattern, sizeof pattern),
		                                                      C64_MATCH_EXACT);
		(void)dd_test_expect(t, example.status == DD_OK && dd_view_u8_eq(c64_test_file_view(&example), prg),
		                     "a .t64 file comes out in PRG form", __FILE__, __LINE__);
		(void)dd_test_expect(t, by_stored.status == DD_OK && dd_view_u8_eq(c64_test_file_view(&by_stored), prg),
		                     "a .t64 file is found by the name it stores", __FILE__, __LINE__);
		(void)dd_test_expect(t, by_folded.status == DD_NOT_FOUND,
		                     "a stored .t64 name is matched byte for byte, with nothing folded", __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     exact.status == DD_OK && dd_view_u8_eq(c64_test_file_view(&exact), prg) &&
		                         exact_pattern.status == DD_NOT_FOUND,
		                     "a .t64 entry is read by the name it stores, in which '*' is not a pattern", __FILE__,
		                     __LINE__);
		c64_test_file_free(t, &example);
		c64_test_file_free(t, &by_stored);
		c64_test_file_free(t, &by_folded);
		c64_test_file_free(t, &exact);
		c64_test_file_free(t, &exact_pattern);
	}

	/* An entry whose data lies outside the archive is listed, as its directory says it is there, but only a file the
	   archive holds is read. */
	two = c64_test_bytes_alloc(t, t64.len + 32);
	if (two.p != NULL)
	{
		uint8_t* gone = two.p + 64;
		const c64_tape_directory* with_gone;
		c64_test_file first_with_data;
		memcpy(two.p, t64.p, 64);
		memcpy(two.p + 96, t64.p + 64, t64.len - 64);
		two.p[34] = 2;
		two.p[36] = 2;
		gone[0] = 1;
		gone[1] = 0x82;
		gone[2] = 0x01;
		gone[3] = 0x08;
		gone[8] = 0xFF;
		gone[9] = 0xFF; /* far past the archive's end */
		c64_test_put_text(dd_slice_u8_make(two.p, two.len), 64 + 16, "GONE            ");
		two.p[96 + 8] = 128; /* EXAMPLE's data, moved along by the entry */
		with_gone = c64_test_read_tape_directory(t, c64_test_bytes_view(two));
		first_with_data = c64_test_read_tape_file(t, c64_test_bytes_view(two), dd_view_u8_make(NULL, 0),
		                                          C64_MATCH_PATTERN);
		(void)dd_test_expect(t,
		                     with_gone != NULL && c64_tape_directory_entries(with_gone).len == 2 &&
		                         c64_tape_directory_entries(with_gone).p[0].length == 0 &&
		                         first_with_data.status == DD_OK &&
		                         dd_view_u8_eq(c64_test_file_view(&first_with_data), prg),
		                     "a .t64 lists an entry with no data, and its first file with data is the first program",
		                     __FILE__, __LINE__);
		if (with_gone != NULL)
		{
			dd_block_free(&with_gone->block, t->alloc);
		}
		c64_test_file_free(t, &first_with_data);
	}
	c64_test_bytes_free(t, &two);

	/* An archive that says it holds nothing still lists its first entry. */
	none_used = c64_test_bytes_copy(t, c64_test_bytes_view(t64));
	if (none_used.p != NULL)
	{
		const c64_tape_directory* first_entry;
		none_used.p[36] = 0;
		first_entry = c64_test_read_tape_directory(t, c64_test_bytes_view(none_used));
		(void)dd_test_expect(t, first_entry != NULL && c64_tape_directory_entries(first_entry).len == 1,
		                     "a .t64 that says it uses no entry lists its first", __FILE__, __LINE__);
		if (first_entry != NULL)
		{
			dd_block_free(&first_entry->block, t->alloc);
		}
	}
	c64_test_bytes_free(t, &none_used);
	c64_test_bytes_free(t, &t64);
}

enum
{
	MANY_TAPE_SLOTS = 65535 /* the most a T64's 16-bit header states */
};

/* Slot k of the archive test_t64_many_slots makes: its data's offset after the directory, one byte before slot k - 1's
   but slot 5's, which shares slot 6's, and the length the archive holds for it. */
static size_t many_slots_offset(size_t k)
{
	return (size_t)MANY_TAPE_SLOTS - 1 - (k == 5 ? 6 : k);
}

static uint32_t many_slots_length(size_t k)
{
	return k == 0 ? 3u : k == 5 || k == 6 ? 2u : 1u;
}

/* A T64 with every slot its header can state in use, each entry's data stored before the previous entry's: each is cut
   where the next by offset begins, in slot order, and the directory and a name that matches nothing take one pass over
   the slots each, not one for every slot. */
static void test_t64_many_slots(dd_test* t)
{
	static const uint8_t last[] = {'L', 'A', 'S', 'T'};
	static const uint8_t missing[] = {'N', 'O', 'P', 'E'};
	const size_t data = 64 + (size_t)MANY_TAPE_SLOTS * 32;
	c64_test_bytes t64 = c64_test_bytes_alloc(t, data + MANY_TAPE_SLOTS + 2);
	const c64_tape_directory* tape;
	size_t size = 0;
	if (t64.p == NULL)
	{
		return;
	}
	memcpy(t64.p, "C64S tape image file", 20);
	memset(t64.p + 34, 0xFF, 4); /* room for 65535 entries, all used */
	for (size_t k = 0; k < MANY_TAPE_SLOTS; ++k)
	{
		uint8_t* entry = t64.p + 64 + k * 32;
		const size_t offset = data + many_slots_offset(k);
		entry[0] = 1;
		entry[1] = 0x82;
		entry[2] = 0x01;
		entry[3] = 0x08; /* $0801 */
		entry[4] = 0x05;
		entry[5] = 0x08; /* to $0805: four bytes, more than any entry holds */
		entry[8] = (uint8_t)offset;
		entry[9] = (uint8_t)(offset >> 8);
		entry[10] = (uint8_t)(offset >> 16);
		entry[11] = (uint8_t)(offset >> 24);
		c64_test_put_text(dd_slice_u8_make(t64.p, t64.len), 64 + k * 32 + 16,
		                  k == MANY_TAPE_SLOTS - 1 ? "LAST            " : "FILE            ");
	}
	tape = c64_test_read_tape_directory(t, c64_test_bytes_view(t64));
	if (tape != NULL)
	{
		const c64_tape_entry_list entries = c64_tape_directory_entries(tape);
		bool cut = entries.len == MANY_TAPE_SLOTS;
		for (size_t k = 0; cut && k < entries.len; ++k)
		{
			const c64_tape_entry* e = &entries.p[k];
			cut = e->offset == data + many_slots_offset(k) && e->length == many_slots_length(k) &&
			      e->start_address == 0x0801 && e->end_address == 0x0805 && e->type == 0x82;
		}
		(void)dd_test_expect(t,
		                     cut &&
		                         c64_test_string_is(dd_block_string(&tape->block, entries.p[entries.len - 1].filename),
		                                            "LAST"),
		                     "a .t64 of 65535 entries lists each in slot order, cut where the next by offset begins",
		                     __FILE__, __LINE__);
		dd_block_free(&tape->block, t->alloc);
	}
	else
	{
		(void)dd_test_expect(t, false,
		                     "a .t64 of 65535 entries lists each in slot order, cut where the next by offset "
		                     "begins",
		                     __FILE__, __LINE__);
	}
	(void)dd_test_expect(t,
	                     c64_tape_file_size(c64_test_bytes_view(t64), dd_view_u8_make(last, sizeof last),
	                                        C64_MATCH_EXACT, &size) == DD_OK &&
	                         size == 3 &&
	                         c64_tape_file_size(c64_test_bytes_view(t64), dd_view_u8_make(missing, sizeof missing),
	                                            C64_MATCH_EXACT, &size) == DD_NOT_FOUND,
	                     "a .t64 of 65535 entries finds its last by name, cut, and a missing name quickly", __FILE__,
	                     __LINE__);
	c64_test_bytes_free(t, &t64);
}

/* A tape's directory, each way a caller takes a packed result. */
static void test_tape_directory_packed(dd_test* t)
{
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	c64_test_bytes t64 = make_t64(t, prg);
	disk_ctx ctx;
	if (t64.p == NULL)
	{
		return;
	}
	ctx.image = c64_test_bytes_view(t64);
	ctx.tape = true;
	c64_test_packed(t, make_directory, &ctx, C64_TAPE_DIRECTORY_MAGIC, C64_TAPE_DIRECTORY_VERSION);
	c64_test_bytes_free(t, &t64);
}

/* identify tells media apart as the listing and autostart take them. */
static void test_identify(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const dd_view_u8 sid = dd_test_fixture(t, "cybernoid.sid");
	const dd_view_u8 crt = dd_test_fixture(t, "pitfall.crt");
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	uint8_t p00[26];
	uint8_t t64[64];
	uint8_t cassette[64];
	c64_test_bytes unsigned_image = c64_test_bytes_alloc(t, 65539);
	c64_machine* m = c64_test_machine(t);
	memset(p00, 0, sizeof p00);
	c64_test_put_text(dd_slice_u8_make(p00, sizeof p00), 0, "C64File");
	c64_test_put_text(dd_slice_u8_make(p00, sizeof p00), 8,
	                  "my tape game"); /* a P00 whose name says "tape", as a T64's description does */
	memset(t64, 0, sizeof t64);
	c64_test_put_text(dd_slice_u8_make(t64, sizeof t64), 0, "C64S tape image file");
	memcpy(cassette, t64, sizeof t64);
	c64_test_put_text(dd_slice_u8_make(cassette, sizeof cassette), 0, "C64 cassette image  ");
	(void)dd_test_expect(t,
	                     c64_identify(d64) == C64_MEDIA_DISK && c64_identify(sid) == C64_MEDIA_SID &&
	                         c64_identify(crt) == C64_MEDIA_CARTRIDGE &&
	                         c64_identify(dd_view_u8_make(p00, sizeof p00)) == C64_MEDIA_PROGRAM &&
	                         c64_identify(dd_view_u8_make(t64, sizeof t64)) == C64_MEDIA_TAPE &&
	                         c64_identify(prg) == C64_MEDIA_PROGRAM,
	                     "identify tells a disk, tune, cartridge, P00, tape and program apart", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_identify(dd_view_u8_make(cassette, sizeof cassette)) == C64_MEDIA_PROGRAM &&
	                         c64_identify(c64_test_bytes_view(unsigned_image)) == C64_MEDIA_UNKNOWN &&
	                         c64_identify(dd_view_u8_make(NULL, 0)) == C64_MEDIA_UNKNOWN,
	                     "identify takes a small file with no signature for a program, and nothing else", __FILE__,
	                     __LINE__);
	if (m != NULL && unsigned_image.p != NULL)
	{
		const dd_view_u8 signature = dd_view_of("C64 CARTRIDGE   ", 16);
		(void)dd_test_expect(t,
		                     c64_identify(signature) == C64_MEDIA_CARTRIDGE &&
		                         c64_machine_autostart(m, signature, dd_view_u8_make(NULL, 0)) == DD_TRUNCATED,
		                     "a CRT cut short after its signature is a cartridge, and too short to start", __FILE__,
		                     __LINE__);
		(void)dd_test_expect(t,
		                     c64_machine_autostart(m, c64_test_bytes_view(unsigned_image), dd_view_u8_make(NULL, 0)) ==
		                             DD_UNSUPPORTED &&
		                         c64_machine_autostart(m, dd_view_u8_make(NULL, 0), dd_view_u8_make(NULL, 0)) ==
		                             DD_TRUNCATED,
		                     "autostart says why it cannot start a file", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
	c64_test_bytes_free(t, &unsigned_image);
}

/* A cartridge, a disk, a tune and typed text held together, each the caller's bytes in place: ejecting the disk and
   mounting it again leave the tune playing and the cartridge mapping the same ROM. */
static void test_media_held_together(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	const dd_view_u8 sid = dd_test_fixture(t, "cybernoid.sid");
	const dd_view_u8 crt = dd_test_fixture(t, "pitfall.crt");
	const c64_test_name typed = c64_test_petscii("LIST\r");
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	const dd_view_u8 none = {0};
	const dd_view_u8 truncated = dd_view_of("C64File", 8);
	c64_machine* m = c64_test_machine(t);
	uint8_t rom_before;
	if (m == NULL)
	{
		return;
	}
	(void)dd_test_expect(t,
	                     c64_machine_load_crt(m, crt) == DD_OK && c64_machine_insert_disk(m, d64) == DD_OK &&
	                         c64_machine_load_sid(m, sid, 0) == DD_OK &&
	                         c64_machine_type_text(m, c64_test_name_view(&typed)) == DD_OK,
	                     "a cartridge, a disk, a tune and typed text all mounted together", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     m->media[C64_MEDIUM_CART].p == crt.p && m->media[C64_MEDIUM_DISK].p == d64.p &&
	                         m->media[C64_MEDIUM_TUNE].p == sid.p,
	                     "the machine reads each medium in place, the caller's bytes", __FILE__, __LINE__);
	rom_before = c64_state_ram_read(&m->st, 0x8000);
	c64_machine_eject_disk(m);
	(void)dd_test_expect(t,
	                     !c64_machine_has_disk(m) && c64_machine_sid_player_active(m) &&
	                         c64_state_ram_read(&m->st, 0x8000) == rom_before,
	                     "the tune still plays and the cartridge still maps the same ROM", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_machine_insert_disk(m, d64) == DD_OK && c64_machine_has_disk(m),
	                     "mounting the disk again leaves the others as they were", __FILE__, __LINE__);
	DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_autostart_basic(m, truncated, none));
	DD_EXPECT(t, m->media[C64_MEDIUM_CART].p == crt.p && c64_machine_sid_player_active(m));
	DD_EXPECT_OK(t, c64_machine_autostart_basic(m, prg, none));
	DD_EXPECT(t, c64_machine_has_disk(m) && !c64_machine_sid_player_active(m));
	(void)dd_test_expect(t, m->media[C64_MEDIUM_CART].len == 0 && m->st.media[C64_MEDIUM_CART].len == 0,
	                     "starting a valid BASIC-bound program ejects the cartridge", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* Typing waits in a buffer of its own, and refuses what would run it past its capacity. */
static void test_typing_limit(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_test_bytes text = c64_test_bytes_alloc(t, C64_TYPING_CAPACITY);
	if (m != NULL && text.p != NULL)
	{
		memset(text.p, 'A', text.len);
		DD_EXPECT_OK(t, c64_machine_type_text(m, dd_view_u8_make(text.p, text.len - 1)));
		DD_EXPECT_STATUS(t, DD_LIMIT, c64_machine_type_text(m, dd_view_u8_make(text.p, 2)));
		DD_EXPECT_EQ_U64(t, C64_TYPING_CAPACITY - 1, m->st.typing_len);
		DD_EXPECT_OK(t, c64_machine_type_text(m, dd_view_u8_make(text.p, 1)));
		DD_EXPECT_EQ_U64(t, C64_TYPING_CAPACITY, m->st.typing_len);
		c64_machine_reset(m);
		DD_EXPECT_EQ_U64(t, 0, m->st.typing_len);
	}
	c64_test_free(t, m);
	c64_test_bytes_free(t, &text);
}

/* A snapshot carries a fingerprint of each medium, not its bytes: it restores only into a machine that holds the same
   media, and a restore that fails changes nothing. */
static void snapshot_with_media(dd_test* t, c64_machine* from, c64_machine* to, c64_machine* other, dd_view_u8 d64,
                                c64_test_bytes changed, c64_test_bytes same)
{
	const c64_test_name typed = c64_test_petscii("LIST\r");
	c64_test_bytes saved;
	c64_test_bytes again;
	size_t written = 0;
	(void)dd_test_expect(t,
	                     c64_machine_insert_disk(from, d64) == DD_OK &&
	                         c64_machine_type_text(from, c64_test_name_view(&typed)) == DD_OK,
	                     "a machine with a disk and typed text to save", __FILE__, __LINE__);
	saved = c64_test_bytes_alloc(t, c64_machine_snapshot_size(from));
	again = c64_test_bytes_alloc(t, c64_machine_snapshot_size(from));
	if (saved.p != NULL && again.p != NULL)
	{
		DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_machine_save(from, dd_slice_u8_make(saved.p, saved.len - 1), &written));
		DD_EXPECT_EQ_U64(t, 0, written);
		DD_EXPECT_OK(t, c64_machine_save(from, dd_slice_u8_make(saved.p, saved.len), &written));
		DD_EXPECT_EQ_U64(t, saved.len, written);
		(void)dd_test_expect(t, saved.len == c64_machine_snapshot_size(to),
		                     "a snapshot holds the media's fingerprints, not their bytes: it is the size of one of a "
		                     "machine holding none",
		                     __FILE__, __LINE__);

		(void)dd_test_expect(t,
		                     c64_machine_restore(to, c64_test_bytes_view(saved)) == DD_CHANGED &&
		                         !c64_machine_has_disk(to),
		                     "a restore into a machine without the snapshot's disk is refused, and changes nothing",
		                     __FILE__, __LINE__);
		changed.p[changed.len / 2] ^= 0xFF;
		DD_EXPECT_OK(t, c64_machine_insert_disk(to, c64_test_bytes_view(changed)));
		(void)dd_test_expect(t, c64_machine_restore(to, c64_test_bytes_view(saved)) == DD_CHANGED,
		                     "nor is one into a machine holding another disk", __FILE__, __LINE__);
		DD_EXPECT_OK(t, c64_machine_insert_disk(to, c64_test_bytes_view(same)));
		(void)dd_test_expect(t, c64_machine_restore(to, c64_test_bytes_view(saved)) == DD_OK,
		                     "a machine holding the same disk, byte for byte, takes the snapshot", __FILE__, __LINE__);
		DD_EXPECT_OK(t, c64_machine_save(to, dd_slice_u8_make(again.p, again.len), &written));
		(void)dd_test_expect(t, memcmp(again.p, saved.p, saved.len) == 0, "and saves back to the same bytes", __FILE__,
		                     __LINE__);

		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_restore(to, dd_view_u8_make(saved.p, saved.len - 1)));
		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_restore(to, dd_view_u8_make(saved.p, 0)));
		DD_EXPECT_STATUS(t, DD_MALFORMED, c64_machine_restore(other, c64_test_bytes_view(saved)));
		again.p[0] ^= 0xFF;
		DD_EXPECT_STATUS(t, DD_UNSUPPORTED, c64_machine_restore(to, c64_test_bytes_view(again)));
	}
	c64_test_bytes_free(t, &saved);
	c64_test_bytes_free(t, &again);
}

static void test_snapshot_with_media(dd_test* t)
{
	const dd_view_u8 d64 = dd_test_fixture(t, "1942.d64");
	c64_config other_config = c64_test_config();
	c64_machine* from = c64_test_machine(t);
	c64_machine* to = c64_test_machine(t);
	c64_machine* other;
	c64_test_bytes changed = c64_test_bytes_copy(t, d64);
	c64_test_bytes same = c64_test_bytes_copy(t, d64);
	other_config.trace_capacity = C64_TRACE_MIN_CAPACITY;
	other = c64_test_machine_with(t, &other_config);
	if (from != NULL && to != NULL && other != NULL && changed.p != NULL && same.p != NULL)
	{
		snapshot_with_media(t, from, to, other, d64, changed, same);
	}
	c64_test_free(t, from);
	c64_test_free(t, to);
	c64_test_free(t, other);
	c64_test_bytes_free(t, &changed);
	c64_test_bytes_free(t, &same);
}

/* One corruption of a snapshot's state: len bytes at off in it, filled with fill. */
typedef struct state_corruption
{
	size_t off;
	size_t len;
	uint8_t fill;
	const char* what;
} state_corruption;

static const state_corruption corruptions[] = {
	{offsetof(c64_machine_state, cpu_halted), 1, 2, "a bool of the machine's that is neither true nor false"},
	{offsetof(c64_machine_state, cia2) + offsetof(c64_cia, tod_running), 1, 0xFF, "or of a CIA's"},
	{offsetof(c64_machine_state, vic) + offsetof(c64_vic, display), 1, 2, "or of the VIC-II's"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, filter) + offsetof(c64_filter, enabled), 1, 2,
     "or of the SID's filter"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + 2 * sizeof(c64_voice) +
         offsetof(c64_voice, wave) + offsetof(c64_wave, test),
     1, 2, "or of a SID voice's"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, model), sizeof(c64_sid_model), 0xFF,
     "a SID model that is neither"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + sizeof(c64_voice) +
         offsetof(c64_voice, envelope) + offsetof(c64_env, attack),
     1, 16, "an envelope rate past the table of rates"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + offsetof(c64_voice, wave) +
         offsetof(c64_wave, ring_msb_mask),
     4, 0xFF, "a ring modulation mask past the accumulator"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + offsetof(c64_voice, wave) +
         offsetof(c64_wave, no_pulse),
     2, 0xFF, "a waveform mask past the waveform's 12 bits"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, resampler) + offsetof(c64_resampler, b_acc), 8, 0xFF,
     "a resampler phase that is no number"},
	{offsetof(c64_machine_state, cia1) + offsetof(c64_cia, timer_a_counter), 4, 0xFF, "a CIA timer below zero"},
	{offsetof(c64_machine_state, vic) + offsetof(c64_vic, sprite_bus), 4, 0xFF, "sprite DMA past the cycles it takes"},
	{offsetof(c64_machine_state, sid_player) + offsetof(c64_sid_player, clock_hz), 4, 0,
     "a player's clock of no hertz, which it divides by"},
	{offsetof(c64_machine_state, clock_ticks), 8, 0x7F, "a clock so near its limit that running would overflow it"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + offsetof(c64_voice, envelope) +
         offsetof(c64_env, exponential_counter),
     4, 0x7F, "an envelope's exponential counter past any period"},
	{offsetof(c64_machine_state, sid) + offsetof(c64_sid_chip, voices) + offsetof(c64_voice, envelope) +
         offsetof(c64_env, rate),
     2, 0x55, "an envelope rate that is none of the chip's"},
	{offsetof(c64_machine_state, deck) + offsetof(c64_tape_deck, playing), 1, 2,
     "a tape deck's bool that is neither true nor false"},
	{offsetof(c64_machine_state, deck) + offsetof(c64_tape_deck, pos), 1, 1, "a deck past the end of its tape"},
};

/* A snapshot's state is input: one holding what no machine's code could have made - a bool that is neither true nor
   false, a SID model that is neither, an index, mask, count or divisor outside what the code gives it - is refused as
   malformed, and the restore changes nothing. */
static void test_snapshot_corrupt(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	const size_t size = m != NULL ? c64_machine_snapshot_size(m) : 0;
	/* The state follows the header, to the end. */
	const size_t header = size - offsetof(c64_machine_state, dbg);
	c64_test_bytes saved = c64_test_bytes_alloc(t, size);
	c64_test_bytes corrupt = c64_test_bytes_alloc(t, size);
	c64_test_bytes after = c64_test_bytes_alloc(t, size);
	size_t written = 0;
	if (m != NULL && saved.p != NULL && corrupt.p != NULL && after.p != NULL)
	{
		c64_machine_exec(m, 100000);
		DD_EXPECT_OK(t, c64_machine_save(m, dd_slice_u8_make(saved.p, saved.len), &written));
		DD_EXPECT_OK(t, c64_machine_restore(m, c64_test_bytes_view(saved)));
		for (size_t i = 0; i < sizeof corruptions / sizeof corruptions[0]; ++i)
		{
			const state_corruption* c = &corruptions[i];
			const dd_slice_u8 whole = dd_slice_u8_make(corrupt.p, corrupt.len);
			c64_slice_u8_copy(whole, c64_test_bytes_view(saved));
			c64_slice_u8_fill(c64_slice_u8_sub(whole, header + c->off, c->len), c->fill);
			(void)dd_test_expect(t, c64_machine_restore(m, c64_test_bytes_view(corrupt)) == DD_MALFORMED, c->what,
			                     __FILE__, __LINE__);
		}
		DD_EXPECT_OK(t, c64_machine_save(m, dd_slice_u8_make(after.p, after.len), &written));
		(void)dd_test_expect(t, memcmp(after.p, saved.p, size) == 0, "and a restore refused changes nothing", __FILE__,
		                     __LINE__);
	}
	c64_test_free(t, m);
	c64_test_bytes_free(t, &saved);
	c64_test_bytes_free(t, &corrupt);
	c64_test_bytes_free(t, &after);
}

static const dd_test_case cases[] = {
	{"disk_directory", test_disk_directory},
	{"disk_directory_packed", test_disk_directory_packed},
	{"disk_files", test_disk_files},
	{"device_8", test_device_8},
	{"kernal_load", test_kernal_load},
	{"load_directory_and_missing", test_load_directory_and_missing},
	{"relocating_load", test_relocating_load},
	{"del_entries_and_names", test_del_entries_and_names},
	{"autostart_disk", test_autostart_disk},
	{"autostart_names_its_entry", test_autostart_names_its_entry},
	{"autostart_prg", test_autostart_prg},
	{"t64", test_t64},
	{"t64_many_slots", test_t64_many_slots},
	{"tape_directory_packed", test_tape_directory_packed},
	{"identify", test_identify},
	{"media_held_together", test_media_held_together},
	{"typing_limit", test_typing_limit},
	{"snapshot_with_media", test_snapshot_with_media},
	{"snapshot_corrupt", test_snapshot_corrupt},
};

const dd_test_suite c64_media_suite = {"media", cases, sizeof cases / sizeof cases[0]};
