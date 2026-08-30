// lib64 by Zac Walker
//
// A Commodore 64 run live in a desktop host (lib64/host/session.h): the machine
// on a thread of its own, paced by the sound device and its pictures published
// whole, and the host's keys as the C64's.

#include "lib64/host/session.h"

#include "lib64/machine.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <memory>

namespace lib64::host
{
	namespace
	{
		// The largest file the machine is given: a 1 MB EasyFlash cartridge with its headers, with room to spare.
		constexpr size_t max_c64_file_bytes = 4 * 1024 * 1024;
		// A PAL frame: 19656 cycles at 985248 Hz.
		constexpr double frame_seconds = lib64::pal_cycles_per_frame / static_cast<double>(lib64::pal_clock_hz);
		// The sound device's ring: long enough to ride out a slow frame, short enough that a key is heard promptly.
		constexpr double audio_ring_seconds = 0.08;
		// Sound queued before the device starts, so it does not run dry on its first period.
		constexpr double audio_prime_seconds = 0.04;
		// While the KERNAL boots and the program loads, frames run as fast as they go and only some are shown.
		constexpr int warp_frames_per_picture = 8;

		// The sound device in its own format: each frame's mono samples converted and spread over the front left and
		// right speakers, at the device's rate or a whole fraction of it. Writing waits for room, which is what paces
		// the machine to the device's clock.
		class c64_audio
		{
		public:
			bool open(const std::string& device, lib64::machine& m)
			{
				_out = platform::create_audio_output(device, audio_ring_seconds);
				if (!_out) return false;

				_format = _out->format();
				const auto supported = _format.sample_format == platform::audio_sample_format::float32 ||
				                       _format.sample_format == platform::audio_sample_format::int16 ||
				                       _format.sample_format == platform::audio_sample_format::int32;

				_repeat = 1;
				while (_format.sample_rate / _repeat > 96000) ++_repeat;

				if (!supported || _format.channels == 0 || _format.sample_rate < 8000 ||
				    _format.sample_rate % _repeat != 0)
				{
					_out.reset();
					return false;
				}

				m.set_audio_sample_rate(_format.sample_rate / _repeat);
				return true;
			}

			// False once the device is lost or the machine is stopping.
			bool write(const std::int16_t* pcm, const int count, const platform::worker_thread& self)
			{
				const auto channels = _format.channels;
				const size_t sample_bytes = _format.sample_format == platform::audio_sample_format::int16 ? 2 : 4;
				const auto frames = static_cast<size_t>(count) * _repeat;
				_bytes.resize(frames * channels * sample_bytes);

				auto* p = _bytes.data();
				for (int i = 0; i < count; ++i)
				{
					for (std::uint32_t r = 0; r < _repeat; ++r)
					{
						for (std::uint32_t c = 0; c < channels; ++c)
						{
							const std::int16_t s = c < 2 ? pcm[i] : 0;
							if (_format.sample_format == platform::audio_sample_format::float32)
							{
								const float f = s / 32768.0f;
								std::memcpy(p, &f, sizeof(f));
							}
							else if (_format.sample_format == platform::audio_sample_format::int32)
							{
								const std::int32_t v = static_cast<std::int32_t>(s) * 65536;
								std::memcpy(p, &v, sizeof(v));
							}
							else
							{
								std::memcpy(p, &s, sizeof(s));
							}
							p += sample_bytes;
						}
					}
				}

				size_t offset = 0;
				while (offset < _bytes.size())
				{
					offset += _out->write({_bytes.data() + offset, _bytes.size() - offset});
					if (offset >= _bytes.size()) break;

					if (!_started)
					{
						_out->start();
						_started = true;
					}

					// The thread's wake is set only to stop it, which ends the wait at once.
					if (self.stopping() || _out->is_device_lost()) return false;
					_out->wait_for_buffer(self.wake_event(), std::chrono::milliseconds{50});
				}

				_queued += frames;
				if (!_started && _queued >= static_cast<size_t>(_format.sample_rate * audio_prime_seconds))
				{
					_out->start();
					_started = true;
				}

				return !_out->is_device_lost();
			}

			void volume(const double v) const
			{
				if (_out) _out->set_volume(static_cast<float>(v));
			}

			void close()
			{
				if (_out)
				{
					_out->stop();
					_out.reset();
				}
			}

		private:
			platform::audio_output_ptr _out;
			platform::audio_output_format _format;
			std::uint32_t _repeat = 1;
			std::vector<std::uint8_t> _bytes;
			size_t _queued = 0;
			bool _started = false;
		};
	}

	session::session(core::file_path path, std::vector<std::uint8_t> entry) : _path(path), _entry(std::move(entry))
	{
	}

	// The thread runs on the session, so it has ended before anything it uses goes.
	session::~session()
	{
		if (_thread) _thread->stop();
	}

	void session::start(std::string audio_device, std::function<void()> picture_ready,
	                    const thread_starter& start_thread)
	{
		_picture_ready = std::move(picture_ready);
		auto loop = [this, device = std::move(audio_device)](platform::worker_thread& self)
		{
			run(self, device);
		};
		_thread = start_thread ? start_thread("emulator", std::move(loop))
		                       : platform::start_thread("emulator", std::move(loop), platform::thread_purpose::shell);
	}

