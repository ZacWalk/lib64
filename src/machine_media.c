/* lib64 by Zac Walker
 *
 * The media a machine holds, the KERNAL's LOAD served from the mounted disk, and the screen editor's typed input: an
 * autostart types what a user would, and puts a pending program in memory once the editor waits.
 */

#include "machine_state.h"
#include "tap.h"

#include "lib64/media.h"

#include <string.h>

/* The zero page, as SETNAM/SETLFS and the LOAD routine leave it. */
enum
{
	C64_ZP_STATUS = 0x90,   /* ST, the serial status byte */
	C64_ZP_VERIFY = 0x93,   /* 0 = load, non-zero = verify */
	C64_ZP_END_ADDR = 0xAE, /* and $AF */
	C64_ZP_NAME_LEN = 0xB7,
	C64_ZP_SECONDARY = 0xB9,
	C64_ZP_DEVICE = 0xBA,
	C64_ZP_NAME_PTR = 0xBB, /* and $BC */
	C64_ZP_LOAD_ADDR = 0xC3 /* and $C4, the X/Y passed to LOAD */
};

enum
{
	C64_KERNAL_FILE_NOT_FOUND = 4, /* the error the KERNAL reports in A */
	C64_BASIC_START = 0x0801,
	C64_KEYBOARD_BUFFER_SIZE = 10,
	C64_LISTING_LINE_MAX = 31, /* a line's link and number, its text of at most 26 bytes, and its zero */
	C64_LISTING_TEXT_MAX = 32, /* the most text a listing line is built in */
	C64_P00_HEADER_SIZE = 26
};

/* Long enough for the KERNAL's cold start; the autostart is abandoned after. */
static const int64_t c64_boot_cycles = 10 * (int64_t)C64_PAL_CLOCK_HZ;
/* How long typed text waits for the editor once it has taken a line. */
static const int64_t c64_typing_cycles = 5 * (int64_t)C64_PAL_CLOCK_HZ;

/* The byte a LOAD name types as between quotes. The editor stores what it is given as screen codes and BASIC reads back
   the PETSCII each one stands for, so only the bytes that survive the trip, and that the drive does not take as
   punctuation, are typed as themselves; the rest are typed as '?', which a drive matches with any one. */
static uint8_t c64_typed_byte(uint8_t c)
{
	const bool typeable = ((c >= 0x20 && c <= 0x5F) || (c >= 0xA1 && c <= 0xDF)) && c != '"' && c != ',' && c != ':';
	return typeable ? c : (uint8_t)'?';
}

/* Whether a LOAD name is the name autostart_disk typed for an entry: the entry's own name, as the editor types it. */
static bool c64_typed_as(dd_view_u8 name, dd_view_u8 entry)
{
	if (name.len != entry.len)
	{
		return false;
	}
	for (size_t i = 0; i < entry.len; ++i)
	{
		if (c64_view_u8_at(name, i) != c64_typed_byte(c64_view_u8_at(entry, i)))
		{
			return false;
		}
	}
	return true;
}

/* The name LOAD asks for, as a drive takes it: "0:NAME,P" is NAME, the drive prefix and the type and mode after the
   comma left off. The bytes stay PETSCII, as the drive compares them. The name is copied into buf, which the view
   covers. */
static dd_view_u8 c64_load_name(const c64_machine_state* s, dd_slice_u8 buf)
{
	const size_t length = s->RAM[C64_ZP_NAME_LEN];
	const uint16_t pointer = (uint16_t)(s->RAM[C64_ZP_NAME_PTR] | (uint32_t)s->RAM[C64_ZP_NAME_PTR + 1] << 8);
	size_t start = 0;
	size_t end;
	size_t i;

	C64_CHECK(length <= buf.len);
	for (i = 0; i < length; ++i)
	{
		buf.p[i] = s->RAM[(uint16_t)(pointer + i)];
	}
	for (i = 0; i < length; ++i)
	{
		if (buf.p[i] == ':')
		{
			start = i + 1;
			break;
		}
	}
	end = length;
	for (i = start; i < length; ++i)
	{
		if (buf.p[i] == ',')
		{
			end = i;
			break;
		}
	}
	return dd_view_u8_make(buf.p + start, end - start);
}

static void c64_put_text(dd_writer* w, dd_string text)
{
	dd_write_bytes(w, dd_string_bytes(text));
}

/* Writes text padded with spaces to width, or cut to it. */
static void c64_put_padded(dd_writer* w, dd_string text, size_t width)
{
	const size_t shown = text.len < width ? text.len : width;
	c64_put_text(w, c64_string_sub(text, 0, shown));
	for (size_t i = shown; i < width; ++i)
	{
		dd_write_u8(w, ' ');
	}
}

