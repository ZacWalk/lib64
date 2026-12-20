/* lib64 by Zac Walker */

#include "c64_test.h"

#include <math.h>
#include <string.h>

c64_config c64_test_config(void)
{
	c64_config config;
	memset(&config, 0, sizeof config);
	config.roms = c64_roms_builtin();
	config.trace_capacity = C64_TRACE_MAX_CAPACITY;
	config.profiler = true;
	return config;
}

c64_machine* c64_test_machine_with(dd_test* t, const c64_config* config)
{
	c64_machine* m = NULL;
	const dd_status status = c64_machine_create(config, t->alloc, &m);
	if (!DD_EXPECT_OK(t, status))
	{
		return NULL;
	}
	return m;
}

c64_machine* c64_test_machine(dd_test* t)
{
	const c64_config config = c64_test_config();
	return c64_test_machine_with(t, &config);
}

void c64_test_free(dd_test* t, c64_machine* m)
{
	c64_machine_destroy(m, t->alloc);
}

uint8_t* c64_test_io(c64_machine* m, uint16_t address)
{
	c64_machine_state* s = &m->st;
	if (address >= 0xD800 && address < 0xDC00)
	{
		return &s->color_ram[address & 0x3FF];
	}
	if (address >= 0xDC00 && address < 0xDD00)
	{
		return &s->cia1.regs[address & 0x0F];
	}
	if (address >= 0xDD00 && address < 0xDE00)
	{
		return &s->cia2.regs[address & 0x0F];
	}
	return &s->vic.regs[address & 0x3F];
}

bool c64_test_picture_open(dd_test* t, c64_test_picture* p)
{
	const size_t bytes = (size_t)C64_FRAME_WIDTH * C64_FRAME_HEIGHT * sizeof(uint32_t);
	memset(p, 0, sizeof *p);
	p->pixels = (uint32_t*)dd_alloc(t->alloc, bytes);
	if (!DD_EXPECT(t, p->pixels != NULL))
	{
		return false;
	}
	memset(p->pixels, 0, bytes);
	p->slice.pixels = (uint8_t*)p->pixels;
	p->slice.stride = (ptrdiff_t)C64_FRAME_WIDTH * (ptrdiff_t)sizeof(uint32_t);
	p->slice.width = C64_FRAME_WIDTH;
	p->slice.height = C64_FRAME_HEIGHT;
	p->slice.format = DD_PIXEL_BGRX8;
	return true;
}

void c64_test_picture_close(dd_test* t, c64_test_picture* p)
{
	dd_free(t->alloc, p->pixels, (size_t)C64_FRAME_WIDTH * C64_FRAME_HEIGHT * sizeof(uint32_t));
	memset(p, 0, sizeof *p);
}

c64_machine* c64_test_drawing_machine(dd_test* t, c64_test_picture* p)
{
	c64_machine* m;
	if (!c64_test_picture_open(t, p))
	{
		return NULL;
	}
	m = c64_test_machine(t);
	if (m == NULL)
	{
		c64_test_picture_close(t, p);
		return NULL;
	}
	if (!DD_EXPECT_OK(t, c64_machine_set_picture(m, p->slice)))
	{
		c64_test_free(t, m);
		c64_test_picture_close(t, p);
		return NULL;
	}
	return m;
}

void c64_test_free_drawing(dd_test* t, c64_machine* m, c64_test_picture* p)
{
	c64_test_free(t, m);
	c64_test_picture_close(t, p);
}

uint32_t c64_test_pixel(const c64_test_picture* p, int32_t x, int32_t y)
{
	if (x < 0 || y < 0 || x >= C64_FRAME_WIDTH || y >= C64_FRAME_HEIGHT)
	{
		return UINT32_MAX;
	}
	return p->pixels[(size_t)y * C64_FRAME_WIDTH + (size_t)x];
}

