#ifndef LIB64_MACHINE_H
#define LIB64_MACHINE_H

/* lib64 by Zac Walker
 *
 * The Commodore 64 a host embeds: a PAL C64 with its ROMs and its media, run a frame at a time, drawing its picture into
 * the host's pixels and giving back its sound. The host supplies bytes and keys; the machine does no file I/O, makes no
 * system call and owns no thread.
 *
 * A machine is one block of memory whose size its config fixes: c64_machine_size gives it, c64_machine_init builds the
 * machine in a block the caller places anywhere, and c64_machine_create takes the block from the caller's allocator. The
 * block refers to nothing outside itself but what the caller lends it - the ROMs its config names, the media it mounts
 * and the pixels it draws into - each frozen, and each held until the call that lent it says. Its state refers inside
 * the block by offset; a snapshot (c64_machine_save, c64_machine_restore) moves the emulated hardware between machines
 * that hold the same media.
 *
 * A machine is used from one thread at a time; separate machines share nothing that changes, so each can run on a thread
 * of its own, and any number of them may hold the same ROMs and media.
 */

#include "dd.h"
#include "lib64/debug.h"
#include "lib64/keyboard.h"
#include "lib64/media.h"
#include "lib64/sid.h"
#include "lib64/video.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* A PAL frame: 63 cycles on each of 312 raster lines, at C64_PAL_CLOCK_HZ (sid.h). */
	C64_PAL_CYCLES_PER_FRAME = 63 * 312,
	/* The sound c64_machine_generate_audio writes: one channel of signed 16-bit samples, at C64_DEFAULT_SAMPLE_RATE until
	   a host asks for another between C64_MIN_SAMPLE_RATE and C64_MAX_SAMPLE_RATE. */
	C64_AUDIO_CHANNELS = 1,
	C64_DEFAULT_SAMPLE_RATE = 44100,
	C64_MIN_SAMPLE_RATE = 8000,
	C64_MAX_SAMPLE_RATE = 96000,
	/* The fixed tables a machine keeps: its breakpoints and its watchpoints. */
	C64_MAX_BREAKPOINTS = 256,
	C64_MAX_WATCHPOINTS = 256,
	/* The entries of a profile's per-address counts: one for each PC. */
	C64_PROFILE_PCS = 65536,
	/* A machine's trace ring can be set to any size from C64_TRACE_MIN_CAPACITY to C64_TRACE_MAX_CAPACITY entries, and no
	   larger than its config allows. */
	C64_TRACE_MIN_CAPACITY = 16,
	C64_TRACE_MAX_CAPACITY = 16384,
	/* The PETSCII a machine holds waiting to be typed, the command an autostart types to start a program included. */
	C64_TYPING_CAPACITY = 16384,
	/* What a machine's block is aligned to. */
	C64_MACHINE_ALIGN = 8,
	/* The ROMs' sizes. */
	C64_KERNAL_ROM_SIZE = 8192,
	C64_BASIC_ROM_SIZE = 8192,
	C64_CHARACTER_ROM_SIZE = 4096
};

/* A joystick's lines, as c64_machine_set_joystick presses them and c64_machine_joystick reads them back: a bit each. */
typedef enum c64_joystick_line
{
	C64_JOYSTICK_UP = 0x01,
	C64_JOYSTICK_DOWN = 0x02,
	C64_JOYSTICK_LEFT = 0x04,
	C64_JOYSTICK_RIGHT = 0x08,
	C64_JOYSTICK_FIRE = 0x10
} c64_joystick_line;

/* The ROMs a machine runs, which the caller lends it: frozen, never written, and held by each machine made with them
   until it is destroyed. lib64/roms.h (lib64::roms) has the images lib64 ships. */
typedef struct c64_roms
{
	dd_view_u8 kernal; /* C64_KERNAL_ROM_SIZE bytes, at $E000 */
	dd_view_u8 basic;  /* C64_BASIC_ROM_SIZE bytes, at $A000 */
	dd_view_u8
		characters; /* C64_CHARACTER_ROM_SIZE bytes: the character generator, at $D000 and in the VIC-II's view */
} c64_roms;