/* Writes a BASIC line: its link to the next line, its number, its text and the zero that ends it. *address is the line's
   own address on entry and the next line's on return. */
static void c64_put_line(dd_writer* w, uint16_t* address, uint16_t number, dd_view_u8 text)
{
	*address = (uint16_t)(*address + 4 + text.len + 1);
	dd_write_u16le(w, *address);
	dd_write_u16le(w, number);
	dd_write_bytes(w, text);
	dd_write_u8(w, 0);
}

/* The header line: the disk's name between quotes, reversed as a drive shows it, then its ID and the DOS type. */
static dd_view_u8 c64_header_text(const c64_disk_directory* dir, dd_slice_u8 storage)
{
	const dd_block* block = &dir->block;
	dd_writer w = dd_writer_make(storage);

	dd_write_u8(&w, 0x12); /* RVS ON */
	dd_write_u8(&w, '"');
	c64_put_padded(&w, dd_block_string(block, dir->name), 16);
	dd_write_u8(&w, '"');
	dd_write_u8(&w, ' ');
	c64_put_padded(&w, dd_block_string(block, dir->id), 2);
	c64_put_text(&w, (dd_string)DD_STR(" 2A"));
	C64_CHECK(!w.failed);
	return dd_view_u8_make(storage.p, w.pos);
}

/* An entry's line: its blocks in a four-column field, its name between quotes padded to sixteen, '*' unless the file is
   closed, its type, and '<' when it is locked. */
static dd_view_u8 c64_entry_text(const dd_block* block, const c64_disk_entry* entry, dd_slice_u8 storage)
{
	const dd_view_u8 name = dd_block_bytes(block, entry->name);
	const size_t digits = entry->blocks >= 100 ? 3 : entry->blocks >= 10 ? 2 : 1;
	dd_writer w = dd_writer_make(storage);

	for (size_t i = digits; i < 4; ++i)
	{
		dd_write_u8(&w, ' ');
	}
	dd_write_u8(&w, '"');
	dd_write_bytes(&w, name);
	dd_write_u8(&w, '"');
	for (size_t i = name.len; i < 16; ++i)
	{
		dd_write_u8(&w, ' ');
	}
	dd_write_u8(&w, (uint8_t)(c64_disk_entry_closed(entry) ? ' ' : '*'));
	c64_put_text(&w, c64_disk_entry_type_name(entry));
	if (c64_disk_entry_locked(entry))
	{
		dd_write_u8(&w, '<');
	}
	C64_CHECK(!w.failed);
	return dd_view_u8_make(storage.p, w.pos);
}

/* The directory as the BASIC program a drive sends for LOAD"$",8: at $0801, which is what makes the following LIST
   readable. It is built in the arena, and empty when the arena refuses it. */
static dd_view_u8 c64_directory_listing(dd_arena* arena, const c64_disk_directory* dir)
{
	const dd_block* block = &dir->block;
	const c64_disk_entry_list entries = c64_disk_directory_entries(dir);
	const dd_view_u8 none = {NULL, 0};
	uint8_t text[C64_LISTING_TEXT_MAX];
	const dd_slice_u8 storage = dd_slice_u8_make(text, sizeof text);
	size_t lines = 0;
	size_t bound = 0;
	uint8_t* p;
	dd_writer w;
	uint16_t address = C64_BASIC_START;

	/* Room for the load address, a line each for the header, the entries and the free count, and the two zero bytes that
	   end the program. */
	if (!dd_add_size(entries.len, 2, &lines) || !dd_mul_size(lines, (size_t)C64_LISTING_LINE_MAX, &bound) ||
	    !dd_add_size(bound, 4, &bound))
	{
		return none;
	}
	p = (uint8_t*)dd_arena_alloc_uninit(arena, bound, 1);
	if (p == NULL)
	{
		return none;
	}

	w = dd_writer_make(dd_slice_u8_make(p, bound));
	dd_write_u16le(&w, C64_BASIC_START);
	c64_put_line(&w, &address, 0, c64_header_text(dir, storage));
	for (size_t i = 0; i < entries.len; ++i)
	{
		const dd_view_u8 line = c64_entry_text(block, &entries.p[i], storage);
		c64_put_line(&w, &address, entries.p[i].blocks, line);
	}
	c64_put_line(&w, &address, dir->free_blocks, dd_string_bytes((dd_string)DD_STR("BLOCKS FREE.")));
	dd_write_u16le(&w, 0);
	C64_CHECK(!w.failed);
	return dd_view_u8_make(p, w.pos);
}

/* A disk's directory packed into the arena: measured, then made in a piece of exactly its size. Null when it cannot be
   read or the arena refuses. */
