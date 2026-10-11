/* lib64 by Zac Walker
 *
 * The host library's suite (lib64/host/session.h): a machine run on a thread of its own as a host runs it, made in the
 * caller's block and from an allocator, the keys a host keeps for itself and those it gives the C64, and the largest
 * file a session takes. The SID renderer's cases, which the host carried before, are lib64::sid's (sid_render_tests.c).
 */

#include "host_tests.h"

#include "lib64/host/session.h"
#include "lib64/roms.h"

#include "libdesktop/platform/input.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/file.h"
#include "libdesktop/sys/path.h"
#include "libdesktop/sys/thread.h"
#include "libdesktop/sys/time.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	PATH_CAP = 4096
};

/* name in folder, written NUL-terminated into storage; empty when it does not fit. */
static dd_string path_in(dd_string folder, const char* name, dd_slice_u8 storage)
{
	const int n = storage.len != 0 ? snprintf((char*)storage.p, storage.len, "%.*s/%s", (int)folder.len,
	                                          folder.p != NULL ? (const char*)folder.p : "", name)
	                               : -1;
	return n > 0 && (size_t)n < storage.len ? dd_string_make(storage.p, (size_t)n) : dd_string_make(NULL, 0);
}

/* A fixture's path in the --data folder, written into storage; empty, with the test failed, without the folder or when
   the path does not fit. */
static dd_string fixture_path(dd_test* t, const char* name, dd_slice_u8 storage)
{
	const dd_string path = t->data_dir != NULL ? path_in(dd_string_cstr(t->data_dir), name, storage)
	                                           : dd_string_make(NULL, 0);
	(void)dd_test_expect(t, path.len != 0, "a fixture's path in the --data folder", __FILE__, __LINE__);
	return path;
}

/* ---- The run's own folder ---------------------------------------------------------------------------------------- */

/* The files the suite makes lie in a folder of the run's own in the system's temporary folder, lib64-host-test-<time>,
   made when a test first asks for it and removed, with what is left in it, after the last test. A run that is killed
   leaves its folder, so making one first removes those that runs left a day ago or more. The folders hold files alone. */
static const char run_prefix[] = "lib64-host-test-";
static const int64_t stale_age = INT64_C(864000000000); /* a day, in sys's 100 ns units */
static uint8_t run_text[PATH_CAP];
static dd_string run_folder;

/* Removes the files in folder, then the folder: DD_OK when it is gone, as when it was never there. */
static dd_status remove_folder(dd_string folder)
{
	for (;;)
	{
		sys_dir_iter it;
		sys_dir_entry entry;
		uint8_t name[1024];
		uint8_t path[PATH_CAP];
		size_t count = 0;
		dd_string file;
		dd_status status;
		memset(&it, 0, sizeof it);
		status = sys_dir_open(folder, &it, NULL);
		if (status == DD_NOT_FOUND)
		{
			return DD_OK;
		}
		if (status != DD_OK)
		{
			return status;
		}
		status = sys_dir_next(&it, (sys_dir_entries){&entry, 1}, dd_slice_u8_make(name, sizeof name), &count, NULL);
		file = status == DD_OK && count == 1
		           ? path_in(folder, (const char*)entry.name.p, dd_slice_u8_make(path, sizeof path))
		           : dd_string_make(NULL, 0);
		sys_dir_close(&it);
		if (status != DD_OK)
		{
			return status;
		}
		if (count == 0)
		{
			return sys_dir_remove(folder, NULL);
		}
		status = file.len != 0 ? sys_path_delete(file, NULL) : DD_TOO_LARGE;
		if (status != DD_OK)
		{
			return status;
		}
	}
}