void c64_test_draw_through(c64_machine* m, int32_t line)
{
	c64_machine_state* s = &m->st;
	s->vic.raster_line = 0;
	s->vic.line_cycle = 0;
	while (s->vic.raster_line <= line)
	{
		(void)c64_state_tick_vic(s, 63);
	}
}

c64_machine* c64_test_cpu_machine(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m != NULL)
	{
		m->st.raw_ram = true;
	}
	return m;
}

void c64_test_cpu_run(c64_machine* m, dd_view_u8 code)
{
	c64_machine_state* s = &m->st;
	const uint16_t base = 0x0200;
	const uint16_t trap = (uint16_t)(base + code.len);
	uint16_t p = base;
	for (size_t i = 0; i < code.len; ++i)
	{
		s->RAM[p++] = code.p[i];
	}
	s->RAM[p++] = 0x4C;
	s->RAM[p++] = (uint8_t)(trap & 0xFF);
	s->RAM[p] = (uint8_t)(trap >> 8);
	s->cpu.a = 0;
	s->cpu.x = 0;
	s->cpu.y = 0;
	s->cpu.sp = 0xFD;
	s->cpu.status = C64_FLAG_CONSTANT;
	s->cpu.pc = base;
	for (int32_t i = 0; i < 100000; ++i)
	{
		const uint16_t before = s->cpu.pc;
		c64_machine_exec(m, 1);
		if (s->cpu.pc == before)
		{
			break;
		}
	}
}

static uint8_t screen_code(char c)
{
	if (c >= 'A' && c <= 'Z')
	{
		return (uint8_t)(c - 'A' + 1);
	}
	return (uint8_t)c;
}

bool c64_test_screen_contains(const c64_machine* m, const char* text)
{
	const uint8_t* screen = m->st.RAM + C64_TEXT_VIDEO_MEM_OFFSET;
	const size_t len = strlen(text);
	for (size_t offset = 0; offset + len <= 1000; ++offset)
	{
		bool matches = true;
		for (size_t i = 0; i < len && matches; ++i)
		{
			matches = (screen[offset + i] & 0x7F) == screen_code(text[i]);
		}
		if (matches)
		{
			return true;
		}
	}
	return false;
}

bool c64_test_run_until_screen_contains(c64_machine* m, const char* text, int32_t cycle_limit)
{
	for (int32_t cycles = 0; cycles <= cycle_limit; cycles += C64_TEST_EXECUTION_STEP)
	{
		if (c64_test_screen_contains(m, text))
		{
			return true;
		}
		c64_machine_exec(m, C64_TEST_EXECUTION_STEP);
	}
	return false;
}

void c64_test_run_app_style_ticks(c64_machine* m, int32_t ticks)
{
	const int32_t cycles_per_frame = 1000000 / 50;
	for (int32_t tick = 0; tick < ticks; ++tick)
	{
		c64_machine_irq(m);
		c64_machine_exec(m, cycles_per_frame);
	}
}

void c64_test_add_char(c64_machine* m, uint8_t c)
{
	c64_machine_state* s = &m->st;
	const uint8_t length = s->RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER];
	if (length >= 10)
	{
		return;
	}
	s->RAM[C64_MEM_KEYBOARD_BUFFER + length] = c >= 'a' && c <= 'z' ? (uint8_t)(c - 'a' + 'A') : c;
	s->RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] = (uint8_t)(length + 1);
}

void c64_test_type_line(c64_machine* m, const char* text)
{
	for (const char* c = text; *c != '\0'; ++c)
	{
		while (m->st.RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] >= 10)
		{
			c64_machine_exec(m, 20000);
		}
		c64_test_add_char(m, (uint8_t)*c);
	}
	while (m->st.RAM[C64_MEM_LENGTH_OF_KEYBOARD_BUFFER] >= 10)
	{
		c64_machine_exec(m, 20000);
	}
	c64_test_add_char(m, 13);
}