/* What a machine is built for: its ROMs, and the sizes that fix its block's. trace_capacity is the most entries the trace
   ring can hold, 0 for none; profiler says whether the block holds the per-address profile tables, two arrays of
   C64_PROFILE_PCS 64-bit counters (1 MiB). */
typedef struct c64_config
{
	c64_roms roms;
	uint32_t trace_capacity;
	bool profiler;
} c64_config;

/* One machine: its block's layout is internal. */
typedef struct c64_machine c64_machine;

/* The block a machine needs for config, or 0 when config cannot be built: a ROM that is not its size, or a trace ring
   past C64_TRACE_MAX_CAPACITY. */
size_t c64_machine_size(const c64_config* config);
/* Builds a machine in block, which must be at least c64_machine_size bytes and aligned to C64_MACHINE_ALIGN, and writes
   it to *out: a machine just switched on, its KERNAL about to boot, with nothing mounted, no sound and no picture. The
   machine lives in block, which the caller keeps for as long as it uses the machine and frees as it likes; it holds
   config's ROMs. DD_INVALID_ARGUMENT for a config c64_machine_size refuses or a misaligned block, DD_TOO_SMALL for a
   short one. */
dd_status c64_machine_init(dd_slice_u8 block, const c64_config* config, c64_machine** out);
/* Builds a machine in one block from alloc, as c64_machine_init does: DD_NO_MEMORY when alloc refuses. */
dd_status c64_machine_create(const c64_config* config, const dd_allocator* alloc, c64_machine** out);
/* Gives a machine made by c64_machine_create back to alloc, which it came from: its one free. Null is ignored. */
void c64_machine_destroy(c64_machine* machine, const dd_allocator* alloc);

/* --- Running ------------------------------------------------------------------------------------------------- */

/* Runs at least cycles CPU cycles from wherever the last run stopped, finishing the instruction it ends in. Each run
   first applies the key changes queued for it. */
void c64_machine_exec(c64_machine* m, int32_t cycles);
/* Runs as exec does to the end of the frame the raster is in, as RASTER comes round to line 0 above the picture: after an
   exec_frame, C64_PAL_CYCLES_PER_FRAME less the cycles that run went past the end of its frame. A host showing the C64
   runs it a frame at a time this way; runs of C64_PAL_CYCLES_PER_FRAME would each stop a few cycles later in the frame,
   until where they stop - and the seam between one frame and the next - crept down the picture. */
void c64_machine_exec_frame(c64_machine* m);
/* The cycles run since the machine was switched on or last reset. */
int64_t c64_machine_cycles(const c64_machine* m);

/* A cold reset, as the power switch gives: RAM and every chip cleared, held and queued keys let go, a playing tune, a
   pending program and typed text dropped. A mounted disk and an inserted cartridge stay, as they would in a real
   machine. */
void c64_machine_reset(c64_machine* m);

/* Raises the expansion port's IRQ line until the CPU takes the interrupt, at the next instruction boundary. */
void c64_machine_irq(c64_machine* m);

/* --- The picture --------------------------------------------------------------------------------------------- */

/* Gives the machine the pixels it draws into: C64_FRAME_WIDTH by C64_FRAME_HEIGHT of them at the top left of picture, in
   DD_PIXEL_BGRX8 - 0x00RRGGBB in a uint32_t on the little-endian machines lib64 builds for (video.h) - its pixels aligned
   to 4 and its rows a positive multiple of 4 bytes apart. dd_image_layout(DD_PIXEL_BGRX8, C64_FRAME_WIDTH,
   C64_FRAME_HEIGHT, ...) sizes it. Each line is drawn as the raster passes it, so after exec_frame the picture is one
   whole frame, and after a run that stops partway down a frame it is the top of that frame over the bottom of the last.
   The machine holds picture, writing it during each run, until another is set, an empty one (pixels null) stops the
   drawing, or the machine is destroyed. With no picture nothing is drawn, and a sprite neither fetches its data nor
   collides: a machine that only plays a tune or runs text then runs faster. DD_INVALID_ARGUMENT, with nothing changed,
   for a picture that does not fit. */
dd_status c64_machine_set_picture(c64_machine* m, dd_image_slice picture);
/* A byte as the CPU reads it at an address, through the banking in force, without the side effects a read has: an I/O
   register gives the RAM beneath it. */
