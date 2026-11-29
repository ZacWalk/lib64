#pragma once

// lib64 by Zac Walker
//
// SID tunes rendered for a desktop host's player, over libdesktop. lib64 runs a
// tune's play routine and its samples are kept as they are rendered, so a
// player reads any stretch of them and going back costs nothing; each frame's
// SID registers are kept beside them for a SID monitor to show. How long a tune
// lasts is found by running it apart, silently and far faster than it plays:
// until its last note has died away and nothing more sounds, or until it starts
// again from where it first began to repeat.

#include "libdesktop/platform.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lib64
{
	class machine;
}

namespace lib64::host
{
	// Seconds of a tune a player presents until the scan below says how long it lasts, and of one the scan cannot
	// tell: the file does not say, and a tune can play for ever. A tune that repeats ends in a fade.
	constexpr double sid_tune_seconds = 180.0;
	constexpr double sid_fade_seconds = 3.0;
	constexpr int sid_sample_rate = 44100;

	// The most of a tune the scan runs. Silent, it runs at nearly two hundred times the speed it plays, so this is at
	// most about ten seconds of a worker's time, for a tune it never finds the end of; a repeat has to be heard through
	// once more and a minute beyond before it counts, so the longest repeating tune it finds is a little under half of
	// it - the longest of the epics written for the chip.
	constexpr double sid_scan_seconds = 1800.0;
	// The span a tune's stream is declared with, so a tune the scan finds to be long has the room to play out.
	constexpr double sid_stream_seconds = sid_scan_seconds + sid_fade_seconds;

	// How long a tune lasts as far as running it shows: until it falls silent, the moment its last note has died
	// away; or until it starts again, the moment it begins to repeat. Unknown for a tune that does neither within the
	// scan.
	struct sid_tune_length
	{
		enum class ending
		{
			unknown,
			falls_silent,
			repeats,
		};

		ending how = ending::unknown;
		double seconds = 0.0;
	};

	// Runs one tune of a .sid file - song is 1-based, 0 the one the file starts on - for at most max_seconds of its
	// time, or until abandoned says to stop.
	sid_tune_length scan_sid_tune_length(core::cspan file, int song, double max_seconds = sid_scan_seconds,
	                                     const std::function<bool()>& abandoned = {});

	// The same for a file on disk, remembered for the file as it is - its path, size and content - so asking about a
	// tune again costs nothing. Unknown for a file that cannot be read as a tune.
	sid_tune_length find_sid_tune_length(core::file_path path, int song, const std::function<bool()>& abandoned = {});

	// How long a tune is heard for, by what a scan found: until it falls silent; through once and a fade as it starts
	// again where it repeats; and for the span every tune is given where the scan cannot tell.
	double sid_heard_seconds(const sid_tune_length& length);

	// The 25 registers the CPU writes: three voices of seven, then the filter and volume.
	constexpr int sid_register_count = 25;

	// What a SID monitor shows for one PAL frame of a tune: the last value the play routine wrote to each register -
	// the chip's registers are write-only - each voice's envelope level, and how many writes each register took during
	// the frame.
	struct sid_frame_state
	{
		std::array<std::uint8_t, sid_register_count> regs = {};
		std::array<std::uint8_t, 3> envelope = {};
		std::array<std::uint8_t, sid_register_count> writes = {};
	};

	// The voices the listener has silenced. A solo silences every other voice and takes precedence over the mutes, as
	// turbo8bit's player does. Neither is chip state: the tune keeps running underneath, so a voice comes back
	// mid-note.
	struct sid_voice_mix
	{
		std::array<bool, 3> muted = {};
		int solo = -1;

		bool is_silent(const int voice) const { return solo >= 0 ? voice != solo : muted[voice]; }

		std::uint8_t silent_mask() const
		{
			std::uint8_t mask = 0;
			for (int v = 0; v < 3; ++v)
				if (is_silent(v)) mask |= static_cast<std::uint8_t>(1 << v);
			return mask;
		}

		friend bool operator==(const sid_voice_mix&, const sid_voice_mix&) = default;
	};

	// The tune a render plays, from its header.
	struct sid_tune_details
	{
		std::string title;
		std::string author;
		std::string released;
		int songs = 1;
		int song = 1; // the tune this render plays, 1-based
		bool chip_8580 = false;
		bool ntsc = false;
		std::uint32_t clock_hz = 985248;
	};

	// One tune of a .sid file, rendered as it is read: mono samples at sid_sample_rate. The player's thread renders
	// through read; the UI thread reads the chip state and the samples already rendered. The samples are kept, so going
	// back is a copy and only going forward runs the emulator. The render is declared with the room a long tune needs;
	// where the tune ends within it starts as the span every tune once got, and moves to what find_sid_tune_end learns
	// - silence follows it.
	class sid_tune_render final
	{
	public:
		// song is 1-based; 0 plays the tune the file starts on.
		sid_tune_render(core::file_path path, int song, double seconds = sid_stream_seconds);
		~sid_tune_render();

