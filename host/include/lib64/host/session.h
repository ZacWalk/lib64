#ifndef LIB64_HOST_SESSION_H
#define LIB64_HOST_SESSION_H

/* lib64 by Zac Walker
 *
 * lib64::host: a Commodore 64 run live in a desktop host, over libdesktop. A session starts a disk's program, a tape's,
 * a program file or a cartridge as a user would, on a thread of its own, paced by the sound device - or by the clock,
 * silent, where it has none - and publishes each finished picture whole for the window to copy. The host's keyboard
 * drives its joystick and keys through c64_host_keys.
 *
 * A session is one block: c64_session_size and c64_session_init place it in the caller's memory, c64_session_create and
 * c64_session_destroy take it from an allocator. The block holds the machine, the picture being drawn and the one
 * published, and the input waiting for the next frame. What the session's thread reads as it starts - the file's bytes -
 * and the sound device's output come from the allocator its config names, which that thread calls: it must be safe from
 * any thread, as libdesktop's sys_heap_allocator() is. The session's own calls are for one host thread, but where one
 * says otherwise; the session's thread alone touches its machine.
 */

#include "dd.h"
#include "lib64/keyboard.h"
#include "lib64/machine.h"
#include "lib64/video.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* The largest file a session takes is one byte short of this: 8 MiB, which the longest tapes come near. */
	C64_SESSION_FILE_LIMIT = 8 * 1024 * 1024,
	/* The longest path, entry name and sound device's id a config names, in bytes. */
	C64_SESSION_PATH_MAX = 4096,
	C64_SESSION_ENTRY_MAX = 16,
	C64_SESSION_DEVICE_MAX = 128,
	/* The most samples one frame's sound takes, at any rate the machine plays at. */
	C64_SESSION_FRAME_SAMPLES = 4096,
	/* The key changes waiting for the next frame: more are dropped, newest first. */
	C64_SESSION_KEY_QUEUE = 256,
	/* The host keys c64_host_keys holds down at once. */
	C64_HOST_KEYS_HELD = 32
};

/* Where a session is. */
typedef enum c64_session_status
{
	C64_SESSION_STARTING, /* made, its thread not yet running the machine */
	C64_SESSION_RUNNING,
	C64_SESSION_FAILED, /* the file could not be read or started: c64_session_failure says why */
	C64_SESSION_STOPPED
} c64_session_status;

/* How a session's thread is made, where the host makes its own - a test that runs it under a scheduler of its own, or
   only notes that one was asked for. start runs fn(fn_ctx) on a thread named name and answers DD_OK once it has begun;
   join waits for fn to return. Both are called on the host's thread. */
typedef struct c64_session_threads
{
	dd_status (*start)(void* ctx, dd_string name, void (*fn)(void* fn_ctx), void* fn_ctx);
	void (*join)(void* ctx);
	void* ctx;
} c64_session_threads;

/* Called on the session's thread as each picture is published, so a window shows it then rather than at its own next
   tick: it must be quick, and may only ask its own thread to draw. */
typedef void c64_session_picture_fn(void* ctx);

/* What a session runs, and how. The strings are copied; the ROMs are held for the session's life. */
typedef struct c64_session_config
{
	dd_string path; /* the file to run, UTF-8, at most C64_SESSION_PATH_MAX bytes */
	/* The file's bytes, for one the host has already - from inside an archive, or a disk c64_unpack_disk made: they are
	   copied from alloc, and path is not read. Empty: path is. */
	dd_view_u8 file;
	/* For a disk or a tape, the PETSCII name of the entry to run as the directory stores it, at most
	   C64_SESSION_ENTRY_MAX bytes: that entry runs, whatever else its name would match as a pattern. Empty: the first
	   program. */
	dd_view_u8 entry;
	c64_roms roms; /* c64_roms_builtin() (lib64::roms), or the host's own */
	/* Plays through the device named - empty: the default - which then keeps the machine's time; false, or a device
	   that cannot be opened or is lost, runs silent by the clock. */
	bool audio;
	dd_string audio_device;                /* at most C64_SESSION_DEVICE_MAX bytes */
	const dd_allocator* alloc;             /* the file's bytes and the sound device's output: any thread */
	const c64_session_threads* threads;    /* null: a thread of libdesktop's sys; held for the session's life */
	c64_session_picture_fn* picture_ready; /* may be null */
	void* picture_ctx;
} c64_session_config;

/* One session: its block's layout is internal. */
typedef struct c64_session c64_session;

/* The block a session for config needs, or 0 for a config that cannot be one: ROMs of the wrong size, or a path, entry
   or device too long. */
size_t c64_session_size(const c64_session_config* config);
/* Makes a session in block, which must be at least c64_session_size bytes, aligned to 8, and the caller's until
   c64_session_end has returned. It reads nothing and starts nothing. DD_INVALID_ARGUMENT for a config the size refuses,
   one with no allocator or a misaligned block, DD_TOO_SMALL for a short one, and for a file
   given DD_TOO_LARGE at C64_SESSION_FILE_LIMIT or more, or DD_NO_MEMORY when the config's allocator refuses it. */
dd_status c64_session_init(dd_slice_u8 block, const c64_session_config* config, c64_session** out);
/* Ends a session c64_session_init made: stops its machine, waits for its thread, and gives back the file's bytes and
   the sound device. The block is the caller's again. */