static const c64_disk_directory* c64_directory_in(dd_arena* arena, dd_view_u8 image)
{
	const c64_disk_directory* dir = NULL;
	dd_pack measure = dd_pack_into(dd_slice_u8_make(NULL, 0));
	dd_pack place;
	uint8_t* room;

	if (c64_read_disk_directory(image, &measure, &dir) != DD_TOO_SMALL)
	{
		return NULL;
	}
	room = (uint8_t*)dd_arena_alloc_uninit(arena, measure.needed, 8);
	if (room == NULL)
	{
		return NULL;
	}
	place = dd_pack_into(dd_slice_u8_make(room, measure.needed));
	return c64_read_disk_directory(image, &place, &dir) == DD_OK ? dir : NULL;
}

/* The directory a LOAD"$",8 lists, read from the image. Empty when the directory cannot be read. */
static dd_view_u8 c64_directory_program(dd_arena* arena, dd_view_u8 image)
{
	const c64_disk_directory* dir = c64_directory_in(arena, image);
	const dd_view_u8 none = {NULL, 0};
	return dir != NULL ? c64_directory_listing(arena, dir) : none;
}

/* One file from a disk image, read into the arena. When it cannot be read nothing is returned and the arena is given
   back, so a second read starts from where the first did. */
static dd_status c64_fetch_file(dd_view_u8 image, dd_view_u8 name, c64_name_match match, dd_arena* arena,
                                dd_view_u8* out)
{
	const dd_arena_mark mark = dd_arena_save(arena);
	dd_slice_u8 bytes = {NULL, 0};
	size_t size = 0;
	size_t written = 0;
	dd_status status;

	*out = dd_view_u8_make(NULL, 0);
	status = c64_disk_file_size(image, name, match, &size);
	if (status == DD_OK)
	{
		bytes = dd_arena_bytes(arena, size);
		status = bytes.p != NULL ? c64_read_disk_file(image, name, match, bytes, &written) : DD_NO_MEMORY;
	}
	if (status != DD_OK)
	{
		dd_arena_restore(arena, mark);
		return status;
	}
	C64_CHECK(written <= size);
	*out = dd_view_u8_make(bytes.p, written);
	return DD_OK;
}

/* A file as autostart names it: the entry the name stores exactly, when one does (exact says so), else the name as a
   pattern, as LOAD takes one. An empty name is the first program. */
static dd_status c64_fetch_named(dd_view_u8 image, dd_view_u8 name, dd_arena* arena, dd_view_u8* out, bool* exact)
{
	*exact = name.len != 0 && c64_fetch_file(image, name, C64_MATCH_EXACT, arena, out) == DD_OK;
	if (*exact)
	{
		return DD_OK;
	}
	return c64_fetch_file(image, name, C64_MATCH_PATTERN, arena, out);
}

/* An image is a disk when its directory parses: measured without being made. */
static dd_status c64_probe_disk(dd_view_u8 image)
{
	const c64_disk_directory* dir = NULL;
	dd_pack measure = dd_pack_into(dd_slice_u8_make(NULL, 0));
	const dd_status status = c64_read_disk_directory(image, &measure, &dir);
	return status == DD_TOO_SMALL ? DD_OK : status;
}

/* ---- The media held ------------------------------------------------------------------------------------------- */

uint64_t c64_media_hash(dd_view_u8 bytes)
{
	uint64_t hash = UINT64_C(0xcbf29ce484222325);
	for (size_t i = 0; i < bytes.len; ++i)
	{
		hash = (hash ^ bytes.p[i]) * UINT64_C(1099511628211);
	}
	return hash;
}

void c64_media_hold(c64_machine_state* s, c64_medium which, dd_view_u8 bytes)
{
	c64_machine* m = c64_machine_of(s);
	m->media[which] = bytes;
	s->media[which].len = (uint64_t)bytes.len;
	s->media[which].hash = bytes.len != 0 ? c64_media_hash(bytes) : 0;
}

void c64_media_drop(c64_machine_state* s, c64_medium which)
{
	c64_media_hold(s, which, dd_view_u8_make(NULL, 0));
}

bool c64_state_autostart_pending(const c64_machine_state* s)
{
	return c64_medium_held(s, C64_MEDIUM_PROGRAM) || s->typing_len != 0;
}

/* ---- Typing --------------------------------------------------------------------------------------------------- */

/* The typing's room: its capacity, less what is typed already and what a pending program keeps for the command that
   starts it. */
static size_t c64_typing_room(const c64_machine_state* s)
{
	const size_t reserve = c64_medium_held(s, C64_MEDIUM_PROGRAM) ? (size_t)C64_START_COMMAND_MAX : 0;
	const size_t used = (size_t)s->typing_len + reserve;
	return used < (size_t)C64_TYPING_CAPACITY ? (size_t)C64_TYPING_CAPACITY - used : 0;
}