	void session::stop()
	{
		if (_thread) _thread->request_stop();
	}

	core::const_surface_ptr session::frame(std::uint64_t& number) const
	{
		core::exclusive_lock lock(_frame_mutex);
		number = _frame_number;
		return _frame;
	}

	void session::joystick(const std::uint8_t bits)
	{
		_joystick = bits;
		_joystick_taps.fetch_or(bits);
	}

	void session::key(const int row, const int col, const bool pressed)
	{
		core::exclusive_lock lock(_input_mutex);
		_keys.push_back({static_cast<std::uint8_t>(row), static_cast<std::uint8_t>(col), pressed});
	}

	void session::restore()
	{
		_restore = true;
	}

	void session::joystick_port(const int port)
	{
		_port = port == 1 ? 1 : 2;
	}

	void session::volume(const double v)
	{
		_volume = std::clamp(core::round(v * 1000.0), 0, 1000);
	}

	bool session::boot(lib64::machine& m) const
	{
		const auto bytes = platform::blob_head_from_file(_path, max_c64_file_bytes);
		if (bytes.empty() || bytes.size() >= max_c64_file_bytes) return false;

		// lib64 tells the file apart as it lists it, so a file runs as what its listing shows: a disk's or a tape's
		// entry by the name it is stored under, a program file or a cartridge.
		const auto started = m.autostart({bytes.data(), bytes.size()}, _entry);
		if (!started) core::log(__FUNCTION__, lib64::describe(started.error()));
		return started.has_value();
	}

	void session::apply_input(lib64::machine& m)
	{
		// The joystick's bits are lib64's lines.
		static_assert(joy_up == lib64::joystick_up && joy_down == lib64::joystick_down &&
		              joy_left == lib64::joystick_left && joy_right == lib64::joystick_right &&
		              joy_fire == lib64::joystick_fire);

		const auto bits = static_cast<std::uint8_t>(_joystick.load() | _joystick_taps.exchange(0));
		const auto port = _port.load();
		m.set_joystick(port, bits);
		m.set_joystick(port == 1 ? 2 : 1, 0);

		std::vector<key_change> keys;
		{
			core::exclusive_lock lock(_input_mutex);
			keys.swap(_keys);
		}

		for (const auto& k : keys) m.queue_key(k.row, k.col, k.pressed);
		if (_restore.exchange(false)) m.press_restore();
	}

	void session::publish(const lib64::machine& m)
	{
		static_assert(picture_width == lib64::frame_width && picture_height == lib64::frame_height);
		constexpr int w = picture_width;
		constexpr int h = picture_height;

		// The picture written into is never the newest, which the UI may be reading; one it still holds from before
		// is left to it and replaced.
		auto& slot = _surfaces[_next_surface];
		if (!slot || slot.use_count() > 1) slot = std::make_shared<core::surface>();

		// The frame buffer is 0x00RRGGBB, which in memory is the blue, green, red order a bgrx8 surface holds.
		if (!slot->assign(core::packed_view(m.framebuffer().data(), w, h))) return;

		{
			core::exclusive_lock lock(_frame_mutex);
			_frame = slot;
			++_frame_number;
		}

		_next_surface ^= 1;

		// Shown as it is made: a picture waiting for the window's own timer, which keeps no step with the 50 Hz
		// machine, is now and then replaced before it is shown, and the scroll stutters.
		if (_picture_ready) _picture_ready();
	}

	int session::frame(lib64::machine& m, std::int16_t* out, const bool publish_picture)
	{
		apply_input(m);
		// To the end of the frame, so each picture is a whole one, whatever an earlier run left.
		m.exec_frame();
		const auto samples = static_cast<int>(m.generate_audio({out, max_frame_samples}));
		if (publish_picture) publish(m);
		return samples;
	}

	void session::run(platform::worker_thread& self, const std::string& audio_device)
	{
		try
		{
			run_machine(self, audio_device);
		}
		catch (const std::exception& e)
		{
			// The thread would log it and end, leaving a machine that claims to run and never shows a frame.
			core::log(__FUNCTION__, e.what());
			_status = status::failed;
		}
	}