uint8_t c64_machine_peek(const c64_machine* m, uint16_t address);
/* A byte of one address space - the CPU's bus, raw RAM, colour RAM, or the VIC-II's, a CIA's or the SID's registers as
   the chip holds them - without side effects. */
uint8_t c64_machine_peek_space(const c64_machine* m, c64_memory_space space, uint16_t address);
/* Writes a byte to an address space: C64_MEMORY_RAM past the banking, C64_MEMORY_CPU through the bus, and the others
   straight into their chip. */
void c64_machine_poke(c64_machine* m, c64_memory_space space, uint16_t address, uint8_t value);
/* Copies data into the 64 KiB of RAM from address, wrapping past $FFFF, and rebuilds the banking if it reaches $00 or
   $01: for assembled segments. */
void c64_machine_load_ram(c64_machine* m, uint16_t address, dd_view_u8 data);
/* The 6510's registers, read or replaced; replacing them also clears a JAM's halt. */
c64_cpu_registers c64_machine_registers(const c64_machine* m);
void c64_machine_set_registers(c64_machine* m, c64_cpu_registers regs);
/* The CPU, banking, VIC-II, CIA and SID state and a disassembly window around the program counter (debug.h). Perturbs
   nothing. */
void c64_machine_capture_debug(const c64_machine* m, c64_debug_snapshot* out);

/* --- Debugging, traps, tracing, profiling -------------------------------------------------------------------- */

/* Adds an execution breakpoint and writes its id to *id: DD_LIMIT when the machine has C64_MAX_BREAKPOINTS already. */
dd_status c64_machine_add_breakpoint(c64_machine* m, uint16_t address, bool temporary, uint32_t ignore_count,
                                     uint32_t* id);
bool c64_machine_remove_breakpoint(c64_machine* m, uint32_t id);
void c64_machine_clear_breakpoints(c64_machine* m);
size_t c64_machine_breakpoint_count(const c64_machine* m);
/* Writes the breakpoints into out, in the order they were added, and their number to *count: DD_TOO_SMALL, writing
   nothing, when out holds fewer than the count. */
dd_status c64_machine_breakpoints(const c64_machine* m, c64_slice_breakpoint out, size_t* count);

/* Adds a memory watchpoint over start..end (inclusive, either order) for the C64_WATCH_ accesses in kind, which fires on a
   value equal to match_value when has_match, and writes its id to *id: DD_LIMIT when the machine has C64_MAX_WATCHPOINTS
   already. */
dd_status c64_machine_add_watchpoint(c64_machine* m, uint16_t start, uint16_t end, uint8_t kind, bool has_match,
                                     uint8_t match_value, uint32_t* id);
bool c64_machine_remove_watchpoint(c64_machine* m, uint32_t id);
void c64_machine_clear_watchpoints(c64_machine* m);
size_t c64_machine_watchpoint_count(const c64_machine* m);
dd_status c64_machine_watchpoints(const c64_machine* m, c64_slice_watchpoint out, size_t* count);

void c64_machine_set_break_on_brk(c64_machine* m, bool enabled);
bool c64_machine_break_on_brk(const c64_machine* m);
void c64_machine_set_break_on_jam(c64_machine* m, bool enabled);
bool c64_machine_break_on_jam(const c64_machine* m);
bool c64_machine_has_debug_traps(const c64_machine* m);

/* A flight recorder of recently executed instructions. Enabling it sets the ring to capacity entries, held between
   C64_TRACE_MIN_CAPACITY and C64_TRACE_MAX_CAPACITY: DD_LIMIT when the config gave the ring fewer. */
dd_status c64_machine_set_trace_enabled(c64_machine* m, bool enabled, uint32_t capacity);
bool c64_machine_trace_enabled(const c64_machine* m);
size_t c64_machine_trace_count(const c64_machine* m);
/* Writes the entries, oldest first, into out, and their number to *count: DD_TOO_SMALL, writing nothing, when out holds
   fewer than the count. */
dd_status c64_machine_trace(const c64_machine* m, c64_slice_trace_entry out, size_t* count);
void c64_machine_clear_trace(c64_machine* m);