/* Adds bytes to the end of the typing, which has room for them. */
static void c64_typing_append(c64_machine_state* s, dd_view_u8 bytes)
{
	C64_CHECK(bytes.len <= (size_t)C64_TYPING_CAPACITY - s->typing_len);
	if (bytes.len != 0)
	{
		memcpy(s->typing + s->typing_len, bytes.p, bytes.len);
	}
	s->typing_len += (uint32_t)bytes.len;
}

/* Takes count bytes off the front of the typing. */
static void c64_typing_drop_front(c64_machine_state* s, size_t count)
{
	C64_CHECK(count <= s->typing_len);
	memmove(s->typing, s->typing + count, s->typing_len - count);
	s->typing_len -= (uint32_t)count;
}

/* The command that starts a program of length bytes loaded at load, with the return that enters it: RUN for one that
   loads over BASIC's start, SYS to its address for one that loads above it. A program under BASIC - a loader that starts
   itself, or data - gets none. out holds the command and the terminator its text needs: C64_START_COMMAND_MAX + 1
   bytes. */
static dd_view_u8 c64_start_command(uint16_t load, size_t length, dd_slice_u8 out)
{
	c64_string_buf text = c64_string_buf_make(out);
	const dd_view_u8 none = {NULL, 0};

	if (load > C64_BASIC_START)
	{
		c64_string_buf_add(&text, (dd_string)DD_STR("SYS"));
		c64_string_buf_add_u64(&text, load);
	}
	else if (length > (size_t)(C64_BASIC_START - load))
	{
		c64_string_buf_add(&text, (dd_string)DD_STR("RUN"));
	}
	else
	{
		return none;
	}
	c64_string_buf_add(&text, (dd_string)DD_STR("\r"));
	C64_CHECK(!text.truncated);
	return dd_string_bytes(c64_string_buf_text(&text));
}

/* A PRG's load address. */
static uint16_t c64_load_address(dd_view_u8 prg)
{
	return (uint16_t)(c64_view_u8_at(prg, 0) | (uint32_t)c64_view_u8_at(prg, 1) << 8);
}

/* BASIC's pointers to the start of its variables (the end of its program), the start of its arrays and the end of its
   arrays, all set to end: where a program that loads at BASIC's start leaves them. */
static void c64_set_basic_pointers(c64_machine_state* s, uint16_t end)
{
	static const uint8_t pointers[] = {0x2D, 0x2F, 0x31};

	for (size_t i = 0; i < sizeof pointers; ++i)
	{
		s->RAM[pointers[i]] = (uint8_t)(end & 0xFF);
		s->RAM[pointers[i] + 1] = (uint8_t)(end >> 8);
	}
}

/* Puts the pending program in memory, as LOAD"",8,1 does once the editor waits, and types the command that starts it
   after the text already typed. A program at BASIC's start gets BASIC's pointers, so RUN finds it and its variables start
   after it. */
static void c64_place_pending_program(c64_machine_state* s)
{
	const dd_view_u8 program = c64_medium_bytes(s, C64_MEDIUM_PROGRAM);
	const uint16_t load = s->program_load;
	uint8_t command_bytes[C64_START_COMMAND_MAX + 1];
	dd_view_u8 command;

	/* The program fits from its load address: it was checked when it was given, and a restore checks it again. */
	C64_CHECK(program.len <= (size_t)C64_RAM_SIZE - load);
	if (program.len != 0)
	{
		memcpy(s->RAM + load, program.p, program.len);
	}
	c64_state_update_memory_map(s);
	if (load == C64_BASIC_START)
	{
		c64_set_basic_pointers(s, (uint16_t)(load + program.len));
	}

	/* While a program is pending the typing keeps room for this command at its end. */
	command = c64_start_command(load, program.len, dd_slice_u8_make(command_bytes, sizeof command_bytes));
	if (command.len <= (size_t)C64_TYPING_CAPACITY - s->typing_len)
	{
		c64_typing_append(s, command);
	}
}

/* Types the next line of the typed text into the keyboard buffer, up to its ten keys or a return, and takes it off the
   front of the text. The rest waits for the editor to ask again, after the line has run. */
static void c64_take_typed_line(c64_machine_state* s)
{
	size_t count = 0;

	while (count < s->typing_len && count < (size_t)C64_KEYBOARD_BUFFER_SIZE)
	{
		if (s->typing[count++] == 0x0D)
		{
			break;
		}
	}
	memcpy(s->RAM + C64_MEM_KEYBOARD_BUFFER, s->typing, count);
	s->RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] = (uint8_t)count;
	c64_typing_drop_front(s, count);
}