void c64_test_tap_keys(c64_machine* m, c64_test_keys keys)
{
	for (size_t k = 0; k < keys.len; ++k)
	{
		const c64_key_chord chord = c64_key_positions(keys.p[k]);
		for (uint32_t i = 0; i < chord.count; ++i)
		{
			c64_machine_queue_key(m, chord.positions[i].row, chord.positions[i].col, true);
		}
	}
	for (size_t k = 0; k < keys.len; ++k)
	{
		const c64_key_chord chord = c64_key_positions(keys.p[k]);
		for (uint32_t i = 0; i < chord.count; ++i)
		{
			c64_machine_queue_key(m, chord.positions[i].row, chord.positions[i].col, false);
		}
	}
	for (int i = 0; i < 3; ++i)
	{
		c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	}
}

c64_test_name c64_test_petscii(const char* text)
{
	c64_test_name name;
	size_t written = 0;
	memset(&name, 0, sizeof name);
	if (c64_to_petscii(dd_string_cstr(text), dd_slice_u8_make(name.bytes, sizeof name.bytes), &written) == DD_OK)
	{
		name.len = written;
	}
	return name;
}

dd_view_u8 c64_test_name_view(const c64_test_name* name)
{
	return dd_view_u8_make(name->bytes, name->len);
}

dd_view_u8 c64_test_text(const char* text)
{
	return dd_view_u8_make((const uint8_t*)text, strlen(text));
}

dd_string c64_test_string(const char* text)
{
	return dd_string_cstr(text);
}

bool c64_test_string_is(dd_string s, const char* text)
{
	return dd_string_eq(s, dd_string_cstr(text));
}

const c64_disk_directory* c64_test_read_disk_directory(dd_test* t, dd_view_u8 image)
{
	dd_pack pack = dd_pack_alloc(t->alloc);
	const c64_disk_directory* out = NULL;
	if (c64_read_disk_directory(image, &pack, &out) != DD_OK)
	{
		return NULL;
	}
	return out;
}

const c64_tape_directory* c64_test_read_tape_directory(dd_test* t, dd_view_u8 tape)
{
	dd_pack pack = dd_pack_alloc(t->alloc);
	const c64_tape_directory* out = NULL;
	if (c64_read_tape_directory(tape, &pack, &out) != DD_OK)
	{
		return NULL;
	}
	return out;
}

bool c64_test_has_entry_starting_with(const c64_disk_directory* directory, const char* prefix)
{
	const c64_disk_entry_list entries = c64_disk_directory_entries(directory);
	const size_t len = strlen(prefix);
	for (size_t i = 0; i < entries.len; ++i)
	{
		const dd_string name = dd_block_string(&directory->block, entries.p[i].filename);
		if (name.len >= len && memcmp(name.p, prefix, len) == 0)
		{
			return true;
		}
	}
	return false;
}

static c64_test_file read_file(dd_test* t, dd_view_u8 media, dd_view_u8 name, c64_name_match match, bool tape)
{
	c64_test_file file;
	size_t size = 0;
	size_t written = 0;
	memset(&file, 0, sizeof file);
	file.status = tape ? c64_tape_file_size(media, name, match, &size) : c64_disk_file_size(media, name, match, &size);
	if (file.status != DD_OK)
	{
		return file;
	}
	file.cap = size != 0 ? size : 1;
	file.p = (uint8_t*)dd_alloc(t->alloc, file.cap);
	if (file.p == NULL)
	{
		file.status = DD_NO_MEMORY;
		file.cap = 0;
		return file;
	}
	file.status = tape ? c64_read_tape_file(media, name, match, dd_slice_u8_make(file.p, size), &written)
	                   : c64_read_disk_file(media, name, match, dd_slice_u8_make(file.p, size), &written);
	file.len = written;
	return file;
}

c64_test_file c64_test_read_disk_file(dd_test* t, dd_view_u8 image, dd_view_u8 name, c64_name_match match)
{
	return read_file(t, image, name, match, false);
}