	void session::run_machine(platform::worker_thread& self, const std::string& audio_device)
	{
		auto m = std::make_unique<lib64::machine>();

		if (self.stopping() || !boot(*m))
		{
			_status = self.stopping() ? status::stopped : status::failed;
			return;
		}

		m->set_render_enabled(true);

		c64_audio audio;
		auto has_audio = audio.open(audio_device, *m);
		auto volume = -1;
		std::vector<std::int16_t> pcm(max_frame_samples);
		auto warping = true;
		auto warp_frames = 0;
		auto next = core::now();

		_status = status::running;

		while (!self.stopping())
		{
			// The boot and the load run unpaced and silent; the program starts at the machine's own speed.
			if (warping && !m->autostarting())
			{
				warping = false;
				m->set_audio_enabled(has_audio);
				next = core::now();
			}

			if (warping)
			{
				frame(*m, pcm.data(), ++warp_frames % warp_frames_per_picture == 0);
				continue;
			}

			const auto samples = frame(*m, pcm.data(), true);

			if (has_audio)
			{
				if (const auto v = _volume.load(); v != volume)
				{
					volume = v;
					audio.volume(v / 1000.0);
				}

				if (audio.write(pcm.data(), samples, self)) continue;
				if (self.stopping()) break;

				// The device went away: carry on, silent, by the clock.
				audio.close();
				has_audio = false;
				m->set_audio_enabled(false);
				next = core::now();
			}

			next += frame_seconds;
			const auto wait = next - core::now();
			if (wait > 0.001) self.wait(std::chrono::milliseconds(static_cast<std::int64_t>(wait * 1000.0) + 1));
			else if (wait < -0.25) next = core::now();
		}

		audio.close();
		_status = status::stopped;
	}

	std::optional<lib64::key> c64_key(const char32_t key)
	{
		// Only letters and digits are characters: other key codes share values with lower-case ASCII.
		if ((key >= U'A' && key <= U'Z') || (key >= U'0' && key <= U'9')) return lib64::key_for_character(key);

		using enum lib64::key;

		switch (key)
		{
		case platform::keys::OEM_COMMA: return comma;
		case platform::keys::OEM_PERIOD: return period;
		case platform::keys::OEM_2: return slash;
		case platform::keys::OEM_1: return semicolon;
		case platform::keys::OEM_MINUS: return minus;
		case platform::keys::OEM_PLUS: return plus;
		case platform::keys::OEM_3: return left_arrow;
		case platform::keys::OEM_7: return colon;
		case platform::keys::OEM_4: return at;
		case platform::keys::OEM_6: return asterisk;
		case platform::keys::OEM_5:
		case platform::keys::OEM_102: return up_arrow;
		case platform::keys::NEXT: return equals;
		case platform::keys::END: return pound;
		case platform::keys::RETURN: return return_;
		case platform::keys::SPACE: return space;
		case platform::keys::BACK:
		case platform::keys::DEL: return inst_del;
		case platform::keys::INSERT: return insert;
		case platform::keys::SHIFT: return left_shift;
		case platform::keys::CONTROL: return ctrl;
		case platform::keys::TAB: return commodore;
		case platform::keys::HOME: return clr_home;
		// Escape leaves the machine, so RUN/STOP is on Pause and F9.
		case platform::keys::PAUSE:
		case platform::keys::F9: return run_stop;
		case platform::keys::F1: return f1;
		case platform::keys::F2: return f2;
		case platform::keys::F3: return f3;
		case platform::keys::F4: return f4;
		case platform::keys::F5: return f5;
		case platform::keys::F6: return f6;
		case platform::keys::F7: return f7;
		case platform::keys::F8: return f8;
		default: return std::nullopt;
		}
	}

	namespace
	{
		std::uint8_t joystick_bit(const char32_t key)
		{
			if (key == platform::keys::UP) return session::joy_up;
			if (key == platform::keys::DOWN) return session::joy_down;
			if (key == platform::keys::LEFT) return session::joy_left;
			if (key == platform::keys::RIGHT) return session::joy_right;
			if (key == platform::keys::SPACE) return session::joy_fire;
			return 0;
		}

		void hold_c64_key(session& target, const std::optional<lib64::key> key, const bool pressed)
		{
			if (!key) return;
			for (const auto [row, col] : lib64::key_positions(*key)) target.key(row, col, pressed);
		}
	}

	bool keyboard::press(session& target, const char32_t key, const bool repeat)
	{
		// RESTORE is not a held key but a pulse on the NMI line.
		if (key == platform::keys::PRIOR)
		{
			if (!repeat) target.restore();
			return true;
		}

		if (std::ranges::find(_held, key, &held_key::key) != _held.end()) return true;

		// Space is the joystick's fire and the C64's space bar both, as in lib64's own host, so a title screen that
		// waits for SPACE starts as one that waits for fire does.
		held_key held{key, joystick_bit(key), std::nullopt};
		if (!held.joystick || key == platform::keys::SPACE) held.c64 = c64_key(key);
		if (!held.joystick && !held.c64) return false;

		if (held.joystick)
		{
			_joystick |= held.joystick;
			target.joystick(_joystick);
		}

		hold_c64_key(target, held.c64, true);
		_held.push_back(held);
		return true;
	}

	void keyboard::sync(session& target)
	{
		auto joystick = _joystick;

		std::erase_if(_held, [&](const held_key& held)
		{
			if (platform::is_key_down_async(held.key)) return false;

			joystick &= static_cast<std::uint8_t>(~held.joystick);
			hold_c64_key(target, held.c64, false);
			return true;
		});

		if (joystick != _joystick)
		{
			_joystick = joystick;
			target.joystick(_joystick);
		}
	}

	void keyboard::release_all(session& target)
	{
		for (const auto& held : _held) hold_c64_key(target, held.c64, false);

		_held.clear();
		_joystick = 0;
		target.joystick(0);
	}
}