/* Removes the folders of runs a day old or more that were killed before they could remove their own. */
static void remove_stale_runs(dd_string temp)
{
	const int64_t now = sys_utc_now();
	sys_dir_iter it;
	memset(&it, 0, sizeof it);
	if (sys_dir_open(temp, &it, NULL) != DD_OK)
	{
		return;
	}
	for (;;)
	{
		sys_dir_entry entry;
		uint8_t name[1024];
		uint8_t path[PATH_CAP];
		size_t count = 0;
		if (sys_dir_next(&it, (sys_dir_entries){&entry, 1}, dd_slice_u8_make(name, sizeof name), &count, NULL) !=
		        DD_OK ||
		    count == 0)
		{
			break;
		}
		if (entry.info.kind == SYS_KIND_DIRECTORY && entry.name.len > sizeof run_prefix - 1 &&
		    memcmp(entry.name.p, run_prefix, sizeof run_prefix - 1) == 0 && entry.info.modified != SYS_TIME_UNSET &&
		    now - entry.info.modified >= stale_age)
		{
			const dd_string stale = path_in(temp, (const char*)entry.name.p, dd_slice_u8_make(path, sizeof path));
			/* A folder that cannot go now is left for a later run. */
			(void)remove_folder(stale);
		}
	}
	sys_dir_close(&it);
}

/* The run's folder, made when a test first asks for it; empty, with the test failed, when it cannot be made. */
static dd_string host_test_folder(dd_test* t)
{
	uint8_t temp_text[PATH_CAP];
	uint8_t leaf[64];
	dd_string temp;
	if (run_folder.len != 0)
	{
		return run_folder;
	}
	if (!DD_EXPECT_OK(t, sys_folder_path(SYS_FOLDER_TEMP, dd_slice_u8_make(temp_text, sizeof temp_text), &temp, NULL)))
	{
		return run_folder;
	}
	remove_stale_runs(temp);
	(void)snprintf((char*)leaf, sizeof leaf, "%s%" PRId64, run_prefix, sys_utc_now());
	run_folder = path_in(temp, (const char*)leaf, dd_slice_u8_make(run_text, sizeof run_text));
	if (!DD_EXPECT(t, run_folder.len != 0) || !DD_EXPECT_OK(t, sys_dir_create(run_folder, NULL)))
	{
		run_folder = dd_string_make(NULL, 0);
	}
	return run_folder;
}

bool c64_host_tests_end(void)
{
	const bool removed = run_folder.len == 0 || remove_folder(run_folder) == DD_OK;
	if (!removed)
	{
		(void)printf("the run's folder %.*s could not be removed\n", (int)run_folder.len, (const char*)run_folder.p);
	}
	run_folder = dd_string_make(NULL, 0);
	return removed;
}

static c64_session_config session_config(dd_test* t, dd_string path)
{
	c64_session_config config;
	memset(&config, 0, sizeof config);
	config.path = path;
	config.roms = c64_roms_builtin();
	config.alloc = t->alloc;
	return config;
}

/* Waits for the session's thread to bring a state about, for at most a generous while. */
static bool eventually_state(const c64_session* s, c64_session_status wanted)
{
	const uint64_t deadline = sys_monotonic_ns() + UINT64_C(30000000000);
	while (c64_session_state(s) != wanted)
	{
		if (sys_monotonic_ns() > deadline)
		{
			return false;
		}
		sys_sleep_ms(5);
	}
	return true;
}

static void count_picture(void* ctx)
{
	(void)sys_atomic_add_u32((uint32_t*)ctx, 1);
}

static bool eventually_told(const uint32_t* told)
{
	const uint64_t deadline = sys_monotonic_ns() + UINT64_C(30000000000);
	while (sys_atomic_load_u32(told) == 0)
	{
		if (sys_monotonic_ns() > deadline)
		{
			return false;
		}
		sys_sleep_ms(5);
	}
	return true;
}

static uint32_t picture[C64_FRAME_WIDTH * C64_FRAME_HEIGHT];