c64_test_file c64_test_read_tape_file(dd_test* t, dd_view_u8 tape, dd_view_u8 name, c64_name_match match)
{
	return read_file(t, tape, name, match, true);
}

void c64_test_file_free(dd_test* t, c64_test_file* file)
{
	dd_free(t->alloc, file->p, file->cap);
	file->p = NULL;
	file->cap = 0;
	file->len = 0;
}

dd_view_u8 c64_test_file_view(const c64_test_file* file)
{
	return dd_view_u8_make(file->p, file->len);
}

void c64_test_put_text(dd_slice_u8 file, size_t at, const char* text)
{
	const dd_view_u8 bytes = c64_test_text(text);
	c64_slice_u8_copy(c64_slice_u8_sub(file, at, bytes.len), bytes);
}

c64_test_bytes c64_test_bytes_alloc(dd_test* t, size_t len)
{
	c64_test_bytes b;
	b.p = (uint8_t*)dd_alloc(t->alloc, len != 0 ? len : 1);
	b.len = b.p != NULL ? len : 0;
	if (b.p != NULL)
	{
		memset(b.p, 0, len != 0 ? len : 1);
	}
	(void)DD_EXPECT(t, b.p != NULL);
	return b;
}

c64_test_bytes c64_test_bytes_copy(dd_test* t, dd_view_u8 v)
{
	c64_test_bytes b = c64_test_bytes_alloc(t, v.len);
	if (b.p != NULL && v.len != 0)
	{
		memcpy(b.p, v.p, v.len);
	}
	return b;
}

void c64_test_bytes_free(dd_test* t, c64_test_bytes* b)
{
	if (b->p != NULL)
	{
		dd_free(t->alloc, b->p, b->len != 0 ? b->len : 1);
	}
	b->p = NULL;
	b->len = 0;
}

dd_view_u8 c64_test_bytes_view(c64_test_bytes b)
{
	return dd_view_u8_make(b.p, b.len);
}

size_t c64_test_basic_print(const char* text, dd_slice_u8 out)
{
	const size_t len = strlen(text);
	const size_t size = 9 + len + 4;
	const uint16_t next_line = (uint16_t)(0x0801 + 9 + len);
	size_t at = 0;
	if (out.len < size)
	{
		return 0;
	}
	out.p[at++] = 0x01;
	out.p[at++] = 0x08;
	out.p[at++] = (uint8_t)(next_line & 0xFF);
	out.p[at++] = (uint8_t)(next_line >> 8);
	out.p[at++] = 10; /* line 10 */
	out.p[at++] = 0;
	out.p[at++] = 0x99; /* PRINT " */
	out.p[at++] = ' ';
	out.p[at++] = '"';
	memcpy(out.p + at, text, len);
	at += len;
	out.p[at++] = '"'; /* the end of the line, then of the program */
	out.p[at++] = 0;
	out.p[at++] = 0;
	out.p[at++] = 0;
	return at;
}

c64_test_bytes c64_test_make_d64(dd_test* t, c64_test_disk_files files)
{
	const size_t sector_size = 256;
	const size_t directory_track = 17 * 21 * sector_size; /* after tracks 1-17, of 21 sectors each */
	c64_test_bytes disk = c64_test_bytes_alloc(t, C64_TEST_D64_SIZE);
	uint8_t* directory;
	if (disk.p == NULL)
	{
		return disk;
	}
	disk.p[directory_track] = 18; /* the directory starts at 18/1 */
	disk.p[directory_track + 1] = 1;
	directory = disk.p + directory_track + sector_size;
	directory[1] = 0xFF; /* and ends there */
	for (size_t i = 0; i < files.len && i < 8; ++i)
	{
		const c64_test_disk_file* file = &files.p[i];
		uint8_t* entry = directory + i * 32;
		uint8_t* block = disk.p + i * sector_size;
		const size_t name_len = strlen(file->name) < 16 ? strlen(file->name) : 16;
		const size_t data_len = file->prg.len < 254 ? file->prg.len : 254;
		entry[2] = 0x82; /* a closed PRG */
		entry[3] = 1;
		entry[4] = (uint8_t)i;
		memset(entry + 5, 0xA0, 16);
		memcpy(entry + 5, file->name, name_len);
		entry[30] = 1;                      /* one block */
		block[1] = (uint8_t)(data_len + 1); /* the last byte used */
		if (data_len != 0)
		{
			memcpy(block + 2, file->prg.p, data_len);
		}
	}
	return disk;
}

