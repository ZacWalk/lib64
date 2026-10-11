#ifndef C64_TEST_H
#define C64_TEST_H

/* lib64 by Zac Walker
 *
 * What the suites share: machines and pictures from the test's tally, the way into a machine's state - which the suites
 * drive directly where a host cannot - and the media, programs and keys they build. Everything allocated comes from
 * t->alloc and is given back by the matching call, so the runner's leak check covers the library and the suite alike.
 */

#include "dd_test.h"

#include "lib64/assembler.h"
#include "lib64/basic.h"
#include "lib64/debug.h"
#include "lib64/keyboard.h"
#include "lib64/listing.h"
#include "lib64/machine.h"
#include "lib64/media.h"
#include "lib64/roms.h"
#include "lib64/sid.h"
#include "lib64/sid_analysis.h"
#include "lib64/video.h"

#include "machine_state.h"

enum
{
	C64_TEST_EXECUTION_STEP = 100000,
	C64_TEST_BOOT_CYCLE_LIMIT = 5000000,
	C64_TEST_COMMAND_CYCLE_LIMIT = 2000000,
	/* The left and top borders of the picture, (384 - 320) / 2 and (272 - 200) / 2. */
	C64_TEST_BORDER_X = 32,
	C64_TEST_BORDER_Y = 36,
	C64_TEST_D64_SIZE = 174848
};

/* The suites' machines: the ROMs lib64 ships, the full trace ring and the profiler. */
c64_config c64_test_config(void);
/* A machine of config from the test's allocator, or null with the test failed. */
c64_machine* c64_test_machine_with(dd_test* t, const c64_config* config);
c64_machine* c64_test_machine(dd_test* t);
void c64_test_free(dd_test* t, c64_machine* m);

/* An I/O register or colour RAM cell, in the chip's own storage, bypassing the bus and its side effects. */
uint8_t* c64_test_io(c64_machine* m, uint16_t address);

/* A frame's pixels from the test's allocator, which a machine is given to draw into. */
typedef struct c64_test_picture
{
	uint32_t* pixels; /* C64_FRAME_WIDTH by C64_FRAME_HEIGHT, rows C64_FRAME_WIDTH apart */
	dd_image_slice slice;
} c64_test_picture;

bool c64_test_picture_open(dd_test* t, c64_test_picture* p);
void c64_test_picture_close(dd_test* t, c64_test_picture* p);
/* A machine and a picture it draws into, for the suites that look at what the VIC-II drew. */
c64_machine* c64_test_drawing_machine(dd_test* t, c64_test_picture* p);
void c64_test_free_drawing(dd_test* t, c64_machine* m, c64_test_picture* p);
uint32_t c64_test_pixel(const c64_test_picture* p, int32_t x, int32_t y);

/* The VIC-II alone, run from the top of a frame to the end of a raster line with the CPU still, drawing each line as a
   frame does: its bad lines and sprite DMA bring it to the line from the registers and memory as they stand. */
void c64_test_draw_through(c64_machine* m, int32_t line);

/* A machine for the CPU's cases: RAM everywhere, no ROM or I/O banked in. */
c64_machine* c64_test_cpu_machine(dd_test* t);
/* Loads code at $0200, appends a JMP-to-self trap, and runs from it with A, X and Y zero, SP $FD and only the constant
   flag set, until it traps. */
void c64_test_cpu_run(c64_machine* m, dd_view_u8 code);

/* The screen and the keyboard, as a user meets them. */
bool c64_test_screen_contains(const c64_machine* m, const char* text);
bool c64_test_run_until_screen_contains(c64_machine* m, const char* text, int32_t cycle_limit);
/* Runs as a GUI's 50 Hz timer does: the periodic interrupt, then a frame's worth of cycles, repeatedly. */
void c64_test_run_app_style_ticks(c64_machine* m, int32_t ticks);
/* A key typed straight into the KERNAL's keyboard buffer, a PETSCII code - an ASCII letter as the upper case a C64 types -
   when the buffer has room. */
void c64_test_add_char(c64_machine* m, uint8_t c);
void c64_test_type_line(c64_machine* m, const char* text);
/* Keys pressed together at their positions, then let go, as a host presses them, with frames after for the KERNAL's
   scan to take them. */
typedef struct c64_test_keys
{
	const c64_key* p;
	size_t len;
} c64_test_keys;

void c64_test_tap_keys(c64_machine* m, c64_test_keys keys);

/* A name as the drives compare it: typed text as PETSCII. */
typedef struct c64_test_name
{
	uint8_t bytes[64];
	size_t len;
} c64_test_name;

c64_test_name c64_test_petscii(const char* text);
dd_view_u8 c64_test_name_view(const c64_test_name* name);
dd_view_u8 c64_test_text(const char* text);
dd_string c64_test_string(const char* text);
bool c64_test_string_is(dd_string s, const char* text);