/* The byte the stack holds offset above its pointer, as the 6510 reads it: the stack page wraps. */
static uint8_t c64_stack_byte(const c64_machine_state* s, uint8_t offset)
{
	return s->RAM[0x0100 + (uint8_t)(s->cpu.sp + offset)];
}

/* An arena over the machine's scratch, for the drafts of one call. Each call starts from the scratch's beginning. */
static dd_arena c64_scratch_arena(c64_machine* m)
{
	dd_arena arena;

	dd_arena_init(&arena, c64_block_slice(m, m->scratch));
	return arena;
}

/* Types what autostart types for a disk: LOAD"name",8,1 and its return, then the command that starts the program. An
   empty name types '*', which is the first program. */
static void c64_type_autostart(dd_writer* w, dd_view_u8 name, dd_view_u8 command)
{
	c64_put_text(w, (dd_string)DD_STR("LOAD\""));
	if (name.len == 0)
	{
		dd_write_u8(w, '*');
	}
	for (size_t i = 0; i < name.len; ++i)
	{
		dd_write_u8(w, c64_typed_byte(c64_view_u8_at(name, i)));
	}
	c64_put_text(w, (dd_string)DD_STR("\",8,1"));
	dd_write_u8(w, 0x0D);
	dd_write_bytes(w, command);
}

/* The KERNAL's LOAD, served from the mounted disk at the default LOAD vector target instead of emulating the IEC bus
   and a 1541. A program that installs its own fastloader over that vector is left alone. */
bool c64_state_kernal_load(c64_machine_state* s)
{
	const dd_view_u8 disk = c64_medium_bytes(s, C64_MEDIUM_DISK);
	dd_view_u8 prg = {NULL, 0};
	dd_view_u8 name;
	dd_arena arena;
	uint8_t name_bytes[255];
	uint16_t ret;
	uint16_t load_addr;
	uint16_t end;

	/* Decline anything the ROM should still handle itself. */
	if (s->cpu.a != 0 || s->RAM[C64_ZP_DEVICE] != 8 || s->RAM[C64_ZP_NAME_LEN] == 0)
	{
		return false; /* VERIFY, tape or a drive this does not model, or MISSING FILE NAME */
	}

	s->RAM[C64_ZP_VERIFY] = 0;
	s->RAM[C64_ZP_STATUS] = 0;

	arena = c64_scratch_arena(c64_machine_of(s));
	name = c64_load_name(s, dd_slice_u8_make(name_bytes, sizeof name_bytes));

	/* A file that cannot be read leaves prg empty, which is reported as FILE NOT FOUND below; its status says nothing
	   more to the KERNAL. */
	if (s->autostart_entry_len != 0 && c64_typed_as(name, dd_view_u8_make(s->autostart_entry, s->autostart_entry_len)))
	{
		/* The LOAD autostart_disk typed reads the entry it was typed for, where a drive would take the typed name as a
		   pattern another file may match first, or a leading '$' as the directory. */
		const dd_view_u8 entry = dd_view_u8_make(s->autostart_entry, s->autostart_entry_len);

		(void)c64_fetch_file(disk, entry, C64_MATCH_EXACT, &arena, &prg);
		s->autostart_entry_len = 0;
	}
	else if (name.len != 0 && c64_view_u8_at(name, 0) == '$')
	{
		prg = c64_directory_program(&arena, disk);
	}
	else
	{
		(void)c64_fetch_file(disk, name, C64_MATCH_PATTERN, &arena, &prg);
	}

	/* Return through the RTS that the caller of LOAD is waiting on either way. */
	ret = (uint16_t)(c64_stack_byte(s, 1) | (uint32_t)c64_stack_byte(s, 2) << 8);
	s->cpu.sp = (uint8_t)(s->cpu.sp + 2);
	s->cpu.pc = (uint16_t)(ret + 1);

	if (prg.len < 3)
	{
		s->cpu.a = C64_KERNAL_FILE_NOT_FOUND;
		c64_cpu_set_carry(&s->cpu);
		return true;
	}

	/* A secondary address of 0 uses the caller's X/Y. Stock LOAD saves it in $C3/$C4 before calling the vector;
	   Pascual's LOAD enters the vector directly, with X/Y still live. */
	const uint16_t target = c64_machine_of_const(s)->kernal_load == C64_STOCK_KERNAL_LOAD
	                            ? (uint16_t)(s->RAM[C64_ZP_LOAD_ADDR] | (uint32_t)s->RAM[C64_ZP_LOAD_ADDR + 1] << 8)
	                            : (uint16_t)(s->cpu.x | (uint32_t)s->cpu.y << 8);
	load_addr = s->RAM[C64_ZP_SECONDARY] != 0 ? c64_load_address(prg) : target;

	/* Write straight to RAM: a load can never be diverted into the I/O area. */
	for (size_t i = 2; i < prg.len; ++i)
	{
		s->RAM[(uint16_t)(load_addr + (i - 2))] = prg.p[i];
	}
	c64_state_update_memory_map(s); /* the program may have loaded over $00/$01 */

	end = (uint16_t)(load_addr + (prg.len - 2));
	s->RAM[C64_ZP_END_ADDR] = (uint8_t)(end & 0xFF);
	s->RAM[C64_ZP_END_ADDR + 1] = (uint8_t)(end >> 8);
	s->RAM[C64_ZP_STATUS] = 0x40; /* EOI, which is what a completed transfer leaves */
	s->cpu.a = 0;
	s->cpu.x = (uint8_t)(end & 0xFF);
	s->cpu.y = (uint8_t)(end >> 8);
	c64_cpu_clear_carry(&s->cpu);
	return true;
}