static uint16_t be16(dd_view_u8 data, size_t offset)
{
	return (uint16_t)((uint32_t)data.p[offset] << 8 | data.p[offset + 1]);
}

static uint32_t be32(dd_view_u8 data, size_t offset)
{
	return (uint32_t)data.p[offset] << 24 | (uint32_t)data.p[offset + 1] << 16 | (uint32_t)data.p[offset + 2] << 8 |
	       data.p[offset + 3];
}

c64_test_crt c64_test_inspect_crt(dd_view_u8 data)
{
	static const char signature[] = "C64 CARTRIDGE   ";
	c64_test_crt result;
	uint32_t header_size;
	size_t offset;
	memset(&result, 0, sizeof result);
	if (data.len < 0x40 || memcmp(data.p, signature, 16) != 0)
	{
		return result;
	}
	header_size = be32(data, 0x10);
	if (header_size < 0x40 || header_size > data.len)
	{
		return result;
	}
	result.hardware_type = be16(data, 0x16);
	offset = header_size;
	while (offset < data.len)
	{
		uint32_t packet_size;
		uint16_t rom_size;
		if (data.len - offset < 16 || memcmp(data.p + offset, "CHIP", 4) != 0)
		{
			return result;
		}
		packet_size = be32(data, offset + 4);
		rom_size = be16(data, offset + 14);
		if (packet_size < 16 || rom_size == 0 || rom_size > 0x4000 || packet_size < 16u + rom_size ||
		    packet_size > data.len - offset)
		{
			return result;
		}
		++result.chip_count;
		result.rom_size += rom_size;
		offset += packet_size;
	}
	result.valid = result.chip_count != 0;
	return result;
}

typedef struct packed_refusal
{
	c64_test_make_fn* make;
	void* ctx;
} packed_refusal;

static dd_status make_and_free(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const packed_refusal* r = (const packed_refusal*)ctx;
	dd_pack pack = dd_pack_alloc(alloc);
	const dd_block* b = NULL;
	const dd_status status = r->make(r->ctx, alloc, &pack, &b);
	(void)t;
	if (status == DD_OK && pack.allocated)
	{
		dd_block_free(b, alloc);
	}
	return status;
}

