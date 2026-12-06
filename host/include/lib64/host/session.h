#pragma once

// lib64 by Zac Walker
//
// A Commodore 64 run live in a desktop host, over libdesktop: lib64 starts a
// disk's program, a tape's, a program file or a cartridge as a user would, on a
// thread of its own, paced by the sound device, and each finished picture is
// published whole for the window to upload. The host's keyboard drives its
// joystick and keys.

#include "lib64/keyboard.h"

#include "libdesktop/platform.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lib64
{
	class machine;
}

namespace lib64::host
{
	// The live machine. Shared by its thread, which alone touches the emulator, and the UI thread, which reads the
	// published picture and status and hands over keys.
	class session final
	{
	public:
		enum class status
		{
			starting,
			running,
			failed,
			stopped,
		};

		// How the machine's thread is made: platform::start_thread's, ready for the shell, unless the host makes its
		// own - or, under a test, only notes that one was asked for and makes none.
		using thread_starter = std::function<
			platform::worker_thread_ptr(std::string_view name, std::function<void(platform::worker_thread&)> loop)>;

		// The file to run and, for a disk or a tape, the PETSCII name of the entry in it as it is stored. That entry
		// runs, whatever else its name would match as the pattern a drive takes it for.
		session(core::file_path path, std::vector<std::uint8_t> entry);
		~session();

		session(const session&) = delete;
		session& operator=(const session&) = delete;

		// Starts the machine on a thread of its own, named "emulator", which reads the file and plays through the
		// sound device named, or the default. picture_ready, where given, is called on that thread as each picture is
		// published, so the window can show it then rather than at its own next tick.
		void start(std::string audio_device, std::function<void()> picture_ready = {},
		           const thread_starter& start_thread = {});
		// Ends the machine within a frame, without waiting for its thread: letting the session go waits for that. Safe
		// to repeat.
		void stop();

		status state() const { return _status.load(); }
		bool running() const { return _status.load() == status::running; }

		// The newest finished picture and its number, which rises with each one. Null before the first.
		core::const_surface_ptr frame(std::uint64_t& number) const;

		// Input, from the UI thread; its thread applies it at the start of the next frame, so a press shorter than a
		// frame is still seen.
		void joystick(std::uint8_t bits);
		void key(int row, int col, bool pressed);
		void restore();
		void joystick_port(int port);
		int joystick_port() const { return _port.load(); }
		// 0 to 1, as the player's own volume.
		void volume(double v);

		// The thread's own steps, public for the tests: reading and starting the file, and one frame - emulated, with
		// its picture published. A frame's samples are written to out, which must hold max_frame_samples. Returns the
		// number of samples.
		bool boot(lib64::machine& m) const;
		int frame(lib64::machine& m, std::int16_t* out, bool publish);
		static constexpr int max_frame_samples = 4096;

		// The picture's size: the VIC-II's visible area, its border included.
		static constexpr int picture_width = 384;
		static constexpr int picture_height = 272;

		enum joystick_bits : std::uint8_t
		{
			joy_up = 0x01,
			joy_down = 0x02,
			joy_left = 0x04,
			joy_right = 0x08,
			joy_fire = 0x10,
		};

	private:
		void run(platform::worker_thread& self, const std::string& audio_device);
		void run_machine(platform::worker_thread& self, const std::string& audio_device);
		void apply_input(lib64::machine& m);
		void publish(const lib64::machine& m);

		const core::file_path _path;
		const std::vector<std::uint8_t> _entry;

		std::atomic<status> _status = status::starting;
		platform::worker_thread_ptr _thread;
		// Set before the thread starts and read only by it.
		std::function<void()> _picture_ready;

		std::atomic<std::uint8_t> _joystick = 0;
		// Directions and fire pressed since the thread last looked, so a tap is held for at least a frame.
		std::atomic<std::uint8_t> _joystick_taps = 0;
		std::atomic<int> _port = 2;
		std::atomic_bool _restore = false;
		std::atomic<int> _volume = 1000;

		struct key_change
		{
			std::uint8_t row;
			std::uint8_t col;
			bool pressed;
		};

		mutable core::mutex _input_mutex;
		_Guarded_by_(_input_mutex) std::vector<key_change> _keys;

		mutable core::mutex _frame_mutex;
		_Guarded_by_(_frame_mutex) core::const_surface_ptr _frame;
		_Guarded_by_(_frame_mutex) std::uint64_t _frame_number = 0;

		// The thread's two pictures, written in turn; one the UI still holds is replaced rather than reused.
		core::surface_ptr _surfaces[2];
		int _next_surface = 0;
	};

	// The keys held on the machine, kept on the UI thread. Arrows and Space are the joystick, Space the space bar too;
	// the other keys the C64 has are pressed where they sit on its keyboard, and Page Up is RESTORE. Key-ups are not
	// delivered, so a key is released once the keyboard reports it up.
	class keyboard
	{
	public:
		// False for a key that is not the C64's, so the application keeps it.
		bool press(session& target, platform::key key, bool repeat);
		// Releases the keys no longer held. Called on every tick while the machine runs.
		void sync(session& target);
		void release_all(session& target);

	private:
		struct held_key
		{
			platform::key key = platform::key::none;
			std::uint8_t joystick;
			std::optional<lib64::key> c64;
		};

		std::vector<held_key> _held;
		std::uint8_t _joystick = 0;
	};

	// The C64 key a host key stands for, held down where lib64::key_positions has it - with the C64's shift for a key
	// it types shifted. None for a key it does not have. Escape is the host's, to leave the machine, so RUN/STOP is on
	// Pause and F9.
	std::optional<lib64::key> c64_key(platform::key key);
}