static dd_image_slice picture_slice(void)
{
	dd_image_slice out;
	memset(&out, 0, sizeof out);
	out.pixels = (uint8_t*)picture;
	out.stride = (ptrdiff_t)(4 * C64_FRAME_WIDTH);
	out.width = C64_FRAME_WIDTH;
	out.height = C64_FRAME_HEIGHT;
	out.format = DD_PIXEL_BGRX8;
	return out;
}

/* A session started as a host starts one runs the program on its own thread, publishing each picture and saying so as
   it does, and stops when asked. */
static void test_session_thread(dd_test* t)
{
	uint8_t path[PATH_CAP];
	uint32_t told = 0;
	uint64_t number = 0;
	c64_session* s = NULL;
	c64_session_config config = session_config(t, fixture_path(t, "example.prg", dd_slice_u8_make(path, sizeof path)));
	config.picture_ready = count_picture;
	config.picture_ctx = &told;
	if (!DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, c64_session_read_picture(s, picture_slice(), &number));
	DD_EXPECT_OK(t, c64_session_start(s));
	DD_EXPECT_STATUS(t, DD_EXISTS, c64_session_start(s));
	(void)dd_test_expect(t, eventually_state(s, C64_SESSION_RUNNING), "a session's machine runs on its own thread",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, eventually_told(&told), "it says when it publishes a picture", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_session_read_picture(s, picture_slice(), &number) == DD_OK && number > 0 &&
	                         c64_session_picture_number(s) >= number,
	                     "the picture is the whole screen and its border", __FILE__, __LINE__);
	c64_session_stop(s);
	(void)dd_test_expect(t, eventually_state(s, C64_SESSION_STOPPED), "stopping it ends the machine", __FILE__,
	                     __LINE__);
	c64_session_destroy(s, t->alloc);
}

typedef struct thread_note
{
	uint32_t asked;
	char name[32];
} thread_note;

static dd_status note_thread(void* ctx, dd_string name, void (*fn)(void* fn_ctx), void* fn_ctx)
{
	thread_note* note = (thread_note*)ctx;
	const size_t n = name.len < sizeof note->name - 1 ? name.len : sizeof note->name - 1;
	(void)fn;
	(void)fn_ctx;
	note->asked += 1;
	if (n != 0)
	{
		memcpy(note->name, name.p, n);
	}
	note->name[n] = 0;
	return DD_OK;
}

/* A host that makes the thread itself is asked for one named "emulator", and nothing runs without it; a file that
   cannot be read does not boot. */
