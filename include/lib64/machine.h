#pragma once

// lib64 by Zac Walker
//
// The Commodore 64 a host embeds: a PAL C64 with its media, run a frame at a
// time, giving back a picture and sound. The host supplies bytes and keys; the
// machine does no file I/O and owns no thread.
//
// A machine is used from one thread at a time; separate machines share nothing
// that changes, so each can run on a thread of its own. Every call that takes
// bytes copies what it keeps, so the caller's buffer need not outlive the call.

#include "lib64/debug.h"
#include "lib64/media.h"
#include "lib64/result.h"
#include "lib64/sid.h"
#include "lib64/video.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace lib64
{
	// A PAL frame: 63 cycles on each of 312 raster lines, at pal_clock_hz (sid.h).
	inline constexpr std::int32_t pal_cycles_per_frame = 63 * 312;

	// The sound generate_audio writes: one channel of signed 16-bit samples, at
	// default_sample_rate until a host asks for another between min_sample_rate
	// and max_sample_rate.
	inline constexpr int audio_channels = 1;
	inline constexpr std::uint32_t default_sample_rate = 44100;
	inline constexpr std::uint32_t min_sample_rate = 8000;
	inline constexpr std::uint32_t max_sample_rate = 96000;

	// A joystick's lines, as set_joystick presses them and joystick reads them back.
	inline constexpr std::uint8_t joystick_up = 0x01;
	inline constexpr std::uint8_t joystick_down = 0x02;
	inline constexpr std::uint8_t joystick_left = 0x04;
	inline constexpr std::uint8_t joystick_right = 0x08;
	inline constexpr std::uint8_t joystick_fire = 0x10;

	namespace detail
	{
		struct machine_access;
	}

	// Opaque copy of the emulated machine's hardware state (RAM, colour RAM, CPU,
	// VIC-II, CIAs, SID, cartridge, disk and queues), independent of debugger traps.
	struct machine_snapshot
	{
		struct impl;
		std::shared_ptr<const impl> data;
		explicit operator bool() const noexcept { return data != nullptr; }
	};

	class machine
	{
	public:
		// A machine just switched on, its KERNAL about to boot: nothing inserted,
		// audio and drawing off.
		machine();
		~machine();

		machine(const machine&) = delete;
		machine& operator=(const machine&) = delete;

		// Runs at least `cycles` CPU cycles from wherever the last run stopped,
		// finishing the instruction it ends in. Each run first applies the key
		// changes queued for it.
		void exec(std::int32_t cycles);
		// Runs as exec does to the end of the frame the raster is in, as RASTER comes
		// round to line 0 above the picture: after an exec_frame, pal_cycles_per_frame
		// less the cycles that run went past the end of its frame. A host showing the
		// C64 runs it a frame at a time this way; runs of pal_cycles_per_frame would
		// each stop a few cycles later in the frame, until where they stop - and the
		// seam between one frame and the next - crept down the picture.
		void exec_frame();
		// The cycles run since the machine was switched on or last reset.
		std::int64_t cycles() const noexcept;

		// A cold reset, as the power switch gives: RAM and every chip cleared, held
		// and queued keys let go and a playing tune left. A mounted disk and an
		// inserted cartridge stay, as they would in a real machine.
		void reset();

		// Raises the expansion port's IRQ line until the CPU takes the interrupt, at
		// the next instruction boundary.
		void irq();

		// --- The picture ------------------------------------------------------
		// Drawing is off until a host turns it on: a machine that only plays a tune
		// or runs text then runs faster. When on, each raster line is drawn as the
		// CPU finishes it.
		void set_render_enabled(bool enabled);
		// The picture, frame_width by frame_height pixels of 0x00RRGGBB (video.h),
		// the rows one after another. Valid as long as the machine. Each line is
		// drawn as the raster passes it, so after exec_frame the picture is one whole
		// frame, and after a run that stops partway down a frame it is the top of
		// that frame over the bottom of the last.
		std::span<const std::uint32_t, frame_width * frame_height> framebuffer() const noexcept;
		// A byte as the CPU reads it at an address, through the banking in force,
		// without the side effects a read has: an I/O register gives the RAM
		// beneath it.
		std::uint8_t peek(std::uint16_t address) const noexcept;
		// Side-effect-free peek of a specific address space (CPU bus, raw physical RAM,
		// colour RAM, VIC-II, CIA1, CIA2 or SID shadow registers).
		std::uint8_t peek(memory_space space, std::uint16_t address) const noexcept;
		// Writes a byte to the given address space (ram bypasses I/O banking; cpu writes
		// through the active bus; color/vic/cia1/cia2/sid write directly to that chip).
		void poke(memory_space space, std::uint16_t address, std::uint8_t value);
		// Copies bytes directly into physical 64 KiB RAM (wrapping cleanly if needed,
		// updating banking if $00/$01 is touched). Useful for loading assembled segments.
		void load_ram(std::uint16_t address, std::span<const std::uint8_t> data);
		// Reads or updates the 6510 CPU registers (set_registers also clears a JAM halt).
		cpu_registers registers() const noexcept;
		void set_registers(const cpu_registers& regs) noexcept;
		// The CPU, banking, VIC-II, CIA and SID state and a disassembly window around
		// the program counter (debug.h). Perturbs nothing.
		debug_snapshot capture_debug() const;

		// --- Debugging, traps, tracing, profiling and snapshots -----------------
		int add_breakpoint(std::uint16_t address, bool temporary = false, int ignore_count = 0);
		bool remove_breakpoint(int id);
		void clear_breakpoints();
		std::vector<breakpoint> breakpoints() const;

		int add_watchpoint(std::uint16_t start, std::uint16_t end, std::uint8_t kind,
		                   std::optional<std::uint8_t> match_value = std::nullopt);
		bool remove_watchpoint(int id);
		void clear_watchpoints();
		std::vector<watchpoint> watchpoints() const;

		void set_break_on_brk(bool enabled);
		bool break_on_brk() const noexcept;
		void set_break_on_jam(bool enabled);
		bool break_on_jam() const noexcept;
		bool has_debug_traps() const noexcept;

		// Flight-recorder ring buffer of recently executed instructions.
		void set_trace_enabled(bool enabled, std::size_t capacity = 256);
		bool trace_enabled() const noexcept;
		std::vector<trace_entry> trace() const;
		void clear_trace();

		// Debug-aware execution: honours breakpoints, watchpoints, BRK and JAM traps
		// (and records trace / profiler data when enabled).
		debug_event step_instruction();
		debug_event step_over(std::int32_t max_cycles = pal_cycles_per_frame * 10);
		debug_event step_out(std::int32_t max_cycles = pal_cycles_per_frame * 10);
		debug_event exec_debug(std::int32_t cycles, bool skip_first_bp = true);
		debug_event exec_frame_debug(bool skip_first_bp = true);
		debug_event run_to_raster(std::uint16_t line, std::int32_t max_cycles = pal_cycles_per_frame * 2);

		// Per-PC and optional span cycle profiler (span_start -> span_end, or loop
		// period when span_start == span_end).
		void start_profile(std::optional<std::uint16_t> span_start = std::nullopt,
		                   std::optional<std::uint16_t> span_end = std::nullopt);
		profile_data stop_profile();
		bool profiling() const noexcept;

		// Captures and restores the full emulated hardware state. Restoring keeps
		// active debugger traps, trace settings and profiler configuration intact.
		machine_snapshot save_snapshot() const;
		void restore_snapshot(const machine_snapshot& snapshot);

		// --- Keys and joysticks -----------------------------------------------
		// Keys are positions in the C64's keyboard matrix: row 0-7 its CIA's port A
		// line, column 0-7 its port B line. Positions outside it are ignored.
		// keyboard.h names the keys and says where each one is.
		//
		// Presses or releases a key at once. A press and a release that both come
		// between two exec calls are never seen; queue_key keeps them.
		void set_key(int row, int col, bool pressed);
		// Queues a key change for the next exec. Each exec starts by applying the
		// changes queued for it in order, at most one for each key, so every press
		// and release lasts a whole run: run a frame per exec and no tap is lost,
		// however short.
		void queue_key(int row, int col, bool pressed);
		// Applies every queued change now, in order, as a paused host does.
		void flush_keys();
		// Lets go of every key and drops the queued changes, as losing the keyboard to
		// another window should.
		void clear_keys();
		bool key_held(int row, int col) const noexcept;
		// Presses RESTORE, which is no key of the matrix but a pulse on the NMI line,
		// unless CIA2 holds the line low already; with RUN/STOP held, the KERNAL
		// warm-starts BASIC. Queued as queue_key queues a key.
		void press_restore();
		// Sets a joystick port, 1 or 2, to the joystick_* lines pressed. Another port
		// is ignored.
		void set_joystick(int port, std::uint8_t pressed);
		std::uint8_t joystick(int port) const noexcept;

		// --- Media --------------------------------------------------------------
		// Starts a file as a user would, told apart as identify tells it (media.h): a
		// disk's or a tape's entry by its name as stored - or, when no entry has the
		// name, as a pattern, as LOAD takes one; the first program when the name is
		// empty - a program file, a cartridge or a SID tune. Leaves the machine alone
		// on failure.
		result<> autostart(std::span<const std::uint8_t> file, std::span<const std::uint8_t> entry = {});
		// Cold-starts with the disk in device 8 and starts one of its files as a user
		// would: LOAD"name",8,1, then RUN, or SYS to the load address of a file that
		// loads above BASIC. A character that cannot be typed between quotes is typed
		// as '?', and the LOAD still reads the entry stored under the name, though a
		// drive would take what is typed as a pattern another file might match
		// first. A name no entry has is taken as a pattern; an empty one is the first
		// program.
		result<> autostart_disk(std::span<const std::uint8_t> image, std::span<const std::uint8_t> name = {});
		// Cold-starts, puts a PRG - or a P00's program - in memory as LOAD"",8,1 puts
		// it once BASIC is ready, and runs it as autostart_disk does.
		result<> autostart_prg(std::span<const std::uint8_t> program);
		// True while an autostart has a program to load or keys to type. A host can
		// run frames as fast as it likes until then: the boot and the load take a
		// moment rather than the seconds a real C64 takes. Typing the screen editor
		// has not taken within five seconds is dropped.
		bool autostarting() const noexcept;
		// Types PETSCII into the KERNAL's keyboard buffer a line at a time, each time
		// the screen editor waits for a key; $0D ends a line. Typing not taken within
		// five seconds is dropped.
		void type_text(std::span<const std::uint8_t> petscii);

		// Puts a PRG in memory at its load address, now. One that loads at BASIC's
		// start, $0801, gets BASIC's pointers set and RUN typed for it. Fails as
		// check_prg does, leaving memory alone.
		result<> load_prg(std::span<const std::uint8_t> program);
		// Whether load_prg takes the bytes: truncated without a load address and at
		// least a byte of program, malformed for a program that runs past $FFFF.
		// Lets a host refuse a file before it resets the machine to load it.
		static result<> check_prg(std::span<const std::uint8_t> program) noexcept;

		// Inserts a CRT cartridge and cold-starts from it: a normal cartridge through
		// the KERNAL, an Ultimax one from its own reset vector. A malformed image
		// leaves the machine, and any cartridge already in it, as they were.
		result<> load_crt(std::span<const std::uint8_t> image);
		void eject_crt();

		// Mounts a D64, D71 or D81 image as device 8. It stays mounted through resets,
		// and the KERNAL's LOAD reads from it, so a program can LOAD more files while
		// it runs and LOAD"$",8 lists the directory.
		result<> insert_disk(std::span<const std::uint8_t> image);
		void eject_disk();
		bool has_disk() const noexcept;

		// --- SID tunes ------------------------------------------------------------
		// Plays a PSID or RSID tune: installs a player that calls its init routine,
		// then its play routine from the interrupt its header asks for, and turns
		// audio on. song is 1-based, or 0 for the tune's own start; a number past the
		// tune's count plays its last. The player paints the tune's name, its
		// sub-tunes and each voice's level on the screen, where keys 1-9 pick a
		// sub-tune and X stops it. Fails as read_sid_tune does (sid.h).
		result<> load_sid(std::span<const std::uint8_t> file, int song = 0);
		bool sid_player_active() const noexcept;
		int sid_song_count() const noexcept; // 0 when no tune is playing
		int sid_song() const noexcept;       // 1-based, 0 when no tune is playing
		// Restarts the tune on another sub-tune: no_media with no tune playing,
		// out_of_range for one it does not have.
		result<> sid_select_song(int song);
		// Stops the tune and leaves a machine just reset.
		void stop_sid();

		// --- Sound ----------------------------------------------------------------
		// Generating sound is off until a host turns it on (load_sid turns it on).
		// While on, each SID register write is replayed at its cycle.
		void set_audio_enabled(bool enabled);
		void set_sid_model(sid_model model);
		// The rate generate_audio writes at, held between min_sample_rate and
		// max_sample_rate. It survives reset.
		void set_audio_sample_rate(std::uint32_t hz);
		std::uint32_t audio_sample_rate() const noexcept;
		// Writes the sound of the cycles run since the last call, up to out's size,
		// and answers how many samples it wrote. Call once a frame, after exec.
		std::size_t generate_audio(std::span<std::int16_t> out);
		// What a SID monitor shows (sid.h). Perturbs nothing.
		sid_snapshot capture_sid() const noexcept;
		// Leaves a voice, 0-2, out of the sound while it keeps running, so unmuting it
		// finds it mid-note. A listening aid rather than chip state: it survives reset
		// and a change of tune.
		void set_sid_voice_muted(int voice, bool muted);
		bool sid_voice_muted(int voice) const noexcept;

	private:
		struct impl;
		friend struct detail::machine_access;
		std::unique_ptr<impl> _impl;
	};
}
