/* lib64 by Zac Walker
 *
 * The machine and what runs it: opening assembly and BASIC sources, raw binaries and C64 media as a user would; the
 * media the machine holds, in blocks of the app's; reset, eject, pause and the debugger's steps; and the emulator's own
 * thread, which runs a PAL frame whenever the sound stream has room for its sound - by the clock without one - and
 * hands each frame to the window through a three-way swap and a post.
 */

#include "app.h"

#include "libdesktop/sys/system.h"

#include "libdesktop/platform/audio.h"
#include "libdesktop/platform/post.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/file.h"
#include "libdesktop/sys/path.h"
#include "libdesktop/sys/time.h"
#include "libdesktop/text/compare.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum
{
	INCLUDES = 64 /* the files an assembly's INCLUDE and INCBIN read whose text the debugger keeps */
};

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

const char* app8_status_text(dd_status status)
{
	switch (status)
	{
	case DD_OK: return "Done.";
	case DD_INVALID_ARGUMENT: return "That was not asked properly.";
	case DD_UNSUPPORTED: return "lib64 does not know this kind of file.";
	case DD_MALFORMED: return "The file is damaged.";
	case DD_TRUNCATED: return "The file is cut short.";
	case DD_TOO_LARGE: return "The file is too large.";
	case DD_TOO_SMALL: return "There is no room for it.";
	case DD_NO_MEMORY: return "Out of memory.";
	case DD_LIMIT: return "A table of the machine's is full.";
	case DD_NOT_FOUND: return "No such file or entry.";
	case DD_EXISTS: return "It is there already.";
	case DD_ACCESS_DENIED: return "Access was refused.";
	case DD_IS_DIRECTORY: return "That is a folder.";
	case DD_NOT_DIRECTORY: return "That is not a folder.";
	case DD_NOT_EMPTY: return "The folder is not empty.";
	case DD_CHANGED: return "It was made with other media.";
	case DD_IO: return "It could not be read or written.";
	case DD_REFUSED: return "It was refused.";
	case DD_CANCELLED: return "It was cancelled.";
	case DD_TIMEOUT: return "It took too long.";
	}
	return "It failed.";
}

const char* app8_media_kind_name(uint32_t kind)
{
	switch (kind)
	{
	case C64_MEDIA_DISK: return "disk";
	case C64_MEDIA_TAPE:
	case C64_MEDIA_TAP: return "tape";
	case C64_MEDIA_CARTRIDGE: return "cartridge";
	case C64_MEDIA_PROGRAM: return "program";
	case C64_MEDIA_SID: return "tune";
	default: return "";
	}
}

const char* app8_stop_reason_name(c64_stop_reason reason)
{
	switch (reason)
	{
	case C64_STOP_NONE: return "none";
	case C64_STOP_BREAKPOINT: return "breakpoint";
	case C64_STOP_WATCHPOINT: return "watchpoint";
	case C64_STOP_BRK: return "brk";
	case C64_STOP_JAM: return "jam";
	case C64_STOP_RASTER: return "raster";
	case C64_STOP_STEP_DONE: return "step_done";
	case C64_STOP_CYCLE_LIMIT: return "cycle_limit";
	}
	return "none";
}

const char* app8_space_name(c64_memory_space space)
{
	switch (space)
	{
	case C64_MEMORY_CPU: return "cpu";
	case C64_MEMORY_RAM: return "ram";
	case C64_MEMORY_COLOR: return "color";
	case C64_MEMORY_VIC: return "vic";
	case C64_MEMORY_CIA1: return "cia1";
	case C64_MEMORY_CIA2: return "cia2";
	case C64_MEMORY_SID: return "sid";
	}
	return "cpu";
}

bool app8_parse_space(dd_string name, c64_memory_space* out)
{
	if (name.len == 0 || txt_icmp(name, cstr("cpu")) == 0)
	{
		*out = C64_MEMORY_CPU;
	}
	else if (txt_icmp(name, cstr("ram")) == 0)
	{
		*out = C64_MEMORY_RAM;
	}
	else if (txt_icmp(name, cstr("color")) == 0 || txt_icmp(name, cstr("colour")) == 0)
	{
		*out = C64_MEMORY_COLOR;
	}
	else if (txt_icmp(name, cstr("vic")) == 0)
	{
		*out = C64_MEMORY_VIC;
	}
	else if (txt_icmp(name, cstr("cia1")) == 0)
	{
		*out = C64_MEMORY_CIA1;
	}
	else if (txt_icmp(name, cstr("cia2")) == 0)
	{
		*out = C64_MEMORY_CIA2;
	}
	else if (txt_icmp(name, cstr("sid")) == 0)
	{
		*out = C64_MEMORY_SID;
	}
	else
	{
		return false;
	}
	return true;
}

void app8_watch_kind_text(uint8_t kind, char* out, size_t cap)
{
	const bool r = (kind & C64_WATCH_READ) != 0;
	const bool w = (kind & C64_WATCH_WRITE) != 0;
	const bool c = (kind & C64_WATCH_CHANGE) != 0;
	if (!r && !w && !c)
	{
		(void)snprintf(out, cap, "none");
		return;
	}
	(void)snprintf(out, cap, "%s%s%s%s%s", r ? "read" : "", r && w ? "+" : "", w ? "write" : "",
	               (r || w) && c ? "+" : "", c ? "change" : "");
}

void app8_flags_text(uint8_t status, char out[9])
{
	static const char names[] = "NV-BDIZC";
	int i;
	for (i = 0; i < 8; ++i)
	{
		out[i] = (status & (0x80u >> i)) != 0 ? names[i] : '.';
	}
	out[8] = 0;
}

/* ---- Files ------------------------------------------------------------------------------------------------------- */

/* A file's bytes, from the arena where one is given, else a block of the app's; and why not, where they could not be
   read. */
bool app8_read_file(dd_string path, dd_arena* arena, app8_bytes* out, char* why, size_t why_cap)
{
	app8_state* a = app8();
	size_t size = 0;
	size_t again = 0;
	uint8_t* bytes;
	dd_status status = sys_file_read_all(path, dd_slice_u8_make(NULL, 0), &size, NULL);
	memset(out, 0, sizeof *out);
	if (status == DD_OK || (status == DD_TOO_SMALL && size == 0))
	{
		(void)snprintf(why, why_cap, "The file is empty.");
		return false;
	}
	if (status != DD_TOO_SMALL)
	{
		(void)snprintf(why, why_cap, "Cannot open that file.");
		return false;
	}
	if (size > (size_t)APP8_MAX_FILE)
	{
		(void)snprintf(why, why_cap, "The file is too big to be C64 media.");
		return false;
	}
	bytes = arena != NULL ? (uint8_t*)dd_arena_alloc_uninit(arena, size, 8) : (uint8_t*)dd_alloc(a->alloc, size);
	if (bytes == NULL)
	{
		(void)snprintf(why, why_cap, "Out of memory.");
		return false;
	}
	status = sys_file_read_all(path, dd_slice_u8_make(bytes, size), &again, NULL);
	if (status != DD_OK || again != size)
	{
		if (arena == NULL)
		{
			dd_free(a->alloc, bytes, size);
		}
		(void)snprintf(why, why_cap, "Cannot read that file.");
		return false;
	}
	out->p = bytes;
	out->len = size;
	return true;
}

void app8_free_bytes(app8_bytes* b)
{
	if (b->p != NULL)
	{
		dd_free(app8()->alloc, b->p, b->len);
	}
	b->p = NULL;
	b->len = 0;
}

bool app8_write_file(dd_string path, dd_view_u8 data, char* why, size_t why_cap)
{
	sys_open_mode mode;
	sys_file file;
	size_t done = 0;
	dd_status status;
	memset(&mode, 0, sizeof mode);
	mode.access = (uint32_t)SYS_ACCESS_WRITE;
	mode.disposition = SYS_CREATE_ALWAYS;
	mode.share = (uint32_t)SYS_SHARE_READ;
	memset(&file, 0, sizeof file);
	if (sys_file_open(path, mode, &file, NULL) != DD_OK)
	{
		(void)snprintf(why, why_cap, "Cannot open output file for writing: %.*s", (int)path.len, (const char*)path.p);
		return false;
	}
	status = data.len == 0 ? DD_OK : sys_file_write_at(&file, 0, data, &done, NULL);
	sys_file_close(&file);
	if (status != DD_OK || done != data.len)
	{
		(void)snprintf(why, why_cap, "Failed writing output file: %.*s", (int)path.len, (const char*)path.p);
		return false;
	}
	return true;
}

static bool extension_is(dd_string path, const char* extension)
{
	return txt_icmp(sys_path_extension(path), cstr(extension)) == 0;
}

/* A PRG has no signature, so lib64 takes most small files for one: only a file named as a program - a .prg, a .p00 to
   .p99, or a name without an extension - is started as one. */
static bool named_like_program(dd_string path)
{
	const dd_string ext = sys_path_extension(path);
	if (ext.len == 0 || txt_icmp(ext, cstr(".prg")) == 0)
	{
		return true;
	}
	return ext.len == 4 && (ext.p[1] == 'p' || ext.p[1] == 'P') && ext.p[2] >= '0' && ext.p[2] <= '9' &&
	       ext.p[3] >= '0' && ext.p[3] <= '9';
}