/* Debug-aware execution: honours breakpoints, watchpoints, BRK and JAM traps, and records trace and profile data when
   they are on. */
c64_debug_event c64_machine_step_instruction(c64_machine* m);
c64_debug_event c64_machine_step_over(c64_machine* m, int32_t max_cycles);
c64_debug_event c64_machine_step_out(c64_machine* m, int32_t max_cycles);
c64_debug_event c64_machine_exec_debug(c64_machine* m, int32_t cycles, bool skip_first_bp);
c64_debug_event c64_machine_exec_frame_debug(c64_machine* m, bool skip_first_bp);
c64_debug_event c64_machine_run_to_raster(c64_machine* m, uint16_t line, int32_t max_cycles);

/* Starts the per-PC cycle profiler, and the span profiler from span_start to span_end (a loop's period when the two are
   one) when has_span: DD_UNSUPPORTED for a machine made without a profiler. */
dd_status c64_machine_start_profile(c64_machine* m, bool has_span, uint16_t span_start, uint16_t span_end);
/* Stops the profile: its totals and span into *out, and its per-address counts into cycles and hits, which must each hold
   C64_PROFILE_PCS entries (DD_TOO_SMALL, with nothing stopped or written, otherwise). With no profile run, the counts are
   zeros and the totals 0. */
dd_status c64_machine_stop_profile(c64_machine* m, dd_slice_u64 cycles, dd_slice_u64 hits, c64_profile_data* out);
bool c64_machine_profiling(const c64_machine* m);

/* --- Snapshots ----------------------------------------------------------------------------------------------- */

/* The bytes a snapshot takes: the emulated hardware, the autostart and the typing waiting, and a fingerprint of each
   medium the machine holds - not the media's bytes, which stay the caller's. The same for every machine of one trace
   capacity and profiler. Snapshots use a native state layout, not a portable interchange format. */
size_t c64_machine_snapshot_size(const c64_machine* m);
/* Writes a snapshot into out, and its size to *written: DD_TOO_SMALL, leaving out unchanged and setting *written to 0,
   when out holds fewer than c64_machine_snapshot_size bytes. */
dd_status c64_machine_save(const c64_machine* m, dd_slice_u8 out, size_t* written);
/* Restores a snapshot into the machine, which keeps its ROMs, its picture, its debugger, trace and profiler, and lets go
   of its queued keys. The machine must hold the media the snapshot was taken with, byte for byte: DD_CHANGED when it
   holds others, or none where the snapshot had one. DD_UNSUPPORTED for bytes that are no snapshot or one of another
   layout, DD_MALFORMED for one made with another trace capacity or profiler or holding what the machine cannot,
   DD_TRUNCATED when it is short. A failed restore changes nothing. */
dd_status c64_machine_restore(c64_machine* m, dd_view_u8 snapshot);

/* --- Keys and joysticks -------------------------------------------------------------------------------------- */

/* Keys are positions in the C64's keyboard matrix: row 0-7 its CIA's port A line, column 0-7 its port B line. Positions
   outside it are ignored. keyboard.h names the keys and says where each one is. */

/* Presses or releases a key at once. A press and a release that both come between two exec calls are never seen;
   queue_key keeps them. */
void c64_machine_set_key(c64_machine* m, uint32_t row, uint32_t col, bool pressed);
/* Queues a key change for the next exec. Each exec starts by applying the changes queued for it in order, at most one for
   each key, so every press and release lasts a whole run: run a frame per exec and no tap is lost, however short. The
   queue holds a fixed number of changes; a call past that applies the queue at once. */
void c64_machine_queue_key(c64_machine* m, uint32_t row, uint32_t col, bool pressed);
/* Applies every queued change now, in order, as a paused host does. */
void c64_machine_flush_keys(c64_machine* m);
/* Lets go of every key and drops the queued changes, as losing the keyboard to another window should. */
void c64_machine_clear_keys(c64_machine* m);
bool c64_machine_key_held(const c64_machine* m, uint32_t row, uint32_t col);
/* Presses RESTORE, which is no key of the matrix but a pulse on the NMI line, unless CIA2 holds the line low already; with
   RUN/STOP held, the KERNAL warm-starts BASIC. Queued as queue_key queues a key. */