void c64_state_editor_waiting(c64_machine_state* s)
{
	if (c64_medium_held(s, C64_MEDIUM_PROGRAM))
	{
		c64_place_pending_program(s);
		c64_media_drop(s, C64_MEDIUM_PROGRAM);
		s->typing_deadline = s->clock_ticks + c64_typing_cycles;
	}

	if (s->typing_len == 0 || s->RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] != 0)
	{
		return;
	}
	if (s->clock_ticks > s->typing_deadline)
	{
		s->typing_len = 0;
		return;
	}

	/* The first line an autostarted tape types is its LOAD: PLAY is pressed as it is entered. */
	if (c64_medium_held(s, C64_MEDIUM_TAPE) && s->deck.pos == 0)
	{
		c64_tape_play(s);
	}
	c64_take_typed_line(s);
	s->typing_deadline = s->clock_ticks + c64_typing_cycles;
}

/* ---- Programs ------------------------------------------------------------------------------------------------- */

dd_status c64_check_prg(dd_view_u8 program)
{
	size_t load;

	if (program.len < 3)
	{
		return DD_TRUNCATED;
	}
	load = c64_load_address(program);
	/* The program's bytes, from the load address on, must lie within the 64 KiB of RAM. */
	if (program.len - 2 > (size_t)C64_RAM_SIZE - load)
	{
		return DD_MALFORMED;
	}
	return DD_OK;
}

dd_status c64_read_program(dd_view_u8 file, dd_view_u8* program, dd_view_u8* name)
{
	dd_view_u8 prg = file;
	dd_view_u8 title = {0};
	dd_status status;
	if (file.len >= 7 && memcmp(file.p, "C64File", 7) == 0)
	{
		if (file.len < (size_t)C64_P00_HEADER_SIZE)
		{
			return DD_TRUNCATED;
		}
		if (file.p[7] != 0)
		{
			return DD_MALFORMED;
		}
		title = c64_view_u8_sub(file, 8, 16);
		prg = c64_view_u8_from(file, C64_P00_HEADER_SIZE);
	}
	status = c64_check_prg(prg);
	if (status == DD_OK)
	{
		*program = prg;
		*name = title;
	}
	return status;
}

dd_status c64_machine_load_prg(c64_machine* m, dd_view_u8 program)
{
	c64_machine_state* s = c64_state_of(m);
	const dd_status status = c64_check_prg(program);
	uint16_t load;
	size_t payload;

	if (status != DD_OK)
	{
		return status;
	}
	load = c64_load_address(program);
	payload = program.len - 2;
	c64_slice_u8_copy(c64_slice_u8_sub(dd_slice_u8_make(s->RAM, sizeof s->RAM), load, payload),
	                  c64_view_u8_from(program, 2));
	/* A program loading over $00/$01 changes the processor port latch/DDR. */
	c64_state_update_memory_map(s);

	/* A BASIC program (one that loads at $0801) gets its end-of-program, variable and array pointers set and RUN typed,
	   so it starts. */
	if (load == C64_BASIC_START)
	{
		static const uint8_t run[] = {'R', 'U', 'N', 13};

		c64_set_basic_pointers(s, (uint16_t)(load + payload));
		for (size_t i = 0; i < sizeof run; ++i)
		{
			s->RAM[C64_MEM_KEYBOARD_BUFFER + i] = run[i];
		}
		s->RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] = (uint8_t)sizeof run;
	}
	return DD_OK;
}