/* Packed results from the test's allocator, freed with dd_block_free against it. */
const c64_disk_directory* c64_test_read_disk_directory(dd_test* t, dd_view_u8 image);
const c64_tape_directory* c64_test_read_tape_directory(dd_test* t, dd_view_u8 tape);
bool c64_test_has_entry_starting_with(const c64_disk_directory* directory, const char* prefix);

/* A file read from a disk or a tape, as an application reads one: a size query, then a read into memory of that size
   from the test's allocator. */
typedef struct c64_test_file
{
	dd_status status;
	uint8_t* p;
	size_t len;
	size_t cap;
} c64_test_file;

c64_test_file c64_test_read_disk_file(dd_test* t, dd_view_u8 image, dd_view_u8 name, c64_name_match match);
c64_test_file c64_test_read_tape_file(dd_test* t, dd_view_u8 tape, dd_view_u8 name, c64_name_match match);
void c64_test_file_free(dd_test* t, c64_test_file* file);
dd_view_u8 c64_test_file_view(const c64_test_file* file);

/* Writes text's bytes at at in file, without a terminator: a field of a file the test builds, which must hold them. */
void c64_test_put_text(dd_slice_u8 file, size_t at, const char* text);

/* Bytes the test builds, in memory from its allocator. */
typedef struct c64_test_bytes
{
	uint8_t* p;
	size_t len;
} c64_test_bytes;

c64_test_bytes c64_test_bytes_alloc(dd_test* t, size_t len);
c64_test_bytes c64_test_bytes_copy(dd_test* t, dd_view_u8 v);
void c64_test_bytes_free(dd_test* t, c64_test_bytes* b);
dd_view_u8 c64_test_bytes_view(c64_test_bytes b);

/* 10 PRINT "<text>" as a .prg loading at BASIC's start, $0801, into out: its size, 0 when out is too small. */
size_t c64_test_basic_print(const char* text, dd_slice_u8 out);

/* A 35-track D64 whose directory's first sector lists the programs given, in order, each stored in one sector of
   track 1. */
typedef struct c64_test_disk_file
{
	const char* name;
	dd_view_u8 prg;
} c64_test_disk_file;

typedef struct c64_test_disk_files
{
	const c64_test_disk_file* p;
	size_t len;
} c64_test_disk_files;

c64_test_bytes c64_test_make_d64(dd_test* t, c64_test_disk_files files);

/* What a CRT's header and CHIP packets say, read independently of the emulator. */
typedef struct c64_test_crt
{
	bool valid;
	uint16_t hardware_type;
	size_t chip_count;
	size_t rom_size;
} c64_test_crt;

c64_test_crt c64_test_inspect_crt(dd_view_u8 data);

/* Makes a packed result into pack, taking the scratch it needs from a growable arena over alloc, which it frees before
   it returns. */
typedef dd_status c64_test_make_fn(void* ctx, const dd_allocator* alloc, dd_pack* pack, const dd_block** out);

/* Takes a packed result each way a caller may: measured into no buffer, which is DD_TOO_SMALL with the size needed;
   into a buffer of that size; from the test's allocator, copied with memcpy and read back with dd_block_check, the same
   bytes as the buffer's, and freed with dd_block_free; and with each allocation in turn refused (dd_test_refuse_each). */
void c64_test_packed(dd_test* t, c64_test_make_fn* make, void* ctx, uint32_t magic, uint32_t version);

/* An assembly from the test's allocator, with its drafts in a growable arena over it; null, with the test failed, when
   the call fails. */
const c64_assembly* c64_test_assemble(dd_test* t, const char* source, const c64_assembler_options* options);
void c64_test_assembly_free(dd_test* t, const c64_assembly* a);
/* A program in .prg form, into memory from the test's allocator. */
c64_test_bytes c64_test_make_prg(dd_test* t, uint16_t origin, dd_view_u8 data, bool basic_stub);

/* A BASIC program tokenized into memory from the test's allocator. */
typedef struct c64_test_basic
{
	bool ok;
	uint32_t line_count;
	c64_test_bytes prg;
} c64_test_basic;

c64_test_basic c64_test_tokenize_basic(dd_test* t, const char* source);

/* The root mean square of samples. */
double c64_test_rms(dd_view_f64 samples);

/* The suites, which lib64_tests_main.c runs. */
extern const dd_test_suite c64_cpu_suite;
extern const dd_test_suite c64_vic_suite;
extern const dd_test_suite c64_cia_suite;
extern const dd_test_suite c64_sid_audio_suite;
extern const dd_test_suite c64_sid_suite;
extern const dd_test_suite c64_asm_suite;
extern const dd_test_suite c64_listing_suite;
extern const dd_test_suite c64_machine_suite;
extern const dd_test_suite c64_media_suite;
extern const dd_test_suite c64_formats_suite;
extern const dd_test_suite c64_debug_suite;
extern const dd_test_suite c64_sid_render_suite;

#endif