static bool named_like_assembly(dd_string path)
{
	return extension_is(path, ".asm") || extension_is(path, ".s") || extension_is(path, ".a") ||
	       extension_is(path, ".6502");
}

static bool named_like_basic(dd_string path)
{
	return extension_is(path, ".bas");
}

/* ---- The machine ------------------------------------------------------------------------------------------------- */

static dd_image_slice picture_slice(app8_state* a)
{
	dd_image_slice picture;
	memset(&picture, 0, sizeof picture);
	picture.pixels = (uint8_t*)a->picture;
	picture.stride = (ptrdiff_t)(4 * C64_FRAME_WIDTH);
	picture.width = C64_FRAME_WIDTH;
	picture.height = C64_FRAME_HEIGHT;
	picture.format = DD_PIXEL_BGRX8;
	return picture;
}

static void stream_sink_init(app8_state* a);

static dd_status read_rom(dd_string folder, const char* name, dd_slice_u8 out, char* why, size_t why_cap)
{
	char path[APP8_PATH];
	size_t size = 0;
	dd_status status;
	const int n = snprintf(path, sizeof path, "%.*s/%s", (int)folder.len, (const char*)folder.p, name);
	if (n < 0 || (size_t)n >= sizeof path)
	{
		(void)snprintf(why, why_cap, "The ROM path is too long: %s.", name);
		return DD_TOO_LARGE;
	}
	status = sys_file_read_all(cstr(path), out, &size, NULL);
	if (status == DD_TOO_SMALL || (status == DD_OK && size != out.len))
	{
		(void)snprintf(why, why_cap, "%s must be exactly %zu bytes.", name, out.len);
		return size < out.len ? DD_TRUNCATED : DD_MALFORMED;
	}
	if (status != DD_OK)
	{
		(void)snprintf(why, why_cap, "Cannot read %s from LIB64_ROM_DIR. %s", name, app8_status_text(status));
	}
	return status;
}

/* The ROMs built into the app, or the three files in LIB64_ROM_DIR when it is set. */
static dd_status load_roms(app8_state* a, char* why, size_t why_cap)
{
	uint8_t storage[APP8_PATH];
	dd_string folder = {0};
	size_t needed;
	const dd_status env = sys_env_get(cstr("LIB64_ROM_DIR"), dd_slice_u8_make(storage, sizeof storage), &folder,
	                                  &needed, NULL);
	if (env == DD_NOT_FOUND || (env == DD_OK && folder.len == 0))
	{
		a->roms = (c64_roms){dd_view_u8_make(app8_open_kernal, C64_KERNAL_ROM_SIZE),
		                     dd_view_u8_make(app8_open_basic, C64_BASIC_ROM_SIZE),
		                     dd_view_u8_make(app8_open_characters, C64_CHARACTER_ROM_SIZE)};
		return DD_OK;
	}
	else if (env != DD_OK)
	{
		(void)snprintf(why, why_cap, "Cannot read LIB64_ROM_DIR. %s", app8_status_text(env));
		return env;
	}
	const dd_slice_u8 kernal = dd_slice_u8_make(a->kernal_rom, sizeof a->kernal_rom);
	const dd_slice_u8 basic = dd_slice_u8_make(a->basic_rom, sizeof a->basic_rom);
	const dd_slice_u8 characters = dd_slice_u8_make(a->character_rom, sizeof a->character_rom);
	dd_status status = read_rom(folder, "kernal.rom", kernal, why, why_cap);
	if (status == DD_OK)
	{
		status = read_rom(folder, "basic.rom", basic, why, why_cap);
	}
	if (status == DD_OK)
	{
		status = read_rom(folder, "char.rom", characters, why, why_cap);
	}
	if (status == DD_OK)
	{
		a->roms = (c64_roms){dd_slice_u8_view(kernal), dd_slice_u8_view(basic), dd_slice_u8_view(characters)};
	}
	return status;
}

dd_status app8_machine_begin(char* why, size_t why_cap)
{
	app8_state* a = app8();
	c64_config config;
	dd_status status = load_roms(a, why, why_cap);
	if (status != DD_OK)
	{
		return status;
	}
	app8_symbols_init(&a->symbols[0], a->alloc);
	app8_symbols_init(&a->symbols[1], a->alloc);
	status = sys_event_init(&a->wake, false, false, NULL);
	if (status != DD_OK)
	{
		return status;
	}
	memset(&config, 0, sizeof config);
	config.roms = a->roms;
	/* The trace and the profiler its traps and profiles use. */
	config.trace_capacity = C64_TRACE_MAX_CAPACITY;
	config.profiler = true;
	status = c64_machine_create(&config, a->alloc, &a->machine);
	if (status != DD_OK)
	{
		return status;
	}
	(void)c64_machine_set_picture(a->machine, picture_slice(a));
	c64_machine_exec(a->machine, 3000000);
	c64_machine_set_audio_enabled(a->machine, true);
	c64_machine_set_audio_sample_rate(a->machine, APP8_SAMPLE_RATE);
	a->frame_write = 0;
	a->frame_ready = 1;
	a->frame_read = 2;
	stream_sink_init(a);
	app8_pacer_init(&a->pacer, app8_frames_per_second, NULL);
	app8_capture_frame_locked();
	return DD_OK;
}

void app8_machine_end(void)
{
	app8_state* a = app8();
	size_t i;
	app8_thread_stop();
	app8_audio_stop();
	if (a->machine != NULL)
	{
		c64_machine_destroy(a->machine, a->alloc);
		a->machine = NULL;
	}
	for (i = 0; i < APP8_HOLDS; ++i)
	{
		app8_free_bytes(&a->held[i]);
	}
	for (i = 0; i < APP8_SNAPSHOTS; ++i)
	{
		app8_free_bytes(&a->snapshots[i].bytes);
		app8_free_bytes(&a->memory_snapshots[i].bytes);
	}
	app8_free_bytes(&a->last_open.source);
	app8_symbols_free(&a->symbols[0]);
	app8_symbols_free(&a->symbols[1]);
	sys_event_destroy(&a->wake);
}

/* The machine now holds bytes for role, in place of what it held for it before, which is given back. */
static void hold(app8_hold role, app8_bytes* bytes)
{
	app8_state* a = app8();
	app8_free_bytes(&a->held[role]);
	a->held[role] = *bytes;
	bytes->p = NULL;
	bytes->len = 0;
}

static app8_hold role_of(c64_media_kind kind)
{
	switch (kind)
	{
	case C64_MEDIA_DISK: return APP8_HOLD_DISK;
	case C64_MEDIA_CARTRIDGE: return APP8_HOLD_CARTRIDGE;
	case C64_MEDIA_SID: return APP8_HOLD_TUNE;
	case C64_MEDIA_TAPE:
	case C64_MEDIA_PROGRAM:
	case C64_MEDIA_G64:
	case C64_MEDIA_LYNX:
	case C64_MEDIA_ZIPCODE:
	case C64_MEDIA_TAP:
	case C64_MEDIA_UNKNOWN: return APP8_HOLD_PROGRAM;
	}
	return APP8_HOLD_PROGRAM;
}

void app8_discard_audio_locked(void)
{
	app8_state* a = app8();
	size_t written = 0;
	if (c64_machine_generate_audio(a->machine, (dd_slice_i16){a->pcm, (size_t)APP8_PCM}, &written) != DD_OK)
	{
		/* A long debugger step may exceed the buffer. Drop the span so it cannot block every later frame. */
		c64_machine_set_audio_enabled(a->machine, true);
	}
}

void app8_apply_joystick_locked(void)
{
	app8_state* a = app8();
	const app8_arrows mode = (app8_arrows)sys_atomic_load_u32(&a->arrows);
	const uint32_t keys = mode == APP8_CURSOR
	                          ? 0u
	                          : sys_atomic_load_u32(&a->joystick) | sys_atomic_exchange_u32(&a->taps, 0);
	const uint32_t p1 = sys_atomic_load_u32(&a->agent_joy1) | (mode == APP8_JOYSTICK1 ? keys : 0u);
	const uint32_t p2 = sys_atomic_load_u32(&a->agent_joy2) | (mode == APP8_JOYSTICK2 ? keys : 0u);
	c64_machine_set_joystick(a->machine, 1, (uint8_t)(p1 & 0xFFu));
	c64_machine_set_joystick(a->machine, 2, (uint8_t)(p2 & 0xFFu));
}