void c64_test_packed(dd_test* t, c64_test_make_fn* make, void* ctx, uint32_t magic, uint32_t version)
{
	dd_pack measure = dd_pack_into(dd_slice_u8_make(NULL, 0));
	dd_pack fitted;
	dd_pack allocated;
	const dd_block* b = NULL;
	const dd_block* from_alloc = NULL;
	c64_test_bytes buffer;
	packed_refusal refusal;

	if (!DD_EXPECT_STATUS(t, DD_TOO_SMALL, make(ctx, t->alloc, &measure, &b)) ||
	    !DD_EXPECT(t, measure.needed >= sizeof(dd_block) && !measure.allocated))
	{
		return;
	}
	buffer = c64_test_bytes_alloc(t, measure.needed);
	if (buffer.p == NULL)
	{
		return;
	}
	fitted = dd_pack_into(dd_slice_u8_make(buffer.p, buffer.len));
	if (DD_EXPECT_OK(t, make(ctx, t->alloc, &fitted, &b)))
	{
		(void)DD_EXPECT(t, !fitted.allocated && (const uint8_t*)b == buffer.p && b->size == measure.needed &&
		                       b->magic == magic && b->version == version);
	}
	allocated = dd_pack_alloc(t->alloc);
	if (DD_EXPECT_OK(t, make(ctx, t->alloc, &allocated, &from_alloc)))
	{
		c64_test_bytes copy;
		(void)DD_EXPECT(t, allocated.allocated && from_alloc->size == measure.needed);
		copy = c64_test_bytes_copy(t, dd_view_u8_make((const uint8_t*)from_alloc, from_alloc->size));
		if (copy.p != NULL)
		{
			(void)DD_EXPECT(t, dd_block_check(c64_test_bytes_view(copy), magic, version) != NULL);
			(void)DD_EXPECT(t, copy.len == buffer.len && memcmp(copy.p, buffer.p, copy.len) == 0);
			c64_test_bytes_free(t, &copy);
		}
		dd_block_free(from_alloc, t->alloc);
	}
	c64_test_bytes_free(t, &buffer);
	refusal.make = make;
	refusal.ctx = ctx;
	dd_test_refuse_each(t, make_and_free, &refusal);
}

const c64_assembly* c64_test_assemble(dd_test* t, const char* source, const c64_assembler_options* options)
{
	dd_arena scratch;
	dd_pack pack = dd_pack_alloc(t->alloc);
	const c64_assembly* out = NULL;
	dd_status status;
	dd_arena_init_growable(&scratch, t->alloc, 0);
	status = c64_assemble(dd_string_cstr(source), options, &scratch, &pack, &out);
	dd_arena_free(&scratch);
	if (!DD_EXPECT_OK(t, status))
	{
		return NULL;
	}
	return out;
}

void c64_test_assembly_free(dd_test* t, const c64_assembly* a)
{
	if (a != NULL)
	{
		dd_block_free(&a->block, t->alloc);
	}
}

c64_test_bytes c64_test_make_prg(dd_test* t, uint16_t origin, dd_view_u8 data, bool basic_stub)
{
	const size_t size = c64_prg_size(origin, data.len, basic_stub);
	c64_test_bytes prg = c64_test_bytes_alloc(t, size);
	size_t written = 0;
	if (prg.p == NULL)
	{
		return prg;
	}
	if (!DD_EXPECT_OK(t, c64_make_prg(origin, data, basic_stub, dd_slice_u8_make(prg.p, prg.len), &written)) ||
	    !DD_EXPECT_EQ_U64(t, size, written))
	{
		c64_test_bytes_free(t, &prg);
	}
	return prg;
}

c64_test_basic c64_test_tokenize_basic(dd_test* t, const char* source)
{
	c64_test_basic r;
	c64_basic_result sized;
	c64_basic_result written;
	dd_arena scratch;
	memset(&r, 0, sizeof r);
	dd_arena_init_growable(&scratch, t->alloc, 0);
	if (DD_EXPECT_OK(t, c64_tokenize_basic_size(dd_string_cstr(source), &scratch, &sized)))
	{
		r.ok = sized.ok;
		r.line_count = sized.line_count;
		if (sized.ok)
		{
			r.prg = c64_test_bytes_alloc(t, sized.prg_size);
			if (r.prg.p != NULL && !DD_EXPECT_OK(t, c64_tokenize_basic(dd_string_cstr(source), &scratch,
			                                                           dd_slice_u8_make(r.prg.p, r.prg.len), &written)))
			{
				c64_test_bytes_free(t, &r.prg);
				r.ok = false;
			}
		}
	}
	dd_arena_free(&scratch);
	return r;
}

double c64_test_rms(dd_view_f64 samples)
{
	double sum = 0.0;
	if (samples.len == 0)
	{
		return 0.0;
	}
	for (size_t i = 0; i < samples.len; ++i)
	{
		sum += samples.p[i] * samples.p[i];
	}
	return sqrt(sum / (double)samples.len);
}