		sid_tune_render(const sid_tune_render&) = delete;
		sid_tune_render& operator=(const sid_tune_render&) = delete;

		// Reads and checks the tune: false when the file is not one lib64 can play. Called on the thread that renders,
		// before anything else; again, it answers as it did the first time.
		bool load();

		// The samples the render is declared with.
		std::uint64_t sample_count() const;

		// Copies up to count samples starting at first into out, rendering any not rendered yet. Returns the number
		// copied, which is fewer only at the end.
		size_t read(std::uint64_t first, std::int16_t* out, size_t count);

		// Where the tune is heard to end, faded out if it repeats; silence follows it in the stream.
		double end_seconds() const;
		// Whether the end is what a scan found rather than the span every tune is given until one has.
		bool end_found() const { return _end_found.load(); }
		// Ends the tune where a scan says it does. An unknown length leaves the span every tune is given.
		void set_length(const sid_tune_length& length);

		// The chip as it was at a playback position. False until that frame is rendered.
		bool frame_at(double seconds, sid_frame_state& out) const;

		// The frames up to and including the one at a playback position, oldest first, so a monitor can fade what
		// changed recently. Returns how many there were.
		size_t frames_before(double seconds, sid_frame_state* out, size_t count) const;

		// The samples that end at a playback position, newest last. Returns how many there were.
		size_t samples_before(double seconds, std::int16_t* out, size_t count) const;

		sid_tune_details details() const;
		core::file_path path() const { return _path; }
		int requested_song() const { return _requested_song; }

		// Takes effect from the next frame rendered.
		void mix(const sid_voice_mix& m);

	private:
		void render_frame();
		// The sample as heard: the moments before the end fade out when the tune repeats, and nothing after it.
		std::int16_t faded(std::uint64_t at, std::int16_t sample) const;

		const core::file_path _path;
		const int _requested_song;
		const double _seconds;

		// The emulator and what only the rendering thread touches. Held for the whole of a read.
		mutable core::mutex _render_mutex;
		_Guarded_by_(_render_mutex) std::unique_ptr<lib64::machine> _machine;
		_Guarded_by_(_render_mutex) std::array<std::uint32_t, sid_register_count> _last_writes = {};
		_Guarded_by_(_render_mutex) bool _loaded = false;
		_Guarded_by_(_render_mutex) bool _load_ok = false;

		// What both threads read. Taken only for copies, never while the emulator runs.
		mutable core::mutex _data_mutex;
		_Guarded_by_(_data_mutex) std::vector<std::int16_t> _pcm;
		_Guarded_by_(_data_mutex) std::vector<std::uint64_t> _frame_starts;
		_Guarded_by_(_data_mutex) std::vector<sid_frame_state> _frames;
		_Guarded_by_(_data_mutex) sid_tune_details _details;
		std::atomic<std::uint64_t> _sample_count = 0;
		// Where the tune ends, and over how many samples before that it fades. Set at construction, then by a scan on
		// another thread; read by both.
		std::atomic<std::uint64_t> _end_samples = 0;
		std::atomic<std::uint64_t> _fade_samples = 0;
		std::atomic<bool> _end_found = false;

		std::atomic<std::uint8_t> _silent_mask = 0;
	};

	// Scans the tune a render plays and ends it where the scan says. Run on a worker: it holds the render only to read
	// what it needs and to publish what it finds, and stops early once the render is let go. True when it found an
	// end.
	bool find_sid_tune_end(const std::weak_ptr<sid_tune_render>& render);

	// The name of the waveforms a voice's control register selects, as the chip's data sheet abbreviates them; "OFF"
	// when none is selected.
	std::string sid_waveform_name(std::uint8_t control);

	// The chip a tune was written for, as a player and an index give its codec.
	std::string_view sid_chip_name(bool chip_8580);

	// The title, author and release a .sid file's header holds, as the format writes them: ISO-8859-1, padded to 32
	// bytes, here as UTF-8. lib64 reads them as ASCII, but composers' names need their accents. Empty when the data is
	// too short to hold a header; the caller has already checked it is one.
	struct sid_header_texts
	{
		std::string title;
		std::string author;
		std::string released;
	};

	sid_header_texts read_sid_header_texts(core::cspan data);

	// The equal-tempered note nearest a voice's frequency register, such as "A4"; empty for zero.
	std::string sid_note_name(std::uint16_t frequency, std::uint32_t clock_hz);
}