void c64_machine_press_restore(c64_machine* m);
/* Sets a joystick port, 1 or 2, to the c64_joystick_line bits pressed. Another port is ignored. */
void c64_machine_set_joystick(c64_machine* m, uint32_t port, uint8_t pressed);
uint8_t c64_machine_joystick(const c64_machine* m, uint32_t port);

/* --- Media --------------------------------------------------------------------------------------------------- */

/* The media a machine mounts - a disk, a cartridge, a tune, a program waiting to be loaded - are the caller's bytes,
   which the machine reads in place whenever it runs. It holds each, as each call says, until it is ejected or replaced,
   a reset drops it, or the machine is destroyed; the caller keeps the bytes alive and unchanged meanwhile. A call that
   fails leaves the machine, and what it holds, as they were. */

/* Copies a PRG into memory at its load address, now, holding nothing. One that loads at BASIC's start, $0801, gets
   BASIC's pointers set and RUN typed for it. Fails as c64_check_prg does, leaving memory alone. */
dd_status c64_machine_load_prg(c64_machine* m, dd_view_u8 program);
/* Whether c64_machine_load_prg takes the bytes: DD_TRUNCATED without a load address and at least a byte of program,
   DD_MALFORMED for a program that runs past $FFFF. Lets a host refuse a file before it resets the machine to load it. */
dd_status c64_check_prg(dd_view_u8 program);

/* Starts a file as a user would, told apart as c64_identify tells it: a disk's or a tape's entry by its name as stored -
   or, when no entry has the name, as a pattern, as LOAD takes one; the first program when the name is empty - a program
   file, a cartridge or a SID tune. A TAP goes in the tape deck, held until its program is loaded and it is reset or
   replaced, and is started by LOAD and RUN, which the KERNAL's own tape routines and the tape's take as long over as a
   C64 did. It holds any other file as the call it comes to says: c64_machine_autostart_disk,
   c64_machine_autostart_prg (a tape's program lies in the tape), c64_machine_load_crt or c64_machine_load_sid.
   DD_UNSUPPORTED for a file c64_identify does not know, one c64_unpack_disk must make a disk of first, and a TAP where
   the KERNAL is not the stock one, which alone is known to load tapes; DD_TRUNCATED for an empty one. */
dd_status c64_machine_autostart(c64_machine* m, dd_view_u8 file, dd_view_u8 entry);
/* As c64_machine_autostart, but ejects any cartridge before starting a disk, tape or program. Ejection only happens
   after validation succeeds. The disk, if any, stays mounted unless replaced. */
dd_status c64_machine_autostart_basic(c64_machine* m, dd_view_u8 file, dd_view_u8 entry);
/* Cold-starts with the disk in device 8, held as c64_machine_insert_disk holds it, and starts one of its files as a user
   would: LOAD"name",8,1, then RUN, or SYS to the load address of a file that loads above BASIC. A character that cannot
   be typed between quotes is typed as '?', and the LOAD still reads the entry stored under the name, though a drive
   would take what is typed as a pattern another file might match first. A name no entry has is taken as a pattern; an
   empty one is the first program. DD_NOT_FOUND, with nothing changed, when no file matches. */
dd_status c64_machine_autostart_disk(c64_machine* m, dd_view_u8 image, dd_view_u8 name);
/* Cold-starts and, once BASIC is ready, puts a PRG - or a P00's program - in memory as LOAD"",8,1 puts it, then runs it
   as c64_machine_autostart_disk does. The machine holds program until it has put it in memory, or a reset drops it. */
dd_status c64_machine_autostart_prg(c64_machine* m, dd_view_u8 program);
/* True while an autostart has a program to load or keys to type. A host can run frames as fast as it likes until then:
   the boot and the load take a moment rather than the seconds a real C64 takes. True too while a program has a TAP
   running and reads it, so it can turn true again as one loads its next part. Typing the screen editor has not taken
   within five seconds is dropped. */
bool c64_machine_autostarting(const c64_machine* m);
/* Copies PETSCII to type into the KERNAL's keyboard buffer a line at a time, each time the screen editor waits for a key;
   $0D ends a line. Typing not taken within five seconds is dropped. DD_LIMIT, typing nothing, when the text would take
   the typing waiting past C64_TYPING_CAPACITY. */