static void test_host_threads(dd_test* t)
{
	uint8_t path[PATH_CAP];
	thread_note note;
	c64_session_threads threads;
	c64_session* s = NULL;
	c64_machine* m = NULL;
	c64_config machine;
	c64_session_config config = session_config(t, fixture_path(t, "example.prg", dd_slice_u8_make(path, sizeof path)));
	memset(&note, 0, sizeof note);
	memset(&threads, 0, sizeof threads);
	threads.start = note_thread;
	threads.ctx = &note;
	config.threads = &threads;
	if (!DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		return;
	}
	DD_EXPECT_OK(t, c64_session_start(s));
	(void)dd_test_expect(t, note.asked == 1 && strcmp(note.name, "emulator") == 0,
	                     "a host's own thread is asked for by name", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_session_state(s) == C64_SESSION_STARTING, "and nothing runs without it", __FILE__,
	                     __LINE__);
	c64_session_destroy(s, t->alloc);

	config = session_config(t, fixture_path(t, "no-such-file.prg", dd_slice_u8_make(path, sizeof path)));
	memset(&machine, 0, sizeof machine);
	machine.roms = c64_roms_builtin();
	if (!DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		return;
	}
	if (DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
	{
		(void)dd_test_expect(t, c64_session_boot(s, m) != DD_OK, "a file that cannot be read does not boot", __FILE__,
		                     __LINE__);
		c64_machine_destroy(m, t->alloc);
	}
	c64_session_destroy(s, t->alloc);
}

/* A session placed in a block of the caller's runs as one from an allocator does, and the one allocation create makes
   is refused cleanly. */
static dd_status create_and_destroy(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const c64_session_config* config = (const c64_session_config*)ctx;
	c64_session* s = NULL;
	const dd_status status = c64_session_create(config, alloc, &s);
	(void)t;
	if (status == DD_OK)
	{
		c64_session_destroy(s, alloc);
	}
	return status;
}

static void test_session_block(dd_test* t)
{
	uint8_t path[PATH_CAP];
	c64_session_config config = session_config(t, fixture_path(t, "example.prg", dd_slice_u8_make(path, sizeof path)));
	const size_t size = c64_session_size(&config);
	uint8_t* block;
	c64_session* s = NULL;
	c64_session_config refused = config;
	uint8_t long_entry[C64_SESSION_ENTRY_MAX + 1];
	memset(long_entry, 'A', sizeof long_entry);
	refused.entry = dd_view_u8_make(long_entry, sizeof long_entry);
	(void)dd_test_expect(t,
	                     size > sizeof(uint32_t) * C64_FRAME_WIDTH * C64_FRAME_HEIGHT * 2u &&
	                         c64_session_size(&refused) == 0,
	                     "a session's block holds its pictures and its machine, and refuses an entry too long",
	                     __FILE__, __LINE__);
	block = (uint8_t*)dd_alloc(t->alloc, size);
	if (!DD_EXPECT(t, block != NULL))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_session_init(dd_slice_u8_make(block, size - 1), &config, &s));
	if (DD_EXPECT_OK(t, c64_session_init(dd_slice_u8_make(block, size), &config, &s)))
	{
		DD_EXPECT_OK(t, c64_session_start(s));
		(void)dd_test_expect(t, eventually_state(s, C64_SESSION_RUNNING), "a session in the caller's block runs",
		                     __FILE__, __LINE__);
		c64_session_end(s);
		(void)dd_test_expect(t, c64_session_state(s) == C64_SESSION_STOPPED, "and ends when it is told to", __FILE__,
		                     __LINE__);
	}
	dd_free(t->alloc, block, size);
	dd_test_refuse_each(t, create_and_destroy, &config);
}

static bool any_key_held(const c64_machine* m)
{
	uint32_t row;
	for (row = 0; row < 8; ++row)
	{
		uint32_t col;
		for (col = 0; col < 8; ++col)
		{
			if (c64_machine_key_held(m, row, col))
			{
				return true;
			}
		}
	}
	return false;
}

/* Escape is the host's, to leave the machine, so RUN/STOP is on Pause and F9, and Page Up is RESTORE, which is no key of
   the matrix. A key the keyboard no longer holds is let go. */