dd_status c64_machine_type_text(c64_machine* m, dd_view_u8 petscii)
{
	c64_machine_state* s = c64_state_of(m);

	if (petscii.len == 0)
	{
		return DD_OK;
	}
	if (petscii.len > c64_typing_room(s))
	{
		return DD_LIMIT;
	}
	c64_typing_append(s, petscii);
	if (s->clock_ticks + c64_typing_cycles > s->typing_deadline)
	{
		s->typing_deadline = s->clock_ticks + c64_typing_cycles;
	}
	return DD_OK;
}

/* Cold-starts with a program pending: bytes loads at load once BASIC is ready, and the machine holds them until then. */
static void c64_autostart_reset(c64_machine* m, bool without_cartridge)
{
	if (without_cartridge)
	{
		c64_cart_eject(&m->st);
	}
	c64_machine_reset(m);
}

static void c64_start_program(c64_machine* m, uint16_t load, dd_view_u8 bytes, bool without_cartridge)
{
	c64_machine_state* s = c64_state_of(m);

	c64_autostart_reset(m, without_cartridge);
	s->program_load = load;
	c64_media_hold(s, C64_MEDIUM_PROGRAM, bytes);
	s->typing_deadline = s->clock_ticks + c64_boot_cycles;
}

static dd_status c64_autostart_disk(c64_machine* m, dd_view_u8 image, dd_view_u8 name, bool without_cartridge)
{
	c64_machine_state* s = c64_state_of(m);
	dd_arena arena = c64_scratch_arena(m);
	dd_view_u8 file = {NULL, 0};
	uint8_t command_bytes[C64_START_COMMAND_MAX + 1];
	dd_view_u8 command;
	dd_slice_u8 text;
	dd_writer w;
	size_t text_len;
	bool entry = false;
	dd_status status = c64_probe_disk(image);

	if (status != DD_OK)
	{
		return status;
	}

	/* A name an entry has, exactly as the directory stores it, starts that entry; any other is a pattern, as LOAD takes
	   one, and none is the first program. */
	status = c64_fetch_named(image, name, &arena, &file, &entry);
	if (status != DD_OK)
	{
		return status;
	}
	if (file.len < 3)
	{
		return DD_MALFORMED;
	}

	command = c64_start_command(c64_load_address(file), file.len - 2,
	                            dd_slice_u8_make(command_bytes, sizeof command_bytes));
	/* The name (or '*'), LOAD" and ",8,1 with the return, then the command. */
	text_len = name.len != 0 ? name.len : 1;
	if (!dd_add_size(text_len, 5 + 5 + 1 + command.len, &text_len) || text_len > (size_t)C64_TYPING_CAPACITY)
	{
		return DD_LIMIT;
	}
	text = dd_arena_bytes(&arena, text_len);
	if (text.p == NULL)
	{
		return DD_NO_MEMORY;
	}
	w = dd_writer_make(text);
	c64_type_autostart(&w, name, command);
	C64_CHECK(!w.failed && w.pos == text_len);

	/* The machine cold-starts with the disk mounted, and the typed text replaces what was typed: a program, a tune and
	   the typing are dropped. The text lies in the scratch, which the reset leaves alone. */
	c64_autostart_reset(m, without_cartridge);
	c64_media_hold(s, C64_MEDIUM_DISK, image);
	s->autostart_entry_len = 0;
	if (entry)
	{
		C64_CHECK(name.len <= sizeof s->autostart_entry);
		memcpy(s->autostart_entry, name.p, name.len);
		s->autostart_entry_len = (uint8_t)name.len;
	}
	c64_typing_append(s, dd_slice_u8_view(text));
	s->typing_deadline = s->clock_ticks + c64_boot_cycles;
	return DD_OK;
}

dd_status c64_machine_autostart_disk(c64_machine* m, dd_view_u8 image, dd_view_u8 name)
{
	return c64_autostart_disk(m, image, name, false);
}

static dd_status c64_autostart_prg(c64_machine* m, dd_view_u8 program, bool without_cartridge)
{
	dd_view_u8 prg;
	dd_view_u8 name;
	const dd_status status = c64_read_program(program, &prg, &name);
	if (status != DD_OK)
	{
		return status;
	}
	c64_start_program(m, c64_load_address(prg), c64_view_u8_from(prg, 2), without_cartridge);
	return DD_OK;
}

dd_status c64_machine_autostart_prg(c64_machine* m, dd_view_u8 program)
{
	return c64_autostart_prg(m, program, false);
}

/* A tape's program, as a disk's: the entry the name stores exactly, else the name as a pattern. The program lies in the
   tape, which the machine holds until it is put in memory. */