dd_status c64_machine_type_text(c64_machine* m, dd_view_u8 petscii);

/* Inserts a CRT cartridge, which the machine holds until it is ejected or replaced, and cold-starts from it: a normal
   cartridge through the KERNAL, an Ultimax one from its own reset vector. A malformed image leaves the machine, and any
   cartridge already in it, as they were. */
dd_status c64_machine_load_crt(c64_machine* m, dd_view_u8 image);
void c64_machine_eject_crt(c64_machine* m);

/* Mounts a D64, D71 or D81 image as device 8, which the machine holds until it is ejected or replaced. It stays mounted
   through resets, and the KERNAL's LOAD reads from it, so a program can LOAD more files while it runs and LOAD"$",8
   lists the directory. */
dd_status c64_machine_insert_disk(c64_machine* m, dd_view_u8 image);
void c64_machine_eject_disk(c64_machine* m);
bool c64_machine_has_disk(const c64_machine* m);

/* --- SID tunes ----------------------------------------------------------------------------------------------- */

/* Plays a PSID or RSID tune, which the machine holds until a reset or another tune: installs a player that calls its init
   routine, then its play routine from the interrupt its header asks for, and turns sound on. song is 1-based, or 0 for
   the tune's own start; a number past the tune's count plays its last. The player paints the tune's name, its sub-tunes
   and each voice's level on the screen, where keys 1-9 pick a sub-tune and X stops it. Fails as c64_read_sid_tune does
   (sid.h). */
dd_status c64_machine_load_sid(c64_machine* m, dd_view_u8 file, uint32_t song);
bool c64_machine_sid_player_active(const c64_machine* m);
uint32_t c64_machine_sid_song_count(const c64_machine* m); /* 0 when no tune is playing */
uint32_t c64_machine_sid_song(const c64_machine* m);       /* 1-based, 0 when no tune is playing */
/* Restarts the tune on another sub-tune: DD_NOT_FOUND with no tune playing, DD_INVALID_ARGUMENT for one it does not
   have. */
dd_status c64_machine_sid_select_song(c64_machine* m, uint32_t song);
/* Stops the tune and leaves a machine just reset. */
void c64_machine_stop_sid(c64_machine* m);

/* --- Sound --------------------------------------------------------------------------------------------------- */

/* Sound is off until a host turns it on (load_sid turns it on). While on, each SID register write is replayed at its
   cycle. */
void c64_machine_set_audio_enabled(c64_machine* m, bool enabled);
/* The active chip. Setting it while a tune plays also updates the player and applies to its other sub-tunes. A newly
   loaded tune takes its model from its own header. */
void c64_machine_set_sid_model(c64_machine* m, c64_sid_model model);
c64_sid_model c64_machine_sid_model(const c64_machine* m);
/* The rate generate_audio writes at, held between C64_MIN_SAMPLE_RATE and C64_MAX_SAMPLE_RATE. It survives reset. */
void c64_machine_set_audio_sample_rate(c64_machine* m, uint32_t hz);
uint32_t c64_machine_audio_sample_rate(const c64_machine* m);
/* The most samples the next c64_machine_generate_audio writes: the sound of the cycles run since the last, at the rate
   set, or 0 while sound is off. */
size_t c64_machine_audio_samples(const c64_machine* m);
/* Writes the sound of the cycles run since the last call into out, and the samples written to *written. Call once a
   frame, after exec. DD_TOO_SMALL, writing and taking nothing, when out holds fewer than c64_machine_audio_samples. */
dd_status c64_machine_generate_audio(c64_machine* m, dd_slice_i16 out, size_t* written);
/* What a SID monitor shows (sid.h). Perturbs nothing. */
void c64_machine_capture_sid(const c64_machine* m, c64_sid_snapshot* out);
/* Leaves a voice, 0-2, out of the sound while it keeps running, so unmuting it finds it mid-note. A listening aid rather
   than chip state: it survives reset and a change of tune. */
void c64_machine_set_sid_voice_muted(c64_machine* m, uint32_t voice, bool muted);
bool c64_machine_sid_voice_muted(const c64_machine* m, uint32_t voice);

#ifdef __cplusplus
}
#endif

#endif