void app8_send_key(c64_key key, bool pressed)
{
	app8_state* a = app8();
	const c64_key_chord chord = c64_key_positions(key);
	uint32_t i;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (sys_atomic_load_u32(&a->paused) != 0)
	{
		c64_machine_flush_keys(a->machine);
		for (i = 0; i < chord.count && i < 2; ++i)
		{
			c64_machine_set_key(a->machine, chord.positions[i].row, chord.positions[i].col, pressed);
		}
	}
	else
	{
		for (i = 0; i < chord.count && i < 2; ++i)
		{
			c64_machine_queue_key(a->machine, chord.positions[i].row, chord.positions[i].col, pressed);
		}
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
}

static bool debug_visible(app8_state* a)
{
	return (app8_mode)sys_atomic_load_u32(&a->mode) != APP8_PLAY;
}

void app8_capture_frame_locked(void)
{
	app8_state* a = app8();
	app8_frame* target = &a->frames[a->frame_write];
	uint32_t t;
	memcpy(target->pixels, a->picture, sizeof target->pixels);
	if (debug_visible(a))
	{
		c64_machine_capture_debug(a->machine, &target->debug);
	}
	/* frame_lock inside machine_lock, the one order the two are taken in. */
	sys_mutex_lock_exclusive(&a->frame_lock);
	t = a->frame_write;
	a->frame_write = a->frame_ready;
	a->frame_ready = t;
	a->frame_fresh = true;
	sys_mutex_unlock_exclusive(&a->frame_lock);
}

bool app8_take_frame(void)
{
	app8_state* a = app8();
	uint32_t t;
	sys_mutex_lock_exclusive(&a->frame_lock);
	if (!a->frame_fresh)
	{
		sys_mutex_unlock_exclusive(&a->frame_lock);
		return false;
	}
	t = a->frame_ready;
	a->frame_ready = a->frame_read;
	a->frame_read = t;
	a->frame_fresh = false;
	sys_mutex_unlock_exclusive(&a->frame_lock);
	return true;
}

bool app8_user_traps_locked(void)
{
	app8_state* a = app8();
	return c64_machine_breakpoint_count(a->machine) != 0 || c64_machine_watchpoint_count(a->machine) != 0 ||
	       c64_machine_break_on_brk(a->machine);
}

/* The sound's clock starts again: what the stream held is dropped, and the machine makes sound. */
static void reset_audio_clock_locked(app8_state* a)
{
	if (a->pacer.sink != NULL)
	{
		a->pacer.sink->stop(a->pacer.sink->ctx);
	}
	c64_machine_set_audio_enabled(a->machine, true);
}

static void capture_opened_locked(app8_state* a, bool sid_playing)
{
	reset_audio_clock_locked(a);
	/* The emulator can finish a tune as soon as the lock is released. */
	(void)sys_atomic_add_u32(&a->media_generation, 1);
	sys_atomic_store_u32(&a->sid_playing, sid_playing ? 1u : 0u);
	app8_capture_frame_locked();
}

/* Boots a freshly reset C64 until BASIC's READY. prompt appears and the KERNAL is outside any ROM IRQ. */
static void boot_to_ready_locked(app8_state* a)
{
	static const uint8_t ready[] = {18, 5, 1, 4, 25, 46}; /* "READY." */
	int frame;
	c64_machine_reset(a->machine);
	for (frame = 0; frame < 300; ++frame)
	{
		uint32_t at;
		c64_machine_exec_frame(a->machine);
		for (at = 0x0400; at <= 0x07E7 - 6; ++at)
		{
			bool matched = true;
			uint32_t k;
			for (k = 0; k < 6; ++k)
			{
				if ((c64_machine_peek_space(a->machine, C64_MEMORY_RAM, (uint16_t)(at + k)) & 0x7Fu) != ready[k])
				{
					matched = false;
					break;
				}
			}
			if (matched)
			{
				/* Leave any KERNAL IRQ currently running, so the program enters with I clear, as SYS does. */
				int n;
				for (n = 0; n < 4000; ++n)
				{
					const c64_cpu_registers r = c64_machine_registers(a->machine);
					const bool in_rom = (r.pc >= 0xA000 && r.pc < 0xC000) || r.pc >= 0xE000;
					if ((r.status & 0x04u) == 0 || !in_rom)
					{
						break;
					}
					c64_machine_exec(a->machine, 4);
				}
				return;
			}
		}
	}
}

/* Loads segments into RAM and enters entry as SYS does, with BASIC's warm-start vector as the return address. */
static void enter_code_locked(app8_state* a, uint16_t entry, const app8_segment* segments, size_t count)
{
	c64_cpu_registers regs;
	const uint8_t* basic = a->roms.basic.p;
	const uint16_t ret = (uint16_t)((basic[2] | (uint32_t)basic[3] << 8) - 1u);
	size_t i;
	for (i = 0; i < count; ++i)
	{
		c64_machine_load_ram(a->machine, segments[i].origin, segments[i].bytes);
	}
	regs = c64_machine_registers(a->machine);
	c64_machine_poke(a->machine, C64_MEMORY_RAM, (uint16_t)(0x0100u + regs.sp), (uint8_t)(ret >> 8));
	regs.sp = (uint8_t)(regs.sp - 1u);
	c64_machine_poke(a->machine, C64_MEMORY_RAM, (uint16_t)(0x0100u + regs.sp), (uint8_t)(ret & 0xFFu));
	regs.sp = (uint8_t)(regs.sp - 1u);
	regs.pc = entry;
	regs.status = (uint8_t)((regs.status & ~0x0Cu) | 0x20u); /* I and D clear */
	c64_machine_set_registers(a->machine, regs);
	c64_machine_clear_trace(a->machine);
	memset(&a->last_stop, 0, sizeof a->last_stop);
}

/* Runs the program entered: paused at its entry, or a frame of it, which a trap may stop. */
static void run_entered_locked(app8_state* a, app8_start start, app8_outcome* out)
{
	c64_debug_event ev;
	if (start == APP8_START_PAUSE)
	{
		sys_atomic_store_u32(&a->paused, 1);
		return;
	}
	sys_atomic_store_u32(&a->paused, 0);
	app8_apply_joystick_locked();
	ev = c64_machine_exec_frame_debug(a->machine, false);
	app8_discard_audio_locked();
	(void)sys_atomic_add_uptr(&a->emu_frames, 1);
	if (c64_debug_event_stopped(ev))
	{
		out->stop = ev;
		a->last_stop = ev;
		sys_atomic_store_u32(&a->paused, 1);
	}
}

/* The boot and the load run at once rather than at the C64's speed: nobody waits for them. */
static void finish_autostart_locked(app8_state* a)
{
	int frame;
	for (frame = 0; frame < APP8_MAX_START_FRAMES && c64_machine_autostarting(a->machine); ++frame)
	{
		c64_machine_exec_frame(a->machine);
	}
}

static void set_sid_model_locked(app8_state* a, const app8_open_spec* spec)
{
	if (spec->has_sid_model)
	{
		c64_machine_set_sid_model(a->machine,
		                          spec->sid_model == (uint32_t)C64_SID_MOS8580 ? C64_SID_MOS8580 : C64_SID_MOS6581);
	}
}

static void eject_cartridge_locked(app8_state* a)
{
	c64_machine_eject_crt(a->machine);
	app8_free_bytes(&a->held[APP8_HOLD_CARTRIDGE]);
}

/* What was opened shows: its name and kind, and the frame it left. */
static void opened(app8_state* a, dd_string name, c64_media_kind kind)
{
	const size_t n = name.len < sizeof a->media - 1 ? name.len : sizeof a->media - 1;
	if (n != 0)
	{
		memcpy(a->media, name.p, n);
	}
	a->media[n] = 0;
	a->media_kind = (uint32_t)kind;
	app8_present_frame();
	app8_redraw_panel();
	app8_update_title();
	app8_update_commands();
}

/* ---- Keeping the spec for Reload --------------------------------------------------------------------------------- */

static void copy_z(char* to, size_t cap, dd_string from)
{
	const size_t n = from.len < cap - 1 ? from.len : cap - 1;
	if (n != 0)
	{
		memcpy(to, from.p, n);
	}
	to[n] = 0;
}

static void keep_spec(app8_state* a, const app8_open_spec* spec)
{
	app8_kept_spec* k = &a->last_open;
	/* A reload opens the kept spec itself, which stays as it is. */
	if (k->valid && spec->path.p == (const uint8_t*)k->path)
	{
		return;
	}
	copy_z(k->path, sizeof k->path, spec->path);
	copy_z(k->format, sizeof k->format, spec->format);
	copy_z(k->entry, sizeof k->entry, spec->entry);
	copy_z(k->symbols_path, sizeof k->symbols_path, spec->symbols_path);
	app8_free_bytes(&k->source);
	if (spec->source.len != 0)
	{
		k->source.p = (uint8_t*)dd_alloc(a->alloc, spec->source.len);
		if (k->source.p != NULL)
		{
			memcpy(k->source.p, spec->source.p, spec->source.len);
			k->source.len = spec->source.len;
		}
	}
	k->song = spec->song;
	k->sid_model = spec->sid_model;
	k->has_sid_model = spec->has_sid_model;
	k->load_address = spec->load_address;
	k->has_load_address = spec->has_load_address;
	/* Source text that could not be kept leaves nothing to reload. */
	k->valid = k->source.len == spec->source.len;
}

static app8_open_spec kept_spec(const app8_kept_spec* k)
{
	app8_open_spec spec;
	memset(&spec, 0, sizeof spec);
	spec.path = dd_string_make((const uint8_t*)k->path, strlen(k->path));
	spec.format = dd_string_cstr(k->format);
	spec.entry = dd_string_cstr(k->entry);
	spec.symbols_path = dd_string_cstr(k->symbols_path);
	spec.source = dd_string_make(k->source.p, k->source.len);
	spec.song = k->song;
	spec.sid_model = k->sid_model;
	spec.has_sid_model = k->has_sid_model;
	spec.load_address = k->load_address;
	spec.has_load_address = k->has_load_address;
	return spec;
}

app8_open_spec app8_kept_open(void)
{
	return kept_spec(&app8()->last_open);
}

/* ---- Traps set by expression ------------------------------------------------------------------------------------- */

uint32_t app8_add_breakpoint_locked(uint16_t address, bool temporary, uint32_t ignore_count)
{
	uint32_t id = 0;
	return c64_machine_add_breakpoint(app8()->machine, address, temporary, ignore_count, &id) == DD_OK ? id : 0;
}

uint32_t app8_add_watchpoint_locked(uint16_t start, uint16_t end, uint8_t kind, bool has_match, uint8_t match)
{
	uint32_t id = 0;
	return c64_machine_add_watchpoint(app8()->machine, start, end, kind, has_match, match, &id) == DD_OK ? id : 0;
}

static void note_unresolved(app8_outcome* out, const char* what, const char* expr, const char* why)
{
	if (out != NULL && out->unresolved_count < APP8_UNRESOLVED)
	{
		(void)snprintf(out->unresolved[out->unresolved_count], sizeof out->unresolved[0], "%s %s: %s", what, expr, why);
		out->unresolved_count += 1;
	}
}

void app8_rebind_traps_locked(app8_outcome* out)
{
	app8_state* a = app8();
	const app8_symbols* syms = app8_syms();
	uint32_t kept = 0;
	uint32_t i;
	char why[APP8_UNRESOLVED_TEXT - APP8_EXPR - 16];
	c64_machine_clear_breakpoints(a->machine);
	c64_machine_clear_watchpoints(a->machine);
	for (i = 0; i < a->bp_count; ++i)
	{
		app8_symbolic_bp bp = a->bps[i];
		uint16_t address = 0;
		if (bp.temporary)
		{
			continue;
		}
		if (app8_resolve(syms, cstr(bp.expr), &address, why, sizeof why))
		{
			bp.id = app8_add_breakpoint_locked(address, false, bp.ignore_count);
			a->bps[kept] = bp;
			kept += 1;
			if (out != NULL)
			{
				out->rebound_traps += 1;
			}
		}
		else
		{
			note_unresolved(out, "breakpoint", bp.expr, why);
		}
	}
	a->bp_count = kept;
	kept = 0;
	for (i = 0; i < a->wp_count; ++i)
	{
		app8_symbolic_wp wp = a->wps[i];
		uint16_t start = 0;
		uint16_t end = 0;
		bool ok = app8_resolve(syms, cstr(wp.start), &start, why, sizeof why);
		if (ok)
		{
			if (wp.end[0] != 0)
			{
				ok = app8_resolve(syms, cstr(wp.end), &end, why, sizeof why);
			}
			else
			{
				const uint32_t length = wp.length != 0 ? wp.length : 1u;
				const uint32_t last = (uint32_t)start + length - 1u;
				end = (uint16_t)(last > 0xFFFFu ? 0xFFFFu : last);
			}
		}
		if (ok)
		{
			wp.id = app8_add_watchpoint_locked(start, end, wp.kind, wp.has_match, wp.match);
			a->wps[kept] = wp;
			kept += 1;
			if (out != NULL)
			{
				out->rebound_traps += 1;
			}
		}
		else
		{
			note_unresolved(out, "watchpoint", wp.start, why);
		}
	}
	a->wp_count = kept;
}

static void forget_breakpoint(app8_state* a, uint32_t id)
{
	uint32_t i;
	uint32_t kept = 0;
	for (i = 0; i < a->bp_count; ++i)
	{
		if (a->bps[i].id != id)
		{
			a->bps[kept] = a->bps[i];
			kept += 1;
		}
	}
	a->bp_count = kept;
}

void app8_toggle_breakpoint(uint16_t address)
{
	app8_state* a = app8();
	c64_breakpoint bps[C64_MAX_BREAKPOINTS];
	size_t count = 0;
	uint32_t existing = 0;
	size_t i;
	sys_mutex_lock_exclusive(&a->machine_lock);
	(void)c64_machine_breakpoints(a->machine, (c64_slice_breakpoint){bps, C64_MAX_BREAKPOINTS}, &count);
	for (i = 0; i < count; ++i)
	{
		if (bps[i].address == address)
		{
			existing = bps[i].id;
		}
	}
	if (existing != 0)
	{
		(void)c64_machine_remove_breakpoint(a->machine, existing);
		forget_breakpoint(a, existing);
	}
	else if (a->bp_count < C64_MAX_BREAKPOINTS)
	{
		app8_symbolic_bp* bp = &a->bps[a->bp_count];
		const dd_string sym = app8_exact_symbol(app8_syms(), address);
		memset(bp, 0, sizeof *bp);
		bp->id = app8_add_breakpoint_locked(address, false, 0);
		if (sym.len != 0)
		{
			copy_z(bp->expr, sizeof bp->expr, sym);
		}
		else
		{
			(void)snprintf(bp->expr, sizeof bp->expr, "$%04X", (uint32_t)address);
		}
		a->bp_count += 1;
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	app8_redraw_panel();
}

/* ---- Opening ----------------------------------------------------------------------------------------------------- */

static void failure(app8_outcome* out, const char* what, dd_status why)
{
	(void)snprintf(out->error, sizeof out->error, "%s %s", what, app8_status_text(why));
}

/* What could not be started, for the message that says so. */
static const char* start_failure(c64_media_kind kind)
{
	switch (kind)
	{
	case C64_MEDIA_SID: return "Not a valid SID file.";
	case C64_MEDIA_CARTRIDGE: return "Not a valid CRT file.";
	case C64_MEDIA_TAP: return "A TAP needs Commodore's own KERNAL to load it.";
	case C64_MEDIA_G64:
	case C64_MEDIA_LYNX: return "No disk could be made of this file.";
	case C64_MEDIA_ZIPCODE: return "This is one of the four files of a Zipcode disk.";
	case C64_MEDIA_DISK: return "The program on this disk could not be started.";
	case C64_MEDIA_TAPE: return "The program on this tape could not be started.";
	case C64_MEDIA_PROGRAM:
	case C64_MEDIA_UNKNOWN: return "Not a valid PRG file.";
	}
	return "Not a valid PRG file.";
}

/* What INCLUDE and INCBIN read, from the source's folder, kept in scratch until the assembly is done, the text of each
   file named for the debugger's source view. */
typedef struct include_reader
{
	dd_string folder;
	dd_arena* arena;
	size_t count;
	dd_string names[INCLUDES];
	dd_string texts[INCLUDES];
} include_reader;

static dd_status include_read(void* ctx, dd_string name, dd_view_u8* out)
{
	include_reader* r = (include_reader*)ctx;
	char why[128];
	char path[APP8_PATH];
	app8_bytes bytes;
	int n;
	size_t i;
	if (name.len == 0 || r->folder.len == 0)
	{
		return DD_NOT_FOUND;
	}
	n = snprintf(path, sizeof path, "%.*s/%.*s", (int)r->folder.len, (const char*)r->folder.p, (int)name.len,
	             (const char*)name.p);
	if (n <= 0 || (size_t)n >= sizeof path ||
	    !app8_read_file(dd_string_make((const uint8_t*)path, (size_t)n), r->arena, &bytes, why, sizeof why))
	{
		return DD_NOT_FOUND;
	}
	for (i = 0; i < r->count && !dd_string_eq(r->names[i], name); ++i)
	{
	}
	if (i == r->count && r->count < INCLUDES)
	{
		r->names[r->count] = dd_arena_string(r->arena, name);
		r->texts[r->count] = dd_string_make(bytes.p, bytes.len);
		r->count += 1;
	}
	*out = dd_view_u8_make(bytes.p, bytes.len);
	return DD_OK;
}

/* The source's text: the inline text, or the file's, in scratch; and the name diagnostics call it by. */
static bool source_text(app8_state* a, const app8_open_spec* spec, const char* inline_name, dd_string* text,
                        dd_string* name, app8_outcome* out)
{
	app8_bytes bytes;
	if (spec->source.len != 0)
	{
		*text = spec->source;
		*name = cstr(inline_name);
		return true;
	}
	if (!app8_read_file(spec->path, &a->scratch, &bytes, out->error, sizeof out->error))
	{
		return false;
	}
	*text = dd_string_make(bytes.p, bytes.len);
	*name = sys_path_file_name(spec->path);
	return true;
}

static void export_prg(app8_outcome* out, dd_string path, dd_view_u8 prg)
{
	if (app8_write_file(path, prg, out->error, sizeof out->error))
	{
		copy_z(out->exported_prg, sizeof out->exported_prg, path);
	}
}

static void open_assembly(app8_state* a, const app8_open_spec* spec, app8_start start, bool rebind,
                          dd_string export_path, bool basic_stub, app8_outcome* out)
{
	include_reader includes;
	c64_assembler_options options;
	const c64_assembly* assembly = NULL;
	dd_pack pack = dd_pack_alloc(a->alloc);
	dd_arena assembler_scratch;
	dd_string text;
	dd_string name;
	dd_view_u8 bytes;
	app8_symbols* next;
	app8_bytes run = {0};
	size_t run_size = 0;
	uint16_t entry;
	bool ejected;
	size_t i;
	dd_status status;
	memset(&includes, 0, sizeof includes);
	if (!source_text(a, spec, "inline.asm", &text, &name, out))
	{
		return;
	}
	includes.folder = spec->source.len != 0 ? dd_string_make(NULL, 0) : sys_path_folder(spec->path);
	includes.arena = &a->scratch;
	memset(&options, 0, sizeof options);
	options.filename = name;
	options.files.read = include_read;
	options.files.ctx = &includes;
	/* The debugger still needs the included text after the assembler restores its own scratch. */
	dd_arena_init_growable(&assembler_scratch, a->alloc, (size_t)64 * 1024);
	status = c64_assemble(text, &options, &assembler_scratch, &pack, &assembly);
	dd_arena_free(&assembler_scratch);
	if (status != DD_OK || a->scratch.failed)
	{
		if (assembly != NULL)
		{
			dd_block_free(&assembly->block, a->alloc);
		}
		(void)snprintf(out->error, sizeof out->error, "%s",
		               app8_status_text(a->scratch.failed ? DD_NO_MEMORY : status));
		return;
	}
	if (assembly->ok == 0)
	{
		const c64_assembler_error_list errors = c64_assembly_errors(assembly);
		const dd_error first = c64_assembly_error(assembly);
		const dd_string file = errors.len != 0 ? dd_block_string(&assembly->block, errors.p[0].file) : name;
		for (i = 0; i < errors.len && i < APP8_ASM_ERRORS; ++i)
		{
			app8_asm_error* e = &out->asm_errors[i];
			e->line = errors.p[i].line;
			copy_z(e->file, sizeof e->file, dd_block_string(&assembly->block, errors.p[i].file));
			copy_z(e->message, sizeof e->message, dd_block_string(&assembly->block, errors.p[i].message));
		}
		out->asm_error_count = (uint32_t)i;
		(void)snprintf(out->error, sizeof out->error, "%.*s:%" PRId32 ": %s", (int)file.len, (const char*)file.p,
		               assembly->error_line, first.text);
		dd_block_free(&assembly->block, a->alloc);
		return;
	}
	bytes = c64_assembly_bytes(assembly);
	out->assembled = true;
	out->origin = assembly->origin;
	out->assembled_bytes = bytes.len;
	{
		const c64_assembled_segment_list segments = c64_assembly_segments(assembly);
		for (i = 0; i < segments.len && i < APP8_SEGMENTS; ++i)
		{
			out->segments[i].origin = segments.p[i].origin;
			out->segments[i].size = segments.p[i].bytes.len;
		}
		out->segment_count = (uint32_t)i;
	}
	out->symbol_count = c64_assembly_symbols(assembly).len;
	if (export_path.len != 0)
	{
		const size_t size = c64_prg_size(assembly->origin, bytes.len, basic_stub);
		const dd_slice_u8 prg = dd_arena_bytes(&a->scratch, size);
		size_t written = 0;
		if (prg.p == NULL || c64_make_prg(assembly->origin, bytes, basic_stub, prg, &written) != DD_OK)
		{
			(void)snprintf(out->error, sizeof out->error, "The program could not be made.");
			dd_block_free(&assembly->block, a->alloc);
			return;
		}
		export_prg(out, export_path, dd_view_u8_make(prg.p, written));
		if (out->error[0] != 0)
		{
			dd_block_free(&assembly->block, a->alloc);
			return;
		}
	}
	if (start == APP8_START_ASSEMBLE_ONLY)
	{
		dd_block_free(&assembly->block, a->alloc);
		return;
	}

	/* The symbols first, so an entry's expression can name this assembly's. */
	next = app8_symbols_next();
	app8_symbols_hold(next, assembly, a->alloc);
	status = app8_symbols_from_assembly(next, assembly, name, text, includes.names, includes.texts, includes.count);
	if (status != DD_OK)
	{
		(void)snprintf(out->error, sizeof out->error, "%s", app8_status_text(status));
		app8_symbols_clear(next);
		return;
	}
	entry = assembly->origin;
	if (spec->entry.len != 0 && !app8_resolve(next, spec->entry, &entry, out->error, sizeof out->error))
	{
		app8_symbols_clear(next);
		return;
	}
	/* A program at BASIC's start runs as a loaded one does. It is made, and checked as the autostart checks it, before
	   the machine is touched, so a refusal leaves the machine, its cartridge and its symbols as they were. */
	if (assembly->origin == 0x0801 && start == APP8_START_RUN && spec->entry.len == 0)
	{
		dd_view_u8 program;
		dd_view_u8 title;
		run.len = c64_prg_size(assembly->origin, bytes.len, false);
		run.p = (uint8_t*)dd_alloc(a->alloc, run.len);
		status = run.p == NULL
		             ? DD_NO_MEMORY
		             : c64_make_prg(assembly->origin, bytes, false, dd_slice_u8_make(run.p, run.len), &run_size);
		if (status == DD_OK)
		{
			status = c64_read_program(dd_view_u8_make(run.p, run_size), &program, &title);
		}
		if (status != DD_OK)
		{
			app8_free_bytes(&run);
			app8_symbols_clear(next);
			failure(out, "Could not start assembled program.", status);
			return;
		}
	}

	ejected = a->cart_inserted;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (ejected)
	{
		eject_cartridge_locked(a);
	}
	set_sid_model_locked(a, spec);
	app8_symbols_commit();
	if (rebind)
	{
		app8_rebind_traps_locked(out);
	}
	if (run.p != NULL)
	{
		status = c64_machine_autostart_prg(a->machine, dd_view_u8_make(run.p, run_size));
		if (status != DD_OK)
		{
			sys_mutex_unlock_exclusive(&a->machine_lock);
			app8_free_bytes(&run);
			if (ejected)
			{
				a->cart_inserted = false;
			}
			failure(out, "Could not start assembled program.", status);
			return;
		}
		hold(APP8_HOLD_PROGRAM, &run);
		finish_autostart_locked(a);
		memset(&a->last_stop, 0, sizeof a->last_stop);
		sys_atomic_store_u32(&a->paused, 0);
	}
	else
	{
		const app8_symbols* syms = app8_syms();
		boot_to_ready_locked(a);
		enter_code_locked(a, entry, syms->segments, syms->segment_count);
		run_entered_locked(a, start, out);
	}
	capture_opened_locked(a, false);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (ejected)
	{
		a->cart_inserted = false;
	}
	keep_spec(a, spec);
	opened(a, name, C64_MEDIA_PROGRAM);
}

static void open_basic(app8_state* a, const app8_open_spec* spec, app8_start start, dd_string export_path,
                       app8_outcome* out)
{
	c64_basic_result info;
	app8_bytes prg;
	dd_string text;
	dd_string name;
	bool ejected;
	dd_status status;
	if (!source_text(a, spec, "inline.bas", &text, &name, out))
	{
		return;
	}
	memset(&info, 0, sizeof info);
	status = c64_tokenize_basic_size(text, &a->scratch, &info);
	if (status != DD_OK)
	{
		(void)snprintf(out->error, sizeof out->error, "%s", app8_status_text(status));
		return;
	}
	if (!info.ok)
	{
		(void)snprintf(out->error, sizeof out->error, "%.*s:%" PRId32 ": %s", (int)name.len, (const char*)name.p,
		               info.error_line, info.error.text);
		return;
	}
	prg.len = info.prg_size;
	prg.p = (uint8_t*)dd_alloc(a->alloc, prg.len);
	if (prg.p == NULL || c64_tokenize_basic(text, &a->scratch, dd_slice_u8_make(prg.p, prg.len), &info) != DD_OK)
	{
		app8_free_bytes(&prg);
		(void)snprintf(out->error, sizeof out->error, "The program could not be made.");
		return;
	}
	if (export_path.len != 0)
	{
		export_prg(out, export_path, dd_view_u8_make(prg.p, prg.len));
		if (out->error[0] != 0)
		{
			app8_free_bytes(&prg);
			return;
		}
	}
	if (start == APP8_START_ASSEMBLE_ONLY)
	{
		out->origin = 0x0801;
		out->assembled_bytes = prg.len >= 2 ? prg.len - 2 : 0;
		app8_free_bytes(&prg);
		return;
	}
	/* Checked as the autostart checks it before the machine is touched, so a refusal leaves it as it was. */
	{
		dd_view_u8 program;
		dd_view_u8 title;
		status = c64_read_program(dd_view_u8_make(prg.p, prg.len), &program, &title);
		if (status != DD_OK)
		{
			app8_free_bytes(&prg);
			failure(out, "Could not start BASIC program.", status);
			return;
		}
	}
	ejected = a->cart_inserted;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (ejected)
	{
		eject_cartridge_locked(a);
	}
	set_sid_model_locked(a, spec);
	status = c64_machine_autostart_prg(a->machine, dd_view_u8_make(prg.p, prg.len));
	if (status != DD_OK)
	{
		sys_mutex_unlock_exclusive(&a->machine_lock);
		app8_free_bytes(&prg);
		if (ejected)
		{
			a->cart_inserted = false;
		}
		failure(out, "Could not start BASIC program.", status);
		return;
	}
	hold(APP8_HOLD_PROGRAM, &prg);
	finish_autostart_locked(a);
	app8_symbols_clear(&a->symbols[a->symbols_current]);
	memset(&a->last_stop, 0, sizeof a->last_stop);
	sys_atomic_store_u32(&a->paused, start == APP8_START_PAUSE ? 1u : 0u);
	capture_opened_locked(a, false);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (ejected)
	{
		a->cart_inserted = false;
	}
	keep_spec(a, spec);
	opened(a, name, C64_MEDIA_PROGRAM);
}

/* An external symbol file read into the table not in force, for the media it describes. */
static bool external_symbols(app8_state* a, const app8_open_spec* spec, app8_outcome* out)
{
	app8_bytes text;
	app8_symbols* next;
	dd_status status;
	if (!app8_read_file(spec->symbols_path, &a->scratch, &text, out->error, sizeof out->error))
	{
		return false;
	}
	next = app8_symbols_next();
	status = app8_symbols_from_file(next, dd_string_make(text.p, text.len), sys_path_file_name(spec->symbols_path));
	if (status != DD_OK)
	{
		(void)snprintf(out->error, sizeof out->error, "%s",
		               status == DD_MALFORMED ? "Invalid JSON symbol file." : app8_status_text(status));
		app8_symbols_clear(next);
		return false;
	}
	return true;
}

/* A raw binary at the load address the spec names: copied into memory and entered. */
static void open_binary(app8_state* a, const app8_open_spec* spec, app8_start start, bool rebind, bool has_ext,
                        app8_bytes* bytes, app8_outcome* out)
{
	const uint16_t load = spec->load_address;
	uint16_t entry = load;
	app8_segment segment;
	bool ejected;
	if ((size_t)load + bytes->len > 0x10000u)
	{
		(void)snprintf(out->error, sizeof out->error, "Binary image extends past $FFFF.");
		return;
	}
	if (spec->entry.len != 0)
	{
		const app8_symbols* syms = has_ext ? &a->symbols[a->symbols_current ^ 1u] : app8_syms();
		if (!app8_resolve(syms, spec->entry, &entry, out->error, sizeof out->error))
		{
			return;
		}
	}
	segment.bytes = dd_view_u8_make(bytes->p, bytes->len);
	segment.origin = load;
	segment.reserved = 0;
	ejected = a->cart_inserted;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (ejected)
	{
		eject_cartridge_locked(a);
	}
	set_sid_model_locked(a, spec);
	if (has_ext)
	{
		app8_symbols_commit();
		if (rebind)
		{
			app8_rebind_traps_locked(out);
		}
	}
	else
	{
		app8_symbols_clear(&a->symbols[a->symbols_current]);
	}
	boot_to_ready_locked(a);
	enter_code_locked(a, entry, &segment, 1);
	run_entered_locked(a, start, out);
	capture_opened_locked(a, false);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (ejected)
	{
		a->cart_inserted = false;
	}
	out->origin = load;
	out->assembled_bytes = bytes->len;
	out->symbol_count = app8_syms()->count;
	keep_spec(a, spec);
	opened(a, sys_path_file_name(spec->path), C64_MEDIA_PROGRAM);
}

dd_status app8_unpack(app8_bytes* bytes, dd_arena* arena)
{
	const dd_view_u8 packed = dd_view_u8_make(bytes->p, bytes->len);
	const c64_disk_parts parts = {&packed, 1};
	size_t size = 0;
	size_t written = 0;
	uint8_t* disk;
	dd_status status = c64_unpacked_disk_size(parts, &size);
	if (status != DD_OK)
	{
		return status;
	}
	disk = (uint8_t*)(arena != NULL ? dd_arena_alloc(arena, size, 1) : dd_alloc(app8()->alloc, size));
	if (disk == NULL)
	{
		return DD_NO_MEMORY;
	}
	status = c64_unpack_disk(parts, dd_slice_u8_make(disk, size), &written);
	if (status != DD_OK)
	{
		if (arena == NULL)
		{
			dd_free(app8()->alloc, disk, size);
		}
		return status;
	}
	if (arena == NULL)
	{
		app8_free_bytes(bytes);
	}
	bytes->p = disk;
	bytes->len = size;
	return DD_OK;
}

static void open_media(app8_state* a, const app8_open_spec* spec, app8_start start, bool rebind, app8_outcome* out)
{
	app8_bytes bytes;
	c64_media_kind kind;
	bool has_ext = false;
	bool ejected;
	bool disk_only = false;
	bool paused_program;
	uint8_t petscii[APP8_EXPR];
	size_t petscii_len = 0;
	uint16_t entry = 0;
	app8_segment segment = {0};
	dd_status status = DD_OK;
	if (!app8_read_file(spec->path, NULL, &bytes, out->error, sizeof out->error))
	{
		return;
	}
	if (spec->symbols_path.len != 0)
	{
		if (!external_symbols(a, spec, out))
		{
			app8_free_bytes(&bytes);
			return;
		}
		has_ext = true;
	}
	if (spec->has_load_address)
	{
		open_binary(a, spec, start, rebind, has_ext, &bytes, out);
		app8_free_bytes(&bytes);
		return;
	}
	kind = c64_identify(dd_view_u8_make(bytes.p, bytes.len));
	if (kind == C64_MEDIA_G64 || kind == C64_MEDIA_LYNX)
	{
		status = app8_unpack(&bytes, NULL);
		if (status != DD_OK)
		{
			failure(out, start_failure(kind), status);
			app8_free_bytes(&bytes);
			return;
		}
		kind = C64_MEDIA_DISK;
	}
	if (kind == C64_MEDIA_UNKNOWN || (kind == C64_MEDIA_PROGRAM && !named_like_program(spec->path)))
	{
		(void)snprintf(out->error, sizeof out->error,
		               "Not a C64 assembly, BASIC, program, tape, cartridge, SID tune or disk image.");
		app8_free_bytes(&bytes);
		return;
	}
	paused_program = kind == C64_MEDIA_PROGRAM && start == APP8_START_PAUSE;
	if (paused_program)
	{
		dd_view_u8 prg;
		dd_view_u8 name;
		status = c64_read_program(dd_view_u8_make(bytes.p, bytes.len), &prg, &name);
		if (status == DD_OK)
		{
			entry = (uint16_t)(prg.p[0] | (prg.p[1] << 8));
			segment.bytes = dd_view_u8_make(prg.p + 2, prg.len - 2);
			segment.origin = entry;
			if (spec->entry.len != 0 && !app8_resolve(has_ext ? &a->symbols[a->symbols_current ^ 1u] : app8_syms(),
			                                          spec->entry, &entry, out->error, sizeof out->error))
			{
				app8_free_bytes(&bytes);
				return;
			}
		}
	}
	else if ((kind == C64_MEDIA_DISK || kind == C64_MEDIA_TAPE) && spec->entry.len != 0)
	{
		status = c64_to_petscii(spec->entry, dd_slice_u8_make(petscii, sizeof petscii), &petscii_len);
		if (status != DD_OK)
		{
			failure(out, "Cannot use the entry name", status);
			app8_free_bytes(&bytes);
			return;
		}
	}
	ejected = a->cart_inserted && kind != C64_MEDIA_CARTRIDGE && kind != C64_MEDIA_SID;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (!paused_program)
	{
		const dd_view_u8 file = dd_view_u8_make(bytes.p, bytes.len);
		status = kind == C64_MEDIA_SID
		             ? c64_machine_load_sid(a->machine, file, spec->song)
		             : c64_machine_autostart_basic(a->machine, file, dd_view_u8_make(petscii, petscii_len));
		if (kind == C64_MEDIA_DISK && status == DD_NOT_FOUND && spec->entry.len == 0)
		{
			status = c64_machine_insert_disk(a->machine, file);
			disk_only = status == DD_OK;
		}
	}
	if (status != DD_OK)
	{
		sys_mutex_unlock_exclusive(&a->machine_lock);
		failure(out, start_failure(kind), status);
		app8_free_bytes(&bytes);
		return;
	}
	if (ejected)
	{
		if (paused_program || disk_only)
		{
			eject_cartridge_locked(a);
		}
		else
		{
			app8_free_bytes(&a->held[APP8_HOLD_CARTRIDGE]);
		}
	}
	set_sid_model_locked(a, spec);
	if (has_ext)
	{
		app8_symbols_commit();
		if (rebind)
		{
			app8_rebind_traps_locked(out);
		}
	}
	else if (!rebind)
	{
		app8_symbols_clear(&a->symbols[a->symbols_current]);
	}
	if (paused_program)
	{
		/* A program broken into at its entry, as a debugger enters it, rather than RUN. */
		boot_to_ready_locked(a);
		enter_code_locked(a, entry, &segment, 1);
		app8_free_bytes(&bytes);
	}
	else
	{
		hold(role_of(kind), &bytes);
		if (disk_only)
		{
			/* A disk with no program on it goes in the drive all the same, for LOAD"$",8. */
			c64_machine_reset(a->machine);
			c64_machine_exec(a->machine, 3000000);
			(void)snprintf(out->error, sizeof out->error, "No program found on this disk. It is still in the drive.");
		}
		else
		{
			finish_autostart_locked(a);
		}
		memset(&a->last_stop, 0, sizeof a->last_stop);
	}
	sys_atomic_store_u32(&a->paused, start == APP8_START_PAUSE ? 1u : 0u);
	capture_opened_locked(a, c64_machine_sid_player_active(a->machine));
	sys_mutex_unlock_exclusive(&a->machine_lock);
	a->cart_inserted = kind == C64_MEDIA_CARTRIDGE || (a->cart_inserted && !ejected);
	if (kind == C64_MEDIA_DISK)
	{
		a->disk_inserted = true;
	}
	keep_spec(a, spec);
	out->symbol_count = app8_syms()->count;
	opened(a, sys_path_file_name(spec->path), kind);
}

const app8_outcome* app8_open(const app8_open_spec* spec, app8_start start, bool rebind_traps, dd_string export_path,
                              bool basic_stub)
{
	app8_state* a = app8();
	app8_outcome* out = &a->outcome;
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	const bool is_inline = spec->source.len != 0;
	const bool is_asm = is_inline ? (spec->format.len == 0 || txt_icmp(spec->format, cstr("asm")) == 0)
	                              : named_like_assembly(spec->path);
	const bool is_basic = is_inline ? txt_icmp(spec->format, cstr("basic")) == 0 : named_like_basic(spec->path);
	memset(out, 0, sizeof *out);
	/* Reload keeps the spec in fixed buffers: a name too long for one is refused, rather than kept cut to fit. */
	if (spec->path.len >= sizeof a->last_open.path || spec->format.len >= sizeof a->last_open.format ||
	    spec->entry.len >= sizeof a->last_open.entry || spec->symbols_path.len >= sizeof a->last_open.symbols_path)
	{
		(void)snprintf(out->error, sizeof out->error, "The file name, format, entry or symbol file name is too long.");
		dd_arena_restore(&a->scratch, mark);
		return out;
	}
	if (is_asm)
	{
		open_assembly(a, spec, start, rebind_traps, export_path, basic_stub, out);
	}
	else if (is_basic)
	{
		open_basic(a, spec, start, export_path, out);
	}
	else if (is_inline)
	{
		(void)snprintf(out->error, sizeof out->error, "format is 'asm' or 'basic'.");
	}
	else
	{
		open_media(a, spec, start, rebind_traps, out);
	}
	dd_arena_restore(&a->scratch, mark);
	return out;
}

dd_string app8_load_file(dd_string path)
{
	app8_open_spec spec;
	const app8_outcome* out;
	memset(&spec, 0, sizeof spec);
	spec.path = path;
	out = app8_open(&spec, APP8_START_RUN, false, dd_string_make(NULL, 0), false);
	return dd_string_cstr(out->error);
}

void app8_reload_source(void)
{
	app8_state* a = app8();
	app8_open_spec spec;
	const app8_outcome* out;
	if (!a->last_open.valid)
	{
		return;
	}
	spec = kept_spec(&a->last_open);
	out = app8_open(&spec, sys_atomic_load_u32(&a->paused) != 0 ? APP8_START_PAUSE : APP8_START_RUN, true,
	                dd_string_make(NULL, 0), false);
	app8_report(dd_string_cstr(out->error));
	app8_redraw_panel();
}

void app8_reset_machine(void)
{
	app8_state* a = app8();
	const bool was_sid = a->media_kind == (uint32_t)C64_MEDIA_SID;
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_reset(a->machine);
	memset(&a->last_stop, 0, sizeof a->last_stop);
	reset_audio_clock_locked(a);
	sys_atomic_store_u32(&a->sid_playing, 0);
	(void)sys_atomic_add_u32(&a->media_generation, 1);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (was_sid)
	{
		a->media[0] = 0;
		a->media_kind = (uint32_t)C64_MEDIA_UNKNOWN;
	}
	app8_update_title();
	app8_update_commands();
}

void app8_eject_media(void)
{
	app8_state* a = app8();
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_eject_disk(a->machine);
	c64_machine_eject_crt(a->machine);
	app8_free_bytes(&a->held[APP8_HOLD_DISK]);
	app8_free_bytes(&a->held[APP8_HOLD_CARTRIDGE]);
	app8_symbols_clear(&a->symbols[a->symbols_current]);
	memset(&a->last_stop, 0, sizeof a->last_stop);
	reset_audio_clock_locked(a);
	sys_atomic_store_u32(&a->sid_playing, 0);
	(void)sys_atomic_add_u32(&a->media_generation, 1);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	a->cart_inserted = false;
	a->disk_inserted = false;
	a->media[0] = 0;
	a->media_kind = (uint32_t)C64_MEDIA_UNKNOWN;
	app8_update_title();
	app8_update_commands();
}

/* ---- The debugger's steps ---------------------------------------------------------------------------------------- */

typedef enum step_kind
{
	STEP_INTO,
	STEP_OVER,
	STEP_OUT,
	STEP_FRAME
} step_kind;

static void step(step_kind kind)
{
	app8_state* a = app8();
	c64_debug_event ev;
	memset(&ev, 0, sizeof ev);
	sys_atomic_store_u32(&a->paused, 1);
	sys_mutex_lock_exclusive(&a->machine_lock);
	app8_apply_joystick_locked();
	switch (kind)
	{
	case STEP_INTO: ev = c64_machine_step_instruction(a->machine); break;
	case STEP_OVER: ev = c64_machine_step_over(a->machine, C64_PAL_CYCLES_PER_FRAME * 10); break;
	case STEP_OUT: ev = c64_machine_step_out(a->machine, C64_PAL_CYCLES_PER_FRAME * 10); break;
	case STEP_FRAME:
		ev = c64_machine_exec_frame_debug(a->machine, true);
		(void)sys_atomic_add_uptr(&a->emu_frames, 1);
		break;
	}
	app8_discard_audio_locked();
	if (c64_debug_event_stopped(ev))
	{
		a->last_stop = ev;
	}
	else
	{
		memset(&a->last_stop, 0, sizeof a->last_stop);
	}
	app8_capture_frame_locked();
	sys_mutex_unlock_exclusive(&a->machine_lock);
	app8_present_frame();
	app8_redraw_panel();
	app8_update_title();
	app8_update_commands();
}

void app8_step_into(void)
{
	step(STEP_INTO);
}

void app8_step_over(void)
{
	step(STEP_OVER);
}

void app8_step_out(void)
{
	step(STEP_OUT);
}

void app8_step_frame(void)
{
	step(STEP_FRAME);
}

/* ---- The screen as text ------------------------------------------------------------------------------------------ */

/* A screen code as text in the character set the VIC shows - upper case and graphics, or lower and upper case - as
   lib64's listings write one: letters, digits and punctuation, and graphics as blanks. Reverse video reads as what it
   reverses. */
static char screen_char(uint8_t code, bool lower_case)
{
	const uint8_t c = (uint8_t)(code & 0x7Fu);
	if (c == 0x00)
	{
		return '@';
	}
	if (c <= 0x1A)
	{
		return (char)((lower_case ? 'a' : 'A') + c - 1);
	}
	if (c >= 0x20 && c < 0x40)
	{
		return (char)c;
	}
	if (lower_case && c >= 0x41 && c <= 0x5A)
	{
		return (char)('A' + c - 0x41);
	}
	return ' ';
}

dd_string app8_screen_text_locked(dd_slice_u8 storage)
{
	app8_state* a = app8();
	c64_debug_snapshot state;
	uint8_t mask;
	bool lower_case;
	size_t n = 0;
	uint32_t row;
	c64_machine_capture_debug(a->machine, &state);
	if (!app8_same_text(state.mode, "TEXT") && !app8_same_text(state.mode, "MC TEXT") &&
	    !app8_same_text(state.mode, "ECM TEXT"))
	{
		return dd_string_make(NULL, 0);
	}
	/* Extended colour takes a character's top two bits for its background. */
	mask = app8_same_text(state.mode, "ECM TEXT") ? 0x3Fu : 0xFFu;
	lower_case = (state.mem_ptr & 0x02u) != 0;
	for (row = 0; row < 25; ++row)
	{
		char line[40];
		size_t len = 0;
		uint32_t column;
		for (column = 0; column < 40; ++column)
		{
			const uint16_t address = (uint16_t)(state.screen_base + row * 40u + column);
			line[column] = screen_char((uint8_t)(c64_machine_peek(a->machine, address) & mask), lower_case);
			if (line[column] != ' ')
			{
				len = column + 1;
			}
		}
		if (n + len + 1 > storage.len)
		{
			break;
		}
		memcpy(storage.p + n, line, len);
		n += len;
		storage.p[n] = '\n';
		n += 1;
	}
	while (n > 0 && storage.p[n - 1] == '\n')
	{
		n -= 1;
	}
	return dd_string_make(storage.p, n);
}

/* ---- Audio and pacing -------------------------------------------------------------------------------------------- */

void app8_pacer_init(app8_pacer* p, double steps_per_second, const app8_audio_sink* sink)
{
	p->sink = sink;
	p->step = steps_per_second > 0.0 ? 1.0 / steps_per_second : 1.0;
	p->pending = 0.0;
	p->max_steps = 5;
	p->reserved = 0;
}

/* The steps due now, elapsed seconds after the last call: by a sink, one while it has room and none while it is full;
   by the clock, its whole steps, a stall of more than five dropped rather than caught up. */
uint32_t app8_pacer_due(app8_pacer* p, double elapsed)
{
	double steps;
	if (p->sink != NULL)
	{
		return p->sink->can_write(p->sink->ctx) ? 1u : 0u;
	}
	p->pending += elapsed > 0.0 ? elapsed : 0.0;
	/* A step is due a hair before rounding says it is, so a clock that ticks exactly a step at a time never waits a
	   whole extra step for the last bit. */
	steps = floor((p->pending + 1e-9) / p->step);
	if (steps > (double)p->max_steps)
	{
		p->pending = 0.0;
		return p->max_steps;
	}
	p->pending -= steps * p->step;
	if (p->pending < 0.0)
	{
		p->pending = 0.0;
	}
	return (uint32_t)steps;
}

/* How long to wait before asking again, where none was due: a sink makes room a block at a time, at a pace the pacer
   cannot see, so it is asked again shortly. */
uint32_t app8_pacer_wait_ms(const app8_pacer* p)
{
	double left;
	if (p->sink != NULL)
	{
		return 1;
	}
	left = p->step - p->pending - 1e-9;
	return left > 0.0 ? (uint32_t)ceil(left * 1000.0) : 0u;
}

/* Checking before generate_audio matters: a full ring must not advance the SID's audio clock and then lose that
   frame. */
app8_submit app8_audio_submit(const app8_audio_sink* sink, c64_machine* m, int16_t* pcm, size_t cap)
{
	size_t count = 0;
	if (sink == NULL)
	{
		return APP8_SUBMIT_NO_STREAM;
	}
	if (!sink->can_write(sink->ctx))
	{
		return APP8_SUBMIT_NOT_READY;
	}
	if (c64_machine_generate_audio(m, (dd_slice_i16){pcm, cap}, &count) != DD_OK)
	{
		return APP8_SUBMIT_GENERATE_FAILED;
	}
	if (count == 0)
	{
		return APP8_SUBMIT_DONE;
	}
	return sink->write(sink->ctx, dd_view_u8_make((const uint8_t*)pcm, count * sizeof pcm[0])) ? APP8_SUBMIT_DONE
	                                                                                           : APP8_SUBMIT_REJECTED;
}

static bool stream_can_write(void* ctx)
{
	return pf_audio_stream_can_write((const pf_audio_stream*)ctx);
}

static bool stream_write(void* ctx, dd_view_u8 block)
{
	return pf_audio_stream_write((pf_audio_stream*)ctx, block);
}

static void stream_stop(void* ctx)
{
	pf_audio_stream_stop((pf_audio_stream*)ctx);
}

static void stream_sink_init(app8_state* a)
{
	a->stream_sink.can_write = stream_can_write;
	a->stream_sink.write = stream_write;
	a->stream_sink.stop = stream_stop;
	a->stream_sink.ctx = &a->stream;
}

void app8_audio_start(void)
{
	app8_state* a = app8();
	if (a->stream_open || a->unseen || a->machine == NULL)
	{
		return;
	}
	if (pf_audio_stream_open(APP8_SAMPLE_RATE, 1, APP8_AUDIO_BLOCKS, a->alloc, &a->stream) != DD_OK)
	{
		return;
	}
	a->stream_open = true;
	sys_mutex_lock_exclusive(&a->machine_lock);
	app8_pacer_init(&a->pacer, app8_frames_per_second, &a->stream_sink);
	sys_atomic_store_u32(&a->audio_ok, 1);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	app8_update_title();
}

void app8_audio_stop(void)
{
	app8_state* a = app8();
	/* Cleared first: a frame that starts while the stream closes discards its sound, rather than finding the pacer
	   without a stream and taking that for a failed one. */
	sys_atomic_store_u32(&a->audio_ok, 0);
	if (a->stream_open)
	{
		sys_mutex_lock_exclusive(&a->machine_lock);
		pf_audio_stream_stop(&a->stream);
		app8_pacer_init(&a->pacer, app8_frames_per_second, NULL);
		sys_mutex_unlock_exclusive(&a->machine_lock);
		pf_audio_stream_close(&a->stream);
		a->stream_open = false;
	}
}

/* ---- The emulator's thread --------------------------------------------------------------------------------------- */

/* With the machine held: report why audio pacing failed and switch to the clock, unless the UI is stopping audio. */
static void audio_fallback_locked(app8_state* a, app8_submit reason)
{
	if (sys_atomic_exchange_u32(&a->audio_ok, 0) == 0)
	{
		return;
	}
	if (a->pacer.sink != NULL)
	{
		a->pacer.sink->stop(a->pacer.sink->ctx);
	}
	app8_pacer_init(&a->pacer, app8_frames_per_second, NULL);
	sys_atomic_store_u32(&a->audio_failed, (uint32_t)reason);
}

/* Tells the screen's view a frame is ready, unless a post of one is still on its way. */
static void post_frame(app8_state* a)
{
	uint64_t generation;
	sys_mutex_lock_exclusive(&a->frame_lock);
	generation = a->screen_generation;
	if (a->frame_posted)
	{
		sys_mutex_unlock_exclusive(&a->frame_lock);
		return;
	}
	a->frame_posted = true;
	sys_mutex_unlock_exclusive(&a->frame_lock);
	if (pf_post(&a->screen_view.view, APP8_POST_FRAME, generation, dd_view_u8_make(NULL, 0)) != DD_OK)
	{
		/* A refused notification does not consume the frame or its flags; the timer can still take them. */
		sys_mutex_lock_exclusive(&a->frame_lock);
		a->frame_posted = false;
		sys_mutex_unlock_exclusive(&a->frame_lock);
	}
}

/* Runs one PAL frame and hands it to the window: false, running none, once the thread is stopping. */
static bool emulate_frame(app8_state* a)
{
	bool audio;
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (sys_atomic_load_u32(&a->stopping) != 0)
	{
		sys_mutex_unlock_exclusive(&a->machine_lock);
		return false;
	}
	if (sys_atomic_load_u32(&a->paused) != 0)
	{
		sys_mutex_unlock_exclusive(&a->machine_lock);
		return true;
	}
	audio = sys_atomic_load_u32(&a->audio_ok) != 0;
	app8_apply_joystick_locked();
	/* To the end of the frame, so the picture is a whole one after the boot's odd-length run too. */
	if (app8_user_traps_locked())
	{
		const c64_debug_event ev = c64_machine_exec_frame_debug(a->machine,
		                                                        sys_atomic_exchange_u32(&a->resume_skip_bp, 0) != 0);
		if (c64_debug_event_stopped(ev))
		{
			a->last_stop = ev;
			sys_atomic_store_u32(&a->paused, 1);
			sys_atomic_store_u32(&a->trap_paused, 1);
		}
	}
	else
	{
		c64_machine_exec_frame(a->machine);
	}
	if (audio)
	{
		const app8_submit result = app8_audio_submit(a->pacer.sink, a->machine, a->pcm, APP8_PCM);
		if (result == APP8_SUBMIT_NOT_READY || result == APP8_SUBMIT_NO_STREAM)
		{
			/* The check and the write are separate operations: where room went between them, this frame's SID span is
			   taken before the clocks switch. */
			app8_discard_audio_locked();
		}
		else if (result == APP8_SUBMIT_GENERATE_FAILED)
		{
			c64_machine_set_audio_enabled(a->machine, true);
		}
		if (result != APP8_SUBMIT_DONE)
		{
			audio_fallback_locked(a, result);
		}
	}
	else
	{
		app8_discard_audio_locked();
	}
	/* Under machine_lock, as every capture is: frame_write changes only while both locks are held. */
	app8_capture_frame_locked();
	if (sys_atomic_load_u32(&a->sid_playing) != 0 && !c64_machine_sid_player_active(a->machine))
	{
		sys_atomic_store_u32(&a->sid_playing, 0);
		sys_atomic_store_u32(&a->sid_stopped_generation, sys_atomic_load_u32(&a->media_generation));
		sys_atomic_store_u32(&a->sid_stopped, 1);
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	(void)sys_atomic_add_uptr(&a->emu_frames, 1);
	post_frame(a);
	return true;
}

/* A frame runs whenever the pacer says one is due: while audio plays, whenever the stream has room for its sound, so
   the sound card's clock keeps the C64's time; otherwise fifty a second by the clock. -test's frames run one after
   another. Paused, it waits, and the time it stood still is not caught up after. */
static void emulation_thread(void* ctx)
{
	app8_state* a = (app8_state*)ctx;
	uint64_t previous = sys_monotonic_ns();
	bool was_paused = false;
	sys_thread_set_name(cstr("lib64-emulator"));
	while (sys_atomic_load_u32(&a->stopping) == 0)
	{
		const uint64_t now = sys_monotonic_ns();
		const double elapsed = (double)(now - previous) / 1e9;
		uint32_t due = 1;
		uint32_t wait_ms = 1;
		uint32_t i;
		previous = now;
		if (sys_atomic_load_u32(&a->paused) != 0)
		{
			was_paused = true;
			(void)sys_event_wait(&a->wake, 10);
			continue;
		}
		if (!a->headless)
		{
			sys_mutex_lock_exclusive(&a->machine_lock);
			if (was_paused)
			{
				a->pacer.pending = 0.0;
			}
			due = app8_pacer_due(&a->pacer, elapsed);
			wait_ms = app8_pacer_wait_ms(&a->pacer);
			sys_mutex_unlock_exclusive(&a->machine_lock);
		}
		was_paused = false;
		for (i = 0; i < due; ++i)
		{
			if (!emulate_frame(a))
			{
				return;
			}
		}
		if (due == 0 || a->headless)
		{
			(void)sys_event_wait(&a->wake, wait_ms);
		}
	}
}

dd_status app8_thread_start(void)
{
	app8_state* a = app8();
	dd_status status;
	if (a->thread_started)
	{
		return DD_OK;
	}
	sys_atomic_store_u32(&a->stopping, 0);
	status = sys_thread_start(&a->thread, emulation_thread, a, NULL);
	if (status == DD_OK)
	{
		a->thread_started = true;
	}
	return status;
}

void app8_thread_stop(void)
{
	app8_state* a = app8();
	if (!a->thread_started)
	{
		return;
	}
	sys_atomic_store_u32(&a->stopping, 1);
	sys_event_set(&a->wake);
	sys_thread_join(&a->thread);
	a->thread_started = false;
}