static dd_status c64_autostart_tape(c64_machine* m, dd_view_u8 tape, dd_view_u8 entry, bool without_cartridge)
{
	uint16_t load = 0;
	dd_view_u8 data = {NULL, 0};
	dd_status status = DD_NOT_FOUND;

	if (entry.len != 0)
	{
		status = c64_tape_file_locate(tape, entry, C64_MATCH_EXACT, &load, &data);
	}
	if (status != DD_OK)
	{
		status = c64_tape_file_locate(tape, entry, C64_MATCH_PATTERN, &load, &data);
	}
	if (status != DD_OK)
	{
		return status;
	}
	if (data.len == 0)
	{
		return DD_TRUNCATED;
	}
	if (data.len > (size_t)C64_RAM_SIZE - load)
	{
		return DD_MALFORMED;
	}
	c64_start_program(m, load, data, without_cartridge);
	return DD_OK;
}

/* The KERNAL loads a TAP itself, from the deck; a KERNAL that is not the stock one may have no tape routines. */
static dd_status c64_autostart_tap(c64_machine* m, dd_view_u8 tap, bool without_cartridge)
{
	static const uint8_t text[] = {'L', 'O', 'A', 'D', 13, 'R', 'U', 'N', 13};
	c64_machine_state* s = c64_state_of(m);
	const dd_status status = c64_check_tap(tap);

	if (status != DD_OK)
	{
		return status;
	}
	if (m->kernal_load != C64_STOCK_KERNAL_LOAD)
	{
		return DD_UNSUPPORTED;
	}
	c64_autostart_reset(m, without_cartridge);
	c64_media_hold(s, C64_MEDIUM_TAPE, tap);
	c64_typing_append(s, dd_view_u8_make(text, sizeof text));
	s->typing_deadline = s->clock_ticks + c64_boot_cycles;
	return DD_OK;
}

static dd_status c64_autostart(c64_machine* m, dd_view_u8 file, dd_view_u8 entry, bool without_cartridge)
{
	switch (c64_identify(file))
	{
	case C64_MEDIA_DISK: return c64_autostart_disk(m, file, entry, without_cartridge);
	case C64_MEDIA_TAPE: return c64_autostart_tape(m, file, entry, without_cartridge);
	case C64_MEDIA_CARTRIDGE: return c64_machine_load_crt(m, file);
	case C64_MEDIA_PROGRAM: return c64_autostart_prg(m, file, without_cartridge);
	case C64_MEDIA_SID: return c64_machine_load_sid(m, file, 0);
	case C64_MEDIA_TAP: return c64_autostart_tap(m, file, without_cartridge);
	case C64_MEDIA_G64:
	case C64_MEDIA_LYNX:
	case C64_MEDIA_ZIPCODE: /* c64_unpack_disk makes a disk of these first */
	case C64_MEDIA_UNKNOWN: break;
	}
	return file.len == 0 ? DD_TRUNCATED : DD_UNSUPPORTED;
}

dd_status c64_machine_autostart(c64_machine* m, dd_view_u8 file, dd_view_u8 entry)
{
	return c64_autostart(m, file, entry, false);
}

dd_status c64_machine_autostart_basic(c64_machine* m, dd_view_u8 file, dd_view_u8 entry)
{
	return c64_autostart(m, file, entry, true);
}

bool c64_machine_autostarting(const c64_machine* m)
{
	return (c64_state_autostart_pending(&m->st) && m->st.clock_ticks <= m->st.typing_deadline) ||
	       c64_tape_loading(&m->st);
}

/* ---- Cartridges and disks ------------------------------------------------------------------------------------- */

dd_status c64_machine_load_crt(c64_machine* m, dd_view_u8 image)
{
	c64_machine_state* s = c64_state_of(m);
	const dd_status status = c64_cart_load(s, image);

	if (status != DD_OK)
	{
		return status;
	}
	c64_state_reset(s); /* cold-start so the machine boots from the cartridge */
	return DD_OK;
}

void c64_machine_eject_crt(c64_machine* m)
{
	c64_machine_state* s = c64_state_of(m);

	c64_cart_eject(s);
	c64_state_reset(s);
}

dd_status c64_machine_insert_disk(c64_machine* m, dd_view_u8 image)
{
	c64_machine_state* s = c64_state_of(m);
	const dd_status status = c64_probe_disk(image);

	if (status != DD_OK)
	{
		return status;
	}
	c64_media_hold(s, C64_MEDIUM_DISK, image);
	s->autostart_entry_len = 0; /* mounting forgets the entry an autostart started */
	return DD_OK;
}

void c64_machine_eject_disk(c64_machine* m)
{
	c64_machine_state* s = c64_state_of(m);

	c64_media_drop(s, C64_MEDIUM_DISK);
	s->autostart_entry_len = 0;
}

bool c64_machine_has_disk(const c64_machine* m)
{
	return c64_medium_held(&m->st, C64_MEDIUM_DISK);
}