void c64_session_end(c64_session* session);
/* A session in one block from alloc, as c64_session_init makes one: DD_NO_MEMORY when alloc refuses. */
dd_status c64_session_create(const c64_session_config* config, const dd_allocator* alloc, c64_session** out);
/* Ends a session c64_session_create made, as c64_session_end does, and gives its block back to alloc. Null is
   ignored. */
void c64_session_destroy(c64_session* session, const dd_allocator* alloc);

/* Starts the machine on a thread of its own, named "emulator": it reads the file, starts it as a user would - the boot
   and the load unpaced and silent, one picture in eight shown - then runs a PAL frame at a time, and unpaced and
   silent again while a program reads a tape. DD_EXISTS for a
   session already started or manually booted, and the threads' status where none could be made. */
dd_status c64_session_start(c64_session* session);
/* Ends the machine within a frame, without waiting for its thread: c64_session_end waits. Safe to repeat, and from any
   thread. */
void c64_session_stop(c64_session* session);

/* Where the session is, and - once it has failed - why: DD_NOT_FOUND for a file that is not there, DD_TOO_LARGE for one
   of C64_SESSION_FILE_LIMIT or more, DD_TRUNCATED for an empty one, the file's or the machine's status otherwise. Any
   thread. */
c64_session_status c64_session_state(const c64_session* session);
dd_status c64_session_failure(const c64_session* session);

/* The number of the newest picture published, which rises with each: 0 before the first. Any thread. */
uint64_t c64_session_picture_number(const c64_session* session);
/* Copies the newest picture into out - DD_PIXEL_BGRX8, C64_FRAME_WIDTH by C64_FRAME_HEIGHT at its top left - and its
   number into *number. DD_NOT_FOUND before the first picture, DD_INVALID_ARGUMENT for pixels of another format or too
   small; nothing is written then. Any thread. */
dd_status c64_session_read_picture(c64_session* session, dd_image_slice out, uint64_t* number);

/* Input, for the next frame: its thread applies what is waiting at the frame's start, so a press shorter than a frame is
   still seen. Any thread. */
/* The joystick's lines held now, c64_joystick_line bits. */
void c64_session_joystick(c64_session* session, uint8_t lines);
/* A key of the matrix pressed or let go, row and col 0-7 (keyboard.h). */
void c64_session_key(c64_session* session, uint32_t row, uint32_t col, bool pressed);
/* A pulse of RESTORE. */
void c64_session_restore(c64_session* session);
/* The port the joystick is in, 1 or 2 (anything else is 2), and which it is. The other port holds no lines. */
void c64_session_set_joystick_port(c64_session* session, uint32_t port);
uint32_t c64_session_joystick_port(const c64_session* session);
/* The sound's volume, 0 to 1, as the player's own. */
void c64_session_set_volume(c64_session* session, double volume);

/* The thread's own steps, public for tests, when no session thread runs. c64_session_boot reads and starts the file
   in m, and lends it the session's file bytes and picture. Destroy m before ending the session. Fails as
   c64_session_failure says, or DD_EXISTS after a successful boot (including on a different machine).
   c64_session_frame applies input, runs one frame and writes its sound into out, which must hold
   C64_SESSION_FRAME_SAMPLES, its count in *samples; with publish, its picture is published. */
dd_status c64_session_boot(c64_session* session, c64_machine* m);
dd_status c64_session_frame(c64_session* session, c64_machine* m, dd_slice_i16 out, bool publish, size_t* samples);

/* ---- The host's keys ------------------------------------------------------------------------------------------- */

/* A host key held on the machine: libdesktop's code for it (platform/input.h's PF_KEY_*, ui/types.h's UI_KEY_*, a
   letter's or digit's upper-case ASCII), the joystick lines it holds, and the C64 key it holds where it has one. */
typedef struct c64_host_key
{
	uint16_t key;
	uint8_t joystick;
	uint8_t has_c64;
	uint32_t c64; /* a c64_key */
} c64_host_key;

/* The keys held on the machine, kept on the host's thread. Arrows and Space are the joystick, Space the space bar too;
   the other keys the C64 has are pressed where they sit on its keyboard; Page Up is RESTORE. Zeroed: none held. */
typedef struct c64_host_keys
{
	c64_host_key held[C64_HOST_KEYS_HELD];
	uint32_t count;
	uint8_t joystick;
	uint8_t reserved[3];
} c64_host_keys;

/* A host key pressed: false for one that is not the C64's, so the host keeps it. A repeat of a key held is taken and
   changes nothing. */
bool c64_host_keys_press(c64_host_keys* keys, c64_session* session, uint16_t key, bool repeat);
/* A host key let go: what it held is released. */
void c64_host_keys_release(c64_host_keys* keys, c64_session* session, uint16_t key);
/* Releases the keys the keyboard no longer holds, as libdesktop's loop has seen it (pf_key_down): for a host whose
   key-ups go elsewhere. On the loop's thread. */
void c64_host_keys_sync(c64_host_keys* keys, c64_session* session);
/* Releases every key held. */
void c64_host_keys_release_all(c64_host_keys* keys, c64_session* session);

/* The C64 key a host key stands for, held where c64_key_positions has it - with the C64's shift for a key it types
   shifted - into *out; false for a key it does not have. Escape is the host's, to leave the machine, so RUN/STOP is on
   Pause and F9. */
bool c64_host_key_for(uint16_t key, c64_key* out);

#ifdef __cplusplus
}
#endif

#endif