static void test_host_keys(dd_test* t)
{
	uint8_t path[PATH_CAP];
	static int16_t pcm[C64_SESSION_FRAME_SAMPLES];
	const dd_slice_i16 out = {pcm, (size_t)C64_SESSION_FRAME_SAMPLES};
	const c64_key_chord a = c64_key_positions(C64_KEY_A);
	c64_key key = C64_KEY_SPACE;
	c64_host_keys keys;
	c64_session* s = NULL;
	c64_machine* m = NULL;
	c64_config machine;
	size_t samples = 0;
	c64_session_config config = session_config(t, fixture_path(t, "example.prg", dd_slice_u8_make(path, sizeof path)));
	(void)dd_test_expect(t, !c64_host_key_for((uint16_t)PF_KEY_ESCAPE, &key), "Escape is the host's", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t,
	                     c64_host_key_for((uint16_t)PF_KEY_PAUSE, &key) && key == C64_KEY_RUN_STOP &&
	                         c64_host_key_for((uint16_t)(PF_KEY_F1 + 8), &key) && key == C64_KEY_RUN_STOP,
	                     "Pause and F9 are RUN/STOP", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_host_key_for((uint16_t)'A', &key) && key == C64_KEY_A &&
	                         c64_host_key_for((uint16_t)(PF_KEY_F1 + 1), &key) && key == C64_KEY_F2 &&
	                         !c64_host_key_for((uint16_t)PF_KEY_F12, &key),
	                     "a letter is the C64's, F2 its shifted F1, and F12 not the C64's", __FILE__, __LINE__);

	memset(&machine, 0, sizeof machine);
	machine.roms = c64_roms_builtin();
	memset(&keys, 0, sizeof keys);
	if (!DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		return;
	}
	if (!DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
	{
		c64_session_destroy(s, t->alloc);
		return;
	}
	(void)dd_test_expect(t, c64_session_boot(s, m) == DD_OK, "the program boots", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_PAUSE, false), "RUN/STOP is taken", __FILE__,
	                     __LINE__);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_key_held(m, 7, 7), "and held where the C64 has it", __FILE__, __LINE__);

	c64_host_keys_release_all(&keys, s);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, keys.count == 0 && !any_key_held(m), "letting go of every key releases it", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_PAGE_UP, false), "RESTORE is taken",
	                     __FILE__, __LINE__);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, !any_key_held(m), "and holds no key of the matrix", __FILE__, __LINE__);
	(void)dd_test_expect(t, !c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_ESCAPE, false),
	                     "Escape is left to the host", __FILE__, __LINE__);

	(void)dd_test_expect(t, c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_SPACE, false) && keys.joystick != 0,
	                     "Space is fire", __FILE__, __LINE__);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t,
	                     c64_machine_key_held(m, 7, 4) &&
	                         (c64_machine_joystick(m, 2) & (uint8_t)C64_JOYSTICK_FIRE) != 0,
	                     "and the space bar too", __FILE__, __LINE__);
	c64_host_keys_release(&keys, s, (uint16_t)PF_KEY_SPACE);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, keys.count == 0 && !any_key_held(m) && c64_machine_joystick(m, 2) == 0,
	                     "a key let go releases what it held", __FILE__, __LINE__);

	/* No loop of libdesktop's has seen a key down, so a key held is no longer held: the host lets go of it at once, and the
	   machine, which gives each press and release a frame of its own, in the frame after the press's. */
	(void)c64_host_keys_press(&keys, s, (uint16_t)'A', false);
	c64_host_keys_sync(&keys, s);
	(void)dd_test_expect(t, keys.count == 0, "a key the keyboard no longer holds is let go", __FILE__, __LINE__);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_key_held(m, a.positions[0].row, a.positions[0].col), "its press lasts a frame",
	                     __FILE__, __LINE__);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, !any_key_held(m), "and its release the next", __FILE__, __LINE__);

	c64_machine_destroy(m, t->alloc);
	c64_session_destroy(s, t->alloc);
}

/* Writes a T64 tape of size bytes to path: one program, SHOOT, at offset 96 and zeros to the end, which a host boots as
   a tape. */
static dd_status write_padded_tape(dd_test* t, dd_string path, size_t size)
{
	static const char description[] = "C64S tape image file";
	static const char name[] = "SHOOT";
	sys_open_mode mode;
	sys_file file;
	size_t done = 0;
	dd_status status;
	uint8_t* tape = (uint8_t*)dd_alloc(t->alloc, size);
	if (tape == NULL)
	{
		return DD_NO_MEMORY;
	}
	memset(tape, 0, size);
	memcpy(tape, description, sizeof description - 1);
	tape[0x20] = 0x01; /* version 1.1 */
	tape[0x21] = 0x01;
	tape[0x22] = 1; /* the directory's room */
	tape[0x24] = 1; /* entries used */
	tape[0x40] = 1; /* a normal file */
	tape[0x41] = 0x82;
	tape[0x42] = 0x01; /* its start address, $0801 */
	tape[0x43] = 0x08;
	tape[0x44] = 0x00; /* and end, $0900 */
	tape[0x45] = 0x09;
	tape[0x48] = 96;
	memcpy(tape + 0x50, name, sizeof name - 1);
	memset(tape + 0x50 + sizeof name - 1, 0x20, 16 - (sizeof name - 1));
	memset(&mode, 0, sizeof mode);
	mode.access = (uint32_t)SYS_ACCESS_WRITE;
	mode.disposition = SYS_CREATE_ALWAYS;
	mode.share = (uint32_t)SYS_SHARE_ALL;
	memset(&file, 0, sizeof file);
	status = sys_file_open(path, mode, &file, NULL);
	if (status == DD_OK)
	{
		status = sys_file_write_at(&file, 0, dd_view_u8_make(tape, size), &done, NULL);
		sys_file_close(&file);
		if (status == DD_OK && done != size)
		{
			status = DD_IO;
		}
	}
	dd_free(t->alloc, tape, size);
	return status;
}

/* A host takes a file under 8 MiB and refuses one of 8 MiB or more. */
static void test_file_limit(dd_test* t)
{
	uint8_t under_path[PATH_CAP];
	uint8_t limit_path[PATH_CAP];
	const dd_string folder = host_test_folder(t);
	dd_string under;
	dd_string at_limit;
	c64_session* s = NULL;
	c64_machine* m = NULL;
	c64_config machine;
	c64_session_config config;
	if (folder.len == 0)
	{
		return;
	}
	under = path_in(folder, "under.t64", dd_slice_u8_make(under_path, sizeof under_path));
	at_limit = path_in(folder, "limit.t64", dd_slice_u8_make(limit_path, sizeof limit_path));
	(void)dd_test_expect(t,
	                     write_padded_tape(t, under, (size_t)C64_SESSION_FILE_LIMIT - 1) == DD_OK &&
	                         write_padded_tape(t, at_limit, (size_t)C64_SESSION_FILE_LIMIT) == DD_OK,
	                     "the two tapes are written", __FILE__, __LINE__);

	memset(&machine, 0, sizeof machine);
	machine.roms = c64_roms_builtin();
	config = session_config(t, under);
	if (DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		if (DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
		{
			(void)dd_test_expect(t, c64_session_boot(s, m) == DD_OK, "a host takes a file just under 8 MiB", __FILE__,
			                     __LINE__);
			DD_EXPECT_STATUS(t, DD_EXISTS, c64_session_boot(s, m));
			DD_EXPECT_STATUS(t, DD_EXISTS, c64_session_start(s));
			DD_EXPECT(t, c64_machine_autostarting(m));
			c64_machine_destroy(m, t->alloc);
		}
		c64_session_destroy(s, t->alloc);
	}
	config = session_config(t, at_limit);
	if (DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		if (DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
		{
			DD_EXPECT_STATUS(t, DD_TOO_LARGE, c64_session_boot(s, m));
			c64_machine_destroy(m, t->alloc);
		}
		c64_session_destroy(s, t->alloc);
	}
	/* 16 MiB given back at once: what cannot go now goes with the run's folder. */
	(void)sys_path_delete(under, NULL);
	(void)sys_path_delete(at_limit, NULL);
}

/* A file the host has already, from inside an archive say, runs from a copy: the path beside it is not read. */
static void test_file_given(dd_test* t)
{
	uint8_t path[PATH_CAP];
	c64_session* s = NULL;
	c64_machine* m = NULL;
	c64_config machine;
	c64_session_config config = session_config(t, fixture_path(t, "no-such-file.zip",
	                                                           dd_slice_u8_make(path, sizeof path)));
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	uint8_t* bytes = (uint8_t*)dd_alloc(t->alloc, prg.len);
	dd_status status;
	memset(&machine, 0, sizeof machine);
	machine.roms = c64_roms_builtin();
	if (!DD_EXPECT(t, bytes != NULL && prg.len != 0))
	{
		return;
	}
	memcpy(bytes, prg.p, prg.len);
	config.file = dd_view_u8_make(bytes, prg.len);
	status = c64_session_create(&config, t->alloc, &s);
	memset(bytes, 0, prg.len);
	dd_free(t->alloc, bytes, prg.len);
	if (DD_EXPECT_OK(t, status))
	{
		if (DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
		{
			DD_EXPECT_OK(t, c64_session_boot(s, m));
			DD_EXPECT(t, c64_machine_autostarting(m));
			c64_machine_destroy(m, t->alloc);
		}
		c64_session_destroy(s, t->alloc);
	}
	/* Only the length is looked at before a file too large is refused. */
	config.file.len = (size_t)C64_SESSION_FILE_LIMIT;
	DD_EXPECT_STATUS(t, DD_TOO_LARGE, c64_session_create(&config, t->alloc, &s));
}

static void test_joystick_holders(dd_test* t)
{
	uint8_t path[PATH_CAP];
	static int16_t pcm[C64_SESSION_FRAME_SAMPLES];
	const dd_slice_i16 out = {pcm, (size_t)C64_SESSION_FRAME_SAMPLES};
	c64_host_keys keys;
	c64_session* s = NULL;
	c64_machine* m = NULL;
	c64_config machine;
	size_t samples = 0;
	c64_session_config config = session_config(t, fixture_path(t, "example.prg", dd_slice_u8_make(path, sizeof path)));
	memset(&keys, 0, sizeof keys);
	memset(&machine, 0, sizeof machine);
	machine.roms = c64_roms_builtin();
	if (!DD_EXPECT_OK(t, c64_session_create(&config, t->alloc, &s)))
	{
		return;
	}
	if (!DD_EXPECT_OK(t, c64_machine_create(&machine, t->alloc, &m)))
	{
		c64_session_destroy(s, t->alloc);
		return;
	}
	(void)dd_test_expect(t, c64_session_boot(s, m) == DD_OK, "the program boots", __FILE__, __LINE__);

	/* UP is pressed and seen; then DOWN is pressed, and UP let go before the next frame. UP was tapped and taken already,
	   so it must not show in that frame: only DOWN, which is the line pressed since. */
	(void)c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_UP, false);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_joystick(m, 2) == C64_JOYSTICK_UP, "a joystick key holds its line", __FILE__,
	                     __LINE__);
	(void)c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_DOWN, false);
	c64_host_keys_release(&keys, s, (uint16_t)PF_KEY_UP);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_joystick(m, 2) == C64_JOYSTICK_DOWN,
	                     "a line let go before a frame shows in no later frame, and DOWN is held", __FILE__, __LINE__);

	/* Releasing DOWN leaves LEFT, which another key holds. */
	(void)c64_host_keys_press(&keys, s, (uint16_t)PF_KEY_LEFT, false);
	c64_host_keys_release(&keys, s, (uint16_t)PF_KEY_DOWN);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_joystick(m, 2) == C64_JOYSTICK_LEFT,
	                     "letting go of one key keeps the lines of the others", __FILE__, __LINE__);

	c64_host_keys_release_all(&keys, s);
	(void)c64_session_frame(s, m, out, false, &samples);
	(void)dd_test_expect(t, c64_machine_joystick(m, 2) == 0, "losing the keyboard releases the port", __FILE__,
	                     __LINE__);
	c64_machine_destroy(m, t->alloc);
	c64_session_destroy(s, t->alloc);
}

static const dd_test_case host_cases[] = {
	{"session_thread", test_session_thread},
	{"host_threads", test_host_threads},
	{"session_block", test_session_block},
	{"host_keys", test_host_keys},
	{"file_limit", test_file_limit},
	{"file_given", test_file_given},
	{"joystick_holders", test_joystick_holders},
};

const dd_test_suite c64_host_suite = {"host", host_cases, sizeof host_cases / sizeof host_cases[0]};
