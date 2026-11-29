// lib64 by Zac Walker
//
// The C64 host is a libdesktop ui::shell application: the shell makes its
// window, menu bar and keys. The emulator remains a byte-in/byte-out library,
// reached through its public headers alone: this file owns media files, which
// host key stands for which C64 key, presentation, menus, settings and the
// audio clock.

#include "lib64/keyboard.h"
#include "lib64/machine.h"
#include "libdesktop/ui.h"
#include "libdesktop/ui/shell.h"
#include "libdesktop/ui/test_support.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
	constexpr std::string_view kProductName = "lib64";
	constexpr int kFramebufferW = lib64::frame_width;
	constexpr int kFramebufferH = lib64::frame_height;
	constexpr int kSampleRate = 44100;
	constexpr int kCyclesPerFrame = lib64::pal_cycles_per_frame;
	// The PAL frames the emulator runs a second by the wall clock, without a stream to keep its time: the PAL clock over
	// a frame's cycles, a little over fifty.
	constexpr double kFramesPerSecond = static_cast<double>(lib64::pal_clock_hz) / lib64::pal_cycles_per_frame;
	constexpr size_t kMaxFileSize = 16 * 1024 * 1024;
	constexpr int kAudioBlocks = 4;
	// The menu bar's height before it is measured, at 100%.
	constexpr int kMenuReserve = 32;
	// The debug panel's widest line, in characters.
	constexpr int kPanelColumns = 31;
	// The most frames a file's start may take - the KERNAL's boot, then typing LOAD and RUN - which is longer than the
	// screen editor waits for what is typed.
	constexpr int kMaxStartFrames = 600;

	enum class arrow_mode
	{
		cursor,
		joystick1,
		joystick2,
	};

	lib64::machine g_machine;

	ui::window_frame_ptr g_frame;
	// The C64's picture, and beside it the debug panel's picture and the bar that sizes the panel.
	std::shared_ptr<ui::surface_element> g_screen;
	std::shared_ptr<ui::surface_element> g_panel;
	ui::element_ptr g_splitter;
	core::surface_ptr g_panel_picture;
	std::mutex g_machine_mutex;

	struct frame_snapshot
	{
		std::vector<uint32_t> pixels = std::vector<uint32_t>(static_cast<size_t>(kFramebufferW) * kFramebufferH);
		lib64::debug_snapshot debug;
	};

	std::mutex g_frame_mutex;
	frame_snapshot g_frames[3];
	int g_frame_write = 0;
	int g_frame_ready = 1;
	int g_frame_read = 2;
	bool g_frame_fresh = false;

	std::atomic<bool> g_running{true};
	std::atomic<bool> g_shutting_down{false};
	std::atomic<bool> g_ui_tick_pending{false};
	std::atomic<bool> g_sid_stopped_pending{false};
	std::atomic<uint32_t> g_media_generation{0};
	std::atomic<uint32_t> g_sid_stopped_generation{0};
	std::atomic<bool> g_audio_failure_pending{false};
	std::atomic<bool> g_restore_sent{false};
	bool g_headless = false;
	// The window is out of sight - -test's, or an agent's session's unless it asks to be seen - so it is neither
	// heard nor remembered: no audio, and the user's settings neither read nor written.
	bool g_unseen = false;
	std::atomic<bool> g_paused{false};
	std::atomic<bool> g_show_debug{false};
	std::atomic<bool> g_audio_ok{false};
	bool g_sound_started = false;
	std::atomic<bool> g_sid_playing{false};
	std::atomic<arrow_mode> g_arrow_mode{arrow_mode::cursor};
	std::atomic<uint8_t> g_joystick{0};
	std::atomic<uint8_t> g_joystick_taps{0};
	std::atomic<int64_t> g_emu_frames{0};

	std::string g_media;
	lib64::media_kind g_media_kind = lib64::media_kind::unknown;
	bool g_cart_inserted = false;
	bool g_disk_inserted = false;
	core::file_path g_start_path;
	// The emulator's own thread, which runs it a PAL frame at a time.
	platform::worker_thread_ptr g_emulation_thread;

	struct ui_settings
	{
		uint32_t panel_w96 = 0;
		bool show_debug = false;
	};

	ui_settings g_settings;
	// The user's settings are read and written: the window can be seen, and the app's folder was found.
	bool g_settings_available = false;
	int g_dpi = 96;
	int g_panel_w = 0;
	bool g_dragging = false;
	bool g_end_session_saved = false;

	core::sizei g_client;
	std::vector<int16_t> g_audio_scratch(4096);

	// A host key held down, and the C64 key it presses.
	struct held_key
	{
		char32_t key = 0;
		lib64::key c64 = {};
	};

	std::vector<held_key> g_held_keys;

	// The process's settings - the debug panel's, and the window's place, which the shell keeps - are kept in the
	// app's roaming folder, where the panel's always were. A window out of sight leaves the user's settings alone.
	void configure_settings()
	{
		if (g_unseen) return;
		const auto roaming = platform::known_path(platform::known_folder::roaming_app_data);
		if (roaming.is_empty()) return;

		platform::use_settings_folder(roaming.combine("lib64"));
		g_settings_available = true;
	}

	void load_ui_settings(const platform::setting_file_ptr& store)
	{
		if (!g_settings_available || !store) return;
		g_settings.panel_w96 = static_cast<uint32_t>(std::max(0, store->get("panel", "width", 0)));
		g_settings.show_debug = store->get("panel", "visible", false);
	}

	void save_settings()
	{
		if (!g_frame) return;
		g_end_session_saved = true;
		if (g_headless || !g_settings_available) return;

		const auto store = platform::settings();
		store->write("panel", "width", std::max(0, core::mul_div(g_panel_w, 96, std::max(1, g_dpi))));
		store->write("panel", "visible", g_show_debug.load());
	}

	// What could not be done, where something could not.
	void report(const std::string_view message)
	{
		if (message.empty()) return;
		if (g_frame)
			platform::message_box(nullptr, message, kProductName,
			                      {platform::message_box_buttons::ok, platform::message_box_icon::warning});
		else platform::show_error(message);
	}

	// A file's bytes, or none and why.
	std::vector<uint8_t> read_file(const core::file_path& path, std::string& why)
	{
		const auto file = platform::open_file(path, platform::file_open_mode::read);
		if (!file)
		{
			why = "Cannot open that file.";
			return {};
		}

		const auto size64 = file->size();
		if (size64 == 0 || size64 > kMaxFileSize)
		{
			why = size64 == 0 ? "The file is empty." : "The file is too big to be C64 media.";
			return {};
		}

		std::vector<uint8_t> bytes(static_cast<size_t>(size64));
		size_t offset = 0;
		while (offset < bytes.size())
		{
			const auto read = file->read(bytes.data() + offset, bytes.size() - offset);
			if (read == 0)
			{
				why = "Cannot read that file.";
				return {};
			}
			offset += static_cast<size_t>(read);
		}
		return bytes;
	}

	// A PRG has no signature, so lib64 takes most small files for one: only a file named as a program - a .prg, a
	// .p00 to .p99, or a name without an extension - is started as one.
	bool named_like_program(const core::file_path& path)
	{
		const auto extension = path.extension();
		if (extension.empty() || core::icmp(extension, ".prg") == 0) return true;
		const auto digit = [](const char c)
		{
			return c >= '0' && c <= '9';
		};
		return extension.size() == 4 && (extension[1] == 'p' || extension[1] == 'P') && digit(extension[2]) &&
		       digit(extension[3]);
	}

	void stop_audio();
	void stop_emulation_worker();
	void reset_audio_clock();
	void update_title();
	void draw_panel(const ui::frame_ptr& frame);

	// A message for the user: what could not be done, and lib64's reason.
	std::string failure(const std::string_view what, const lib64::error why)
	{
		return std::string(what) + " " + lib64::describe(why);
	}

	// What could not be started, for the message that says so.
	std::string_view start_failure(const lib64::media_kind kind)
	{
		switch (kind)
		{
		case lib64::media_kind::sid: return "Not a valid SID file.";
		case lib64::media_kind::cartridge: return "Not a valid CRT file.";
		case lib64::media_kind::disk: return "The program on this disk could not be started.";
		case lib64::media_kind::tape: return "The program on this tape could not be started.";
		default: return "Not a valid PRG file.";
		}
	}

	// Starts a file as File > Open and a drop do, as a user would: a disk's or a tape's first program, or a program
	// file, loaded and run - the disk left in the drive for what the program loads later - a cartridge plugged in, a
	// tune played. Why not, where it cannot; a file that is none of these leaves the running machine alone.
	std::string load_file(const core::file_path& path)
	{
		std::string error;
		const auto bytes = read_file(path, error);
		if (bytes.empty()) return error;

		const auto kind = lib64::identify(bytes);
		if (kind == lib64::media_kind::unknown || (kind == lib64::media_kind::program && !named_like_program(path)))
			return "Not a C64 program, tape, cartridge, SID tune or disk image.";

		// All but a cartridge and a tune start from BASIC, which a cartridge left in would start in place of.
		const bool from_basic = kind != lib64::media_kind::cartridge && kind != lib64::media_kind::sid;
		const bool ejected = from_basic && g_cart_inserted;
		bool loaded = false;

		{
			std::lock_guard lock(g_machine_mutex);
			if (ejected) g_machine.eject_crt();
			if (const auto started = g_machine.autostart(bytes); started)
			{
				// The boot and the load run at once rather than at the C64's speed: nobody waits for them.
				for (int frame = 0; frame < kMaxStartFrames && g_machine.autostarting(); ++frame)
					g_machine.exec_frame();
				loaded = true;
			}
			else if (kind == lib64::media_kind::disk && started.error() == lib64::error::not_found &&
			         g_machine.insert_disk(bytes))
			{
				// A disk with no program on it goes in the drive all the same, for LOAD"$",8.
				g_machine.reset();
				g_machine.exec(3'000'000);
				loaded = true;
				error = "No program found on this disk. It is still in the drive.";
			}
			else
			{
				error = failure(start_failure(kind), started.error());
			}

			if (loaded)
			{
				reset_audio_clock();
				g_machine.set_audio_enabled(true);
				g_sid_playing.store(g_machine.sid_player_active());
			}
		}

		if (ejected)
		{
			// Out whether or not what was opened started.
			g_cart_inserted = false;
			g_media.clear();
			g_media_kind = lib64::media_kind::unknown;
		}
		if (loaded)
		{
			if (kind == lib64::media_kind::cartridge) g_cart_inserted = true;
			if (kind == lib64::media_kind::disk) g_disk_inserted = true;
			g_media = path.name();
			g_media_kind = kind;
		}
		if (loaded || ejected)
		{
			g_media_generation.fetch_add(1);
			update_title();
		}

		return error;
	}

	void open_dialog()
	{
		const std::vector<platform::file_dialog_filter> filters = {
			{"C64 Files", "*.prg;*.p00;*.t64;*.crt;*.sid;*.d64;*.d71;*.d81"},
			{"Programs", "*.prg;*.p00"},
			{"Tapes", "*.t64"},
			{"Cartridges", "*.crt"},
			{"SID Tunes", "*.sid;*.psid"},
			{"Disk Images", "*.d64;*.d71;*.d81"},
			{"All Files", "*.*"},
		};
		std::vector<core::file_path> paths;
		if (platform::prompt_for_open_paths(nullptr, paths, filters, false) && !paths.empty())
			report(load_file(paths.front()));
	}

	void release_all_keys()
	{
		g_held_keys.clear();
		std::lock_guard lock(g_machine_mutex);
		g_joystick.store(0);
		g_joystick_taps.store(0);
		g_restore_sent.store(false);
		g_machine.clear_keys();
	}

	void set_arrow_mode(const arrow_mode mode)
	{
		g_arrow_mode.store(mode);
		if (mode == arrow_mode::cursor)
		{
			g_joystick.store(0);
			g_joystick_taps.store(0);
		}
		update_title();
	}

	void apply_joystick()
	{
		const arrow_mode mode = g_arrow_mode.load();
		if (mode == arrow_mode::cursor)
		{
			g_machine.set_joystick(1, 0);
			g_machine.set_joystick(2, 0);
			return;
		}

		const uint8_t bits = static_cast<uint8_t>(g_joystick.load() | g_joystick_taps.exchange(0));
		const int port = mode == arrow_mode::joystick1 ? 1 : 2;
		const int other = port == 1 ? 2 : 1;
		g_machine.set_joystick(port, bits);
		g_machine.set_joystick(other, 0);
	}

	void send_key(const lib64::key c64, const bool pressed)
	{
		std::lock_guard lock(g_machine_mutex);

		if (g_paused.load())
		{
			g_machine.flush_keys();
			for (const auto [row, col] : lib64::key_positions(c64)) g_machine.set_key(row, col, pressed);
		}
		else
		{
			for (const auto [row, col] : lib64::key_positions(c64)) g_machine.queue_key(row, col, pressed);
		}
	}

	// The C64 key a host key stands for, by where it sits, as VICE maps them: letters and digits are themselves and
	// the punctuation around them the C64's in the same places; Escape is RUN/STOP, Tab the Commodore key, and Up
	// and Left the C64's shifted cursor keys.
	std::optional<lib64::key> c64_key(const char32_t key)
	{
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
		case platform::keys::SHIFT: return left_shift;
		case platform::keys::CONTROL: return ctrl;
		case platform::keys::TAB: return commodore;
		case platform::keys::ESCAPE: return run_stop;
		case platform::keys::HOME: return clr_home;
		case platform::keys::DOWN: return cursor_down;
		case platform::keys::RIGHT: return cursor_right;
		case platform::keys::UP: return cursor_up;
		case platform::keys::LEFT: return cursor_left;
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

	class audio_pacer
	{
	public:
		enum class submit_result
		{
			no_stream,
			not_ready,
			submitted,
			rejected,
		};

		void set_stream(platform::audio_stream_ptr stream) { _stream = std::move(stream); }

		// Checking before generate_audio is important: a full ring must not
		// advance SID's audio clock and then silently lose that frame.
		submit_result submit(lib64::machine& c64)
		{
			if (!_stream) return submit_result::no_stream;
			if (!_stream->can_write()) return submit_result::not_ready;

			const auto count = c64.generate_audio(_samples);
			if (count == 0) return submit_result::submitted;
			return _stream->write(std::span<const int16_t>(_samples.data(), count)) ? submit_result::submitted
			                                                                        : submit_result::rejected;
		}

		void stop()
		{
			if (_stream) _stream->stop();
		}

	private:
		platform::audio_stream_ptr _stream;
		std::vector<int16_t> _samples = std::vector<int16_t>(4096);
	};

	audio_pacer g_audio_pacer;
	platform::audio_stream_ptr g_audio;
	// When the emulation thread's next frame is due: whenever the stream has room for its sound while audio plays,
	// by the wall clock otherwise. Like the stream, guarded by g_machine_mutex.
	ui::step_pacer g_step_pacer{kFramesPerSecond};

	void start_audio()
	{
		std::lock_guard lock(g_machine_mutex);
		if (g_audio || g_unseen) return;
		if (!platform::sound_init()) return;

		g_audio = platform::create_audio_stream(kSampleRate, 1, kAudioBlocks);
		if (!g_audio)
		{
			platform::sound_shutdown();
			return;
		}

		g_audio_pacer.set_stream(g_audio);
		g_step_pacer.pace_by(g_audio);
		g_sound_started = true;
		g_audio_ok.store(true);
		update_title();
	}

	void stop_audio()
	{
		std::lock_guard lock(g_machine_mutex);
		if (g_audio)
		{
			g_audio_pacer.stop();
			g_step_pacer.pace_by(nullptr);
			g_audio.reset();
			g_audio_pacer.set_stream(nullptr);
		}
		if (g_sound_started)
		{
			platform::sound_shutdown();
			g_sound_started = false;
		}
		g_audio_ok.store(false);
	}

	void reset_audio_clock()
	{
		if (g_audio) g_audio->stop();
		g_machine.set_audio_enabled(true);
	}

	void reset_machine()
	{
		bool was_sid = false;
		{
			std::lock_guard lock(g_machine_mutex);
			was_sid = g_sid_playing.load();
			g_machine.reset();
			reset_audio_clock();
			g_sid_playing.store(false);
			g_media_generation.fetch_add(1);
		}
		if (was_sid)
		{
			g_media.clear();
			g_media_kind = lib64::media_kind::unknown;
		}
		update_title();
	}

	void eject_media()
	{
		{
			std::lock_guard lock(g_machine_mutex);
			g_machine.eject_disk();
			g_machine.eject_crt();
			reset_audio_clock();
			g_sid_playing.store(false);
			g_media_generation.fetch_add(1);
		}
		g_cart_inserted = false;
		g_disk_inserted = false;
		g_media.clear();
		g_media_kind = lib64::media_kind::unknown;
		update_title();
	}

	void toggle_pause()
	{
		g_paused.store(!g_paused.load());
		update_title();
		draw_panel(g_frame);
	}

	void close_app()
	{
		if (!g_frame) return;
		g_shutting_down.store(true);
		stop_emulation_worker();
		if (!g_headless) save_settings();
		g_frame->close();
	}

	std::string input_mode_name()
	{
		switch (g_arrow_mode.load())
		{
		case arrow_mode::joystick1: return " [Joystick 1]";
		case arrow_mode::joystick2: return " [Joystick 2]";
		default: return " [Keyboard]";
		}
	}

	void update_title()
	{
		if (!g_frame) return;

		std::string title(kProductName);
		title += " - ";
		title += g_media.empty() ? "no media" : g_media;
		title += input_mode_name();
		if (g_paused.load()) title += " - Paused";
		if (!g_audio_ok.load()) title += " (no audio)";
		g_frame->title(title);
	}

	int splitter_width()
	{
		return std::max(4, core::mul_div(5, g_dpi, 96));
	}

	// The debug panel's characters: the character ROM's eight pixels doubled at 100%, and multiplied again for each
	// whole 100% the display adds, so each stays square and sharp.
	int text_scale()
	{
		return std::max(2, 2 * g_dpi / 96);
	}

	int default_panel_width()
	{
		return kPanelColumns * 8 * text_scale() + 4 * text_scale();
	}

	int panel_width(const int client_width)
	{
		const int max_width = std::max(0, client_width - splitter_width() - kFramebufferW);
		// The splitter can narrow the panel until its lines, shrinking to fit, are at the character ROM's own size,
		// which gives the picture room for a larger whole multiple.
		const int min_width = std::min(kPanelColumns * 8 + 2, max_width);
		return std::clamp(g_panel_w, min_width, max_width);
	}

	int splitter_x(const int client_width)
	{
		if (!g_show_debug.load()) return -1;
		const int x = client_width - panel_width(client_width) - splitter_width();
		return x >= 0 ? x : -1;
	}

	core::color vic_color(const int index)
	{
		const uint32_t rgb = lib64::palette[static_cast<size_t>(index)];
		return core::color(core::rgba((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF));
	}

	uint8_t screen_code(const char c)
	{
		const auto value = static_cast<uint8_t>(c);
		if (value >= 0x60 && value < 0x80) return static_cast<uint8_t>(value - 0x60);
		if (value >= 0x40 && value < 0x60) return static_cast<uint8_t>(value - 0x40);
		if (value >= 0x20 && value < 0x40) return value;
		return 0x20;
	}

	class panel_writer
	{
	public:
		panel_writer(core::surface& target, const int left, const int top, const int right, const int bottom,
		             const int scale, const bool measuring = false) :
			_target(target), _left(left), _top(top), _right(right), _bottom(bottom), _scale(scale), _y(top),
			_measuring(measuring)
		{
		}

		int cell() const { return 8 * _scale; }
		int height() const { return _y - _top; }
		int width() const { return _width; }

		void blank() { _y += cell(); }

		void line(const uint32_t colour, const char* format, ...)
		{
			char text[80];
			va_list args;
			va_start(args, format);
			const int written = std::vsnprintf(text, sizeof(text), format, args);
			va_end(args);

			const int chars = std::clamp(written, 0, static_cast<int>(sizeof(text)) - 1);
			_width = std::max(_width, chars * cell());
			if (_measuring)
			{
				_y += cell();
				return;
			}

			if (_y + cell() > _bottom) return;
			int x = _left;
			for (const char* c = text; *c && x + cell() <= _right; ++c, x += cell())
				glyph(x, _y, screen_code(*c), colour);
			_y += cell();
		}

	private:
		void glyph(const int x, const int y, const uint8_t code, const uint32_t colour) const
		{
			const auto extent = _target.dimensions();
			const uint8_t* const rows = lib64::character_rom().data() + static_cast<size_t>(code) * 8;
			for (int gy = 0; gy < 8; ++gy)
			{
				const uint8_t bits = rows[gy];
				for (int gx = 0; gx < 8; ++gx)
				{
					if (!(bits & (0x80 >> gx))) continue;
					for (int sy = 0; sy < _scale; ++sy)
					{
						const int py = y + gy * _scale + sy;
						if (py < 0 || py >= extent.cy) continue;
						auto* const row = reinterpret_cast<uint32_t*>(_target.pixels_line(py));
						for (int sx = 0; sx < _scale; ++sx)
						{
							const int px = x + gx * _scale + sx;
							if (px >= 0 && px < extent.cx) row[px] = colour;
						}
					}
				}
			}
		}

		core::surface& _target;
		int _left;
		int _top;
		int _right;
		int _bottom;
		int _scale;
		int _y;
		bool _measuring;
		int _width = 0;
	};

	void emit_debug_lines(panel_writer& writer, const lib64::debug_snapshot& state, const int fps)
	{
		const uint32_t head = lib64::palette[1];
		const uint32_t text = lib64::palette[14];
		const uint32_t mark = lib64::palette[7];

		char flags[9];
		static constexpr char flag_names[] = "NV-BDIZC";
		for (int i = 0; i < 8; ++i) flags[i] = (state.status & (0x80 >> i)) ? flag_names[i] : '.';
		flags[8] = 0;

		writer.line(head, "CPU");
		writer.line(text, "PC %04X A %02X X %02X Y %02X SP %02X", state.pc, state.a, state.x, state.y, state.sp);
		writer.line(text, "P %02X %s  IRQ %c NMI %c", state.status, flags, state.irq_pending ? '*' : '.',
		            state.nmi_pending ? '*' : '.');
		writer.line(text, "$01 %02X %s %s %s %s%s", state.port, state.basic_on ? "BAS" : "---",
		            state.kernal_on ? "KER" : "---", state.io_on ? "I/O" : "---", state.char_on ? "CHR" : "---",
		            state.cart_inserted ? " CRT" : "");

		writer.blank();
		writer.line(head, "DISASSEMBLY");
		for (int i = 0; i < state.disassembly_count; ++i)
		{
			const lib64::disassembly_line& line = state.disassembly[i];
			char raw[10];
			switch (line.length)
			{
			case 1: std::snprintf(raw, sizeof(raw), "%02X      ", line.bytes[0]); break;
			case 2: std::snprintf(raw, sizeof(raw), "%02X %02X   ", line.bytes[0], line.bytes[1]); break;
			default:
				std::snprintf(raw, sizeof(raw), "%02X %02X %02X", line.bytes[0], line.bytes[1], line.bytes[2]);
				break;
			}
			writer.line(i == state.current ? mark : text, "%c%04X %s %s", i == state.current ? '>' : ' ', line.address,
			            raw, line.text);
		}

		writer.blank();
		writer.line(head, "VIC-II");
		writer.line(text, "MODE %-9s RASTER %03u/%03u", state.mode, state.raster, state.raster_compare);
		writer.line(text, "D011 %02X D016 %02X D018 %02X", state.ctrl1, state.ctrl2, state.mem_ptr);
		writer.line(text, "SCR %04X CHR %04X BMP %04X", state.screen_base, state.char_base, state.bitmap_base);
		writer.line(text, "BANK %04X BORDER %X BG %X", state.vic_bank, state.border, state.background);
		writer.line(text, "SPR %02X HIT %02X/%02X IRQ %02X/%02X", state.sprite_enable, state.sprite_sprite_hit,
		            state.sprite_bg_hit, state.vic_irq_status, state.vic_irq_enable);

		writer.blank();
		writer.line(head, "CIA");
		for (int c = 0; c < 2; ++c)
			writer.line(text, "%d A %04X%c B %04X%c ICR %02X/%02X", c + 1, state.timer[c * 2],
			            state.timer_running[c * 2] ? '>' : '.', state.timer[c * 2 + 1],
			            state.timer_running[c * 2 + 1] ? '>' : '.', state.cia_icr[c], state.cia_mask[c]);

		writer.blank();
		writer.line(head, "SID");
		for (int v = 0; v < 3; ++v)
		{
			const uint8_t* const regs = state.sid + v * 7;
			writer.line(text, "%d F%04X W%02X AD%02X SR%02X E%02X", v + 1,
			            static_cast<unsigned>(regs[0] | (regs[1] << 8)), regs[4], regs[5], regs[6], state.sid_env[v]);
		}
		writer.line(text, "VOL %X FILT %02X CUTOFF %04X", state.sid[0x18] & 0x0F, state.sid[0x17],
		            static_cast<unsigned>((state.sid[0x15] & 0x07) | (state.sid[0x16] << 3)));

		writer.blank();
		writer.line(head, "HOST");
		if (fps < 0) writer.line(text, "EMULATION PAUSED");
		else writer.line(fps < 48 ? mark : text, "EMULATION %d FPS (%d%%)", fps, fps * 2);
	}

	int emulated_fps()
	{
		static auto last_time = std::chrono::steady_clock::now();
		static int64_t last_frames = 0;
		static int value = 50;
		static bool was_paused = false;
		const auto now = std::chrono::steady_clock::now();

		if (g_paused.load())
		{
			was_paused = true;
			return -1;
		}
		if (was_paused)
		{
			was_paused = false;
			last_frames = g_emu_frames.load();
			last_time = now;
		}

		const auto elapsed = std::chrono::duration<double>(now - last_time).count();
		if (elapsed >= 0.5)
		{
			const int64_t frames = g_emu_frames.load();
			value = static_cast<int>((frames - last_frames) / elapsed + 0.5);
			last_frames = frames;
			last_time = now;
		}
		return value;
	}

	// Draws the panel's lines centred in it, at the largest scale up to text_scale at which all of them fit, so a small
	// window shows them smaller rather than cut off. Answers that scale.
	int draw_debug_panel(core::surface& target, const lib64::debug_snapshot& state)
	{
		const auto extent = target.dimensions();
		const int fps = emulated_fps();
		panel_writer measure(target, 0, 0, extent.cx, extent.cy, 1, true);
		emit_debug_lines(measure, state, fps);

		// Fitted to the widest line the panel can show, not this frame's widest, so the scale holds as the lines change.
		const int width = std::max(measure.width(), kPanelColumns * 8);
		int scale = text_scale();
		while (scale > 1 && ((width + 2) * scale > extent.cx || (measure.height() + 2) * scale > extent.cy)) --scale;

		const int x = std::max(scale, (extent.cx - measure.width() * scale) / 2);
		const int y = std::max(scale, (extent.cy - measure.height() * scale) / 2);
		panel_writer draw(target, x, y, extent.cx, extent.cy, scale);
		emit_debug_lines(draw, state, fps);
		return scale;
	}

	// The debug panel is a picture of its own, the panel's size, drawn again with each frame and each layout.
	void draw_panel(const ui::frame_ptr& frame)
	{
		if (!g_panel || !g_panel->is_visible()) return;
		const auto extent = g_panel->bounds.extent();
		if (extent.cx <= 0 || extent.cy <= 0) return;
		if (!g_panel_picture || g_panel_picture->dimensions() != extent)
		{
			g_panel_picture = std::make_shared<core::surface>();
			g_panel_picture->alloc(extent, core::pixel_format::bgrx8);
		}

		for (int y = 0; y < extent.cy; ++y)
			std::fill_n(reinterpret_cast<uint32_t*>(g_panel_picture->pixels_line(y)), extent.cx, lib64::palette[6]);
		draw_debug_panel(*g_panel_picture, g_frames[g_frame_read].debug);
		g_panel->present(g_panel_picture, frame);
	}

	// The newest frame the worker published is presented as the screen's picture, which the element copies into a
	// surface of its own: its texture is updated in place and only the picture is presented again, as is the debug
	// panel beside it.
	void present_frame()
	{
		if (!g_frame || !g_screen) return;
		{
			std::lock_guard lock(g_frame_mutex);
			if (!g_frame_fresh) return;
			std::swap(g_frame_ready, g_frame_read);
			g_frame_fresh = false;
		}

		g_screen->present(core::packed_view(g_frames[g_frame_read].pixels.data(), kFramebufferW, kFramebufferH),
		                  g_frame);
		draw_panel(g_frame);
	}

	void sleep_ms(const int milliseconds)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
	}

	void request_ui_tick()
	{
		if (g_ui_tick_pending.exchange(true)) return;
		platform::run_ui([]
		{
			g_ui_tick_pending.store(false);
			if (g_shutting_down.load()) return;

			if (g_sid_stopped_pending.exchange(false) && g_sid_stopped_generation.load() == g_media_generation.load())
			{
				g_media.clear();
				g_media_kind = lib64::media_kind::unknown;
				update_title();
			}
			if (g_audio_failure_pending.exchange(false)) update_title();
			present_frame();
		});
	}

	// With the machine held: the stream refused a block it had room for, so the frames keep the wall clock's time
	// from now, silent.
	void audio_fallback_after_rejection()
	{
		if (!g_audio_ok.exchange(false)) return;
		g_audio_pacer.stop();
		g_step_pacer.pace_by(nullptr);
		g_audio_failure_pending.store(true);
		std::fprintf(stderr, "lib64: audio stream rejected a PCM block; falling back to wall-clock pacing\n");
	}

	// Runs one PAL frame and hands it to the UI thread: false, running none, once the thread is stopping.
	bool emulate_frame(const platform::worker_thread& self)
	{
		frame_snapshot& target = g_frames[g_frame_write];
		audio_pacer::submit_result audio_result = audio_pacer::submit_result::no_stream;
		bool sid_stopped = false;
		{
			std::lock_guard lock(g_machine_mutex);
			if (self.stopping()) return false;

			const bool audio = g_audio_ok.load();
			apply_joystick();
			// To the end of the frame, so the picture is a whole one after the boot's odd-length run too.
			g_machine.exec_frame();
			if (audio)
			{
				audio_result = g_audio_pacer.submit(g_machine);
				if (audio_result == audio_pacer::submit_result::not_ready ||
				    audio_result == audio_pacer::submit_result::no_stream)
				{
					// The pre-flight check and write are intentionally separate
					// public operations. If capacity changed between them,
					// consume this frame's SID span before switching clocks.
					(void)g_machine.generate_audio(g_audio_scratch);
				}
			}
			else
			{
				(void)g_machine.generate_audio(g_audio_scratch);
				audio_result = audio_pacer::submit_result::submitted;
			}

			if (audio && audio_result != audio_pacer::submit_result::submitted) audio_fallback_after_rejection();

			std::memcpy(target.pixels.data(), g_machine.framebuffer().data(), target.pixels.size() * sizeof(uint32_t));
			if (g_show_debug.load()) target.debug = g_machine.capture_debug();
			if (g_sid_playing.load() && !g_machine.sid_player_active())
			{
				g_sid_playing.store(false);
				g_sid_stopped_generation.store(g_media_generation.load());
				sid_stopped = true;
			}
		}

		{
			std::lock_guard lock(g_frame_mutex);
			std::swap(g_frame_write, g_frame_ready);
			g_frame_fresh = true;
		}
		g_emu_frames.fetch_add(1);
		if (sid_stopped) g_sid_stopped_pending.store(true);
		request_ui_tick();
		return true;
	}

	// The emulation thread runs a frame whenever the step pacer says one is due: while audio plays, whenever the
	// stream has room for the frame's sound, so the sound card's clock keeps the C64's time; otherwise 50 a second by
	// the wall clock. -test's frames run one after another, each leaving the UI thread a moment at the machine. Paused,
	// it waits, and the time it stood still is not caught up after.
	void emulation_loop(platform::worker_thread& self)
	{
		auto previous = core::now();
		auto paused = false;

		while (!self.stopping())
		{
			const auto now = core::now();
			const auto elapsed = now - std::exchange(previous, now);

			if (g_paused.load())
			{
				paused = true;
				self.wait(std::chrono::milliseconds(10));
				continue;
			}

			auto due = 1;
			auto until_due = std::chrono::milliseconds(1);
			if (!g_headless)
			{
				std::lock_guard lock(g_machine_mutex);
				if (std::exchange(paused, false)) g_step_pacer.restart();
				due = g_step_pacer.due(elapsed);
				until_due = g_step_pacer.wait();
			}

			for (auto i = 0; i < due; ++i)
				if (!emulate_frame(self)) return;

			if (due == 0 || g_headless) self.wait(until_due);
		}
	}

	bool start_emulation_worker()
	{
		if (g_emulation_thread) return true;

		g_emulation_thread = platform::start_thread("lib64-emulator", emulation_loop);
		if (!g_emulation_thread)
		{
			std::fprintf(stderr, "lib64: could not start the emulation worker\n");
			return false;
		}
		return true;
	}

	// Asks the emulation thread to end, and waits until it has.
	void stop_emulation_worker()
	{
		if (!g_emulation_thread) return;
		g_emulation_thread->stop();
		g_emulation_thread.reset();
	}

	// What the shell shows below the menu bar: the C64's picture, and to its right, when the debug panel is shown,
	// the splitter and the panel. It keeps an element's porch, a thin black frame around them.
	class screen_layout final : public ui::elements
	{
		bool _laid_out = false;

	public:
		screen_layout()
		{
			add(g_screen);
			add(g_splitter);
			add(g_panel);
		}

		void layout(render::measure_context& mc, const core::recti bounds_in) override
		{
			bounds = bounds_in;
			const auto old_dpi = g_dpi;
			g_dpi = std::max(96, static_cast<int>(mc.scale_factor * 96.0 + 0.5));
			if (!_laid_out)
			{
				g_panel_w = g_settings.panel_w96 > 0 ? core::mul_div(static_cast<int>(g_settings.panel_w96), g_dpi, 96)
				                                     : default_panel_width();
				_laid_out = true;
			}
			else if (old_dpi != g_dpi)
			{
				g_panel_w = core::mul_div(g_panel_w, g_dpi, std::max(1, old_dpi));
			}

			g_client = bounds.extent();
			const int splitter = splitter_x(g_client.cx);
			const bool debug = splitter >= 0;
			g_splitter->is_visible(debug);
			g_panel->is_visible(debug);
			if (!debug)
			{
				g_screen->layout(mc, bounds);
				return;
			}

			const int splitter_left = bounds.left + splitter;
			const int panel_left = splitter_left + splitter_width();
			g_screen->layout(mc, {bounds.left, bounds.top, splitter_left, bounds.bottom});
			g_splitter->layout(mc, {splitter_left, bounds.top, panel_left, bounds.bottom});
			g_panel->layout(mc, {panel_left, bounds.top, bounds.right, bounds.bottom});
			// The paint that follows a layout shows the panel at its new size.
			draw_panel(nullptr);
		}
	};

	void release_held_key(const char32_t key)
	{
		for (size_t i = 0; i < g_held_keys.size(); ++i)
		{
			if (g_held_keys[i].key != key) continue;
			const auto held = g_held_keys[i];
			g_held_keys.erase(g_held_keys.begin() + static_cast<ptrdiff_t>(i));
			send_key(held.c64, false);
			return;
		}
	}

	void release_joystick_key(const char32_t key)
	{
		uint8_t bit = 0;
		if (key == platform::keys::UP) bit = lib64::joystick_up;
		else if (key == platform::keys::DOWN) bit = lib64::joystick_down;
		else if (key == platform::keys::LEFT) bit = lib64::joystick_left;
		else if (key == platform::keys::RIGHT) bit = lib64::joystick_right;
		else if (key == platform::keys::SPACE) bit = lib64::joystick_fire;
		if (bit) g_joystick.fetch_and(static_cast<uint8_t>(~bit));
	}

	// The id names the command to an agent's command_run, whatever its text says: its menu's path, file_open. A row
	// given a checked state is checkable, checked or not.
	ui::command_ptr make_command(const std::string_view id, const std::string_view text,
	                             std::function<void()> invoke = {}, const std::optional<bool> checked = {},
	                             const bool enabled = true, const char32_t key = 0, const uint32_t key_state = 0)
	{
		auto result = std::make_shared<ui::command>();
		result->id = id;
		result->text = text;
		result->invoke = std::move(invoke);
		result->checked = checked.value_or(false);
		result->checkable = checked.has_value();
		result->enable = enabled;
		if (key != 0) result->accelerators.push_back({key, key_state});
		return result;
	}

	void show_keyboard_help()
	{
		platform::message_box(nullptr,
		                      "Emulated C64 keys\n\n"
		                      "Keys are mapped by position, so Shift types the C64's own shifted symbols.\n\n"
		                      "Esc: RUN/STOP\n"
		                      "Page Up: RESTORE (with Esc held: RUN/STOP+RESTORE)\n"
		                      "Tab: the Commodore key\n"
		                      "Ctrl: CTRL\n"
		                      "` (backtick): left arrow\n"
		                      "Home: CLR/HOME\n"
		                      "Backspace or Delete: INST/DEL\n"
		                      "' (quote): colon\n"
		                      "[ and ]: @ and *\n"
		                      "\\ (backslash): up arrow\n"
		                      "Page Down: equals sign\n"
		                      "End: pound sign\n"
		                      "F1 to F8: the C64's function keys\n"
		                      "Arrow keys: the cursor keys, or a joystick (Input menu)\n"
		                      "Space: space, and fire with a joystick\n\n"
		                      "Shortcuts\n\n"
		                      "Ctrl+O: open a file\n"
		                      "Ctrl+E: eject media\n"
		                      "Ctrl+R: reset, leaving media in\n"
		                      "F9: pause or resume\n"
		                      "F11: show or hide the debug panel\n"
		                      "F12: about lib64",
		                      kProductName, {platform::message_box_buttons::ok, platform::message_box_icon::info});
	}

	void show_about()
	{
		platform::message_box(nullptr,
		                      "lib64\n\nA Commodore 64 emulator.\n\n"
		                      "Open or drop a .PRG, .P00, .T64, .CRT, .SID, .D64, .D71 or .D81 file, "
		                      "or pass one on the command line.\n"
		                      "A .SID tune opens in a player screen: 1-9 select a sub-tune "
		                      "and X stops playback.\n"
		                      "Use the Input menu to point the arrow keys at the C64 cursor "
		                      "keys or at joystick port 1 or 2.",
		                      kProductName, {platform::message_box_buttons::ok, platform::message_box_icon::info});
	}

	// Files first, then what the machine does, its input and view, and help last.
	std::vector<ui::command_ptr> build_menu()
	{
		const auto ctrl = platform::keyboard_accelerator_t::control;
		auto file = std::make_shared<ui::command>();
		file->text = "&File";
		file->menu = [ctrl]
		{
			std::vector<ui::command_ptr> result;
			result.emplace_back(make_command("file_open", "&Open...", open_dialog, {}, true, U'O', ctrl));
			result.emplace_back(make_command("file_eject_media", "&Eject Media", eject_media, {},
			                                 g_cart_inserted || g_disk_inserted, U'E', ctrl));
			result.emplace_back(nullptr);
			result.emplace_back(make_command("file_exit", "E&xit", close_app));
			return result;
		};

		// A reset leaves a disk and a cartridge in, as the C64's power switch does.
		auto machine_menu = std::make_shared<ui::command>();
		machine_menu->text = "&Machine";
		machine_menu->menu = [ctrl]
		{
			return std::vector<ui::command_ptr>{
				make_command("machine_reset", "&Reset", reset_machine, {}, true, U'R', ctrl),
				make_command("machine_pause", "&Pause", toggle_pause, g_paused.load(), true, platform::keys::F9),
			};
		};

		auto input = std::make_shared<ui::command>();
		input->text = "&Input";
		input->menu = []
		{
			return std::vector<ui::command_ptr>{
				make_command("input_cursor_keys", "&Cursor Keys", [] { set_arrow_mode(arrow_mode::cursor); },
			                 g_arrow_mode.load() == arrow_mode::cursor),
				make_command("input_joystick_1", "Joystick &1", [] { set_arrow_mode(arrow_mode::joystick1); },
			                 g_arrow_mode.load() == arrow_mode::joystick1),
				make_command("input_joystick_2", "Joystick &2", [] { set_arrow_mode(arrow_mode::joystick2); },
			                 g_arrow_mode.load() == arrow_mode::joystick2),
			};
		};

		auto view = std::make_shared<ui::command>();
		view->text = "&View";
		view->menu = []
		{
			return std::vector<ui::command_ptr>{make_command("view_debug_panel", "&Debug Panel", []
			{
				g_show_debug.store(!g_show_debug.load());
				if (g_frame)
				{
					g_frame->layout();
					g_frame->invalidate();
				}
			}, g_show_debug.load(), true, platform::keys::F11)};
		};

		auto help = std::make_shared<ui::command>();
		help->text = "&Help";
		help->menu = []
		{
			return std::vector<ui::command_ptr>{
				make_command("help_keyboard", "&Keyboard...", show_keyboard_help),
				make_command("help_about", "&About...", show_about, {}, true, platform::keys::F12),
			};
		};

		return {std::move(file), std::move(machine_menu), std::move(input), std::move(view), std::move(help)};
	}

	// What an agent's session adds to the generic tools: opening media, which no file picker does in a session, and
	// typing characters at the screen editor. ui_input's keys reach the C64 by position, as the host's keyboard does,
	// so its press steps type the C64's own symbols on a US keyboard's keys - '(' for '*', '[' for '"' - and a line of
	// BASIC needs the characters themselves.
	void add_agent_tools(ui::agent_host& host)
	{
		core::mcp::tool open;
		open.name = "c64_open";
		open.title = "Open C64 media";
		open.description =
			"Starts a .prg, .p00, .t64, .crt, .sid, .d64, .d71 or .d81 file as File > Open and a drop "
			"do: a program, or a disk's or a tape's first program, loads and runs, a cartridge starts and "
			"a tune plays.";
		open.input_schema =
			R"({"type":"object","properties":{"path":{"type":"string","description":"The full path of the file"}},"required":["path"],"additionalProperties":false})";
		open.handler = [](const core::mcp::call_ptr& call)
		{
			const auto path = call->text("path");
			const auto why = load_file(core::file_path(path));
			call->finish(why.empty() ? core::mcp::tool_result::text("Started " + path)
			                         : core::mcp::tool_result::error(why));
		};
		host.add(std::move(open), ui::agent_tier::read, true);

		core::mcp::tool type;
		type.name = "c64_type";
		type.title = "Type at the C64's screen editor";
		type.description = "Types text into the KERNAL's keyboard buffer as the screen editor asks for keys - at "
						   "BASIC's READY. or an INPUT - with a line break as RETURN and lower case typed as the C64's "
						   "upper case. Answers once the screen editor has taken it, or after five seconds of the "
						   "machine's time has dropped what it did not ask for. ui_input's key and press steps reach "
						   "the C64's keys by position, as a host keyboard does, so a program that reads the "
						   "keyboard itself - a game - takes those instead.";
		type.input_schema =
			R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"],"additionalProperties":false})";
		type.handler = [&host](const core::mcp::call_ptr& call)
		{
			// \r\n, \r and \n each end a line, which PETSCII ends with $0D.
			std::string lines;
			const auto text = call->text("text");
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
				lines += text[i] == '\n' ? '\r' : text[i];
			}

			const auto petscii = lib64::to_petscii(lines);
			{
				std::lock_guard lock(g_machine_mutex);
				g_machine.type_text(petscii);
			}

			const auto taken = []
			{
				std::lock_guard lock(g_machine_mutex);
				return !g_machine.autostarting();
			};
			const auto answer = [count = petscii.size()](const bool typed)
			{
				return typed ? core::mcp::tool_result::text("Done: " + std::to_string(count) +
				                                            " characters, as many as the screen editor asked for.")
				             : core::mcp::tool_result::error(
								   "The C64 has not taken the text: it is paused, and Machine > Pause carries on.");
			};
			host.answer_when(call, "c64_type", taken, 0.0, 10.0, false, answer);
		};
		host.add(std::move(type), ui::agent_tier::read, true);
	}

	const char* media_kind_name(const lib64::media_kind kind)
	{
		switch (kind)
		{
		case lib64::media_kind::disk: return "disk";
		case lib64::media_kind::tape: return "tape";
		case lib64::media_kind::cartridge: return "cartridge";
		case lib64::media_kind::program: return "program";
		case lib64::media_kind::sid: return "tune";
		default: return "";
		}
	}

	// A screen code as text in the character set the VIC shows - upper case and graphics, or lower and upper case -
	// as lib64's listings write one: letters, digits and punctuation, and graphics as blanks. Reverse video reads as
	// what it reverses.
	char screen_text(const uint8_t code, const bool lower_case)
	{
		const auto c = static_cast<uint8_t>(code & 0x7F);
		if (c == 0x00) return '@';
		if (c <= 0x1A) return static_cast<char>((lower_case ? 'a' : 'A') + c - 1);
		if (c >= 0x20 && c < 0x40) return static_cast<char>(c);
		if (lower_case && c >= 0x41 && c <= 0x5A) return static_cast<char>('A' + c - 0x41);
		return ' ';
	}

	// The C64's text screen, a line for each row with what ends them blank left off; empty while the VIC shows a
	// bitmap.
	std::string screen_lines()
	{
		std::lock_guard lock(g_machine_mutex);
		const auto state = g_machine.capture_debug();
		const std::string_view mode = state.mode;
		if (mode != "TEXT" && mode != "MC TEXT" && mode != "ECM TEXT") return {};

		// Extended colour takes a character's top two bits for its background.
		const uint8_t mask = mode == "ECM TEXT" ? 0x3F : 0xFF;
		const bool lower_case = (state.mem_ptr & 0x02) != 0;
		std::string text;
		for (int row = 0; row < 25; ++row)
		{
			std::string line;
			for (int column = 0; column < 40; ++column)
			{
				const auto address = static_cast<uint16_t>(state.screen_base + row * 40 + column);
				line += screen_text(static_cast<uint8_t>(g_machine.peek(address) & mask), lower_case);
			}
			while (!line.empty() && line.back() == ' ') line.pop_back();
			text += line + '\n';
		}
		while (!text.empty() && text.back() == '\n') text.pop_back();
		return text;
	}

	class lib64_app final : public ui::shell
	{
		bool is_splitter(const core::pointi loc) const
		{
			return g_splitter && g_splitter->is_visible() && g_splitter->bounds.contains(loc);
		}

		bool dispatch_c64_key(const char32_t key, const platform::key_state keys)
		{
			if (key == platform::keys::PRIOR)
			{
				if (!keys.repeat && !g_restore_sent.exchange(true))
				{
					std::lock_guard lock(g_machine_mutex);
					g_machine.press_restore();
				}
				return true;
			}

			if (g_arrow_mode.load() != arrow_mode::cursor)
			{
				uint8_t bit = 0;
				if (key == platform::keys::UP) bit = lib64::joystick_up;
				else if (key == platform::keys::DOWN) bit = lib64::joystick_down;
				else if (key == platform::keys::LEFT) bit = lib64::joystick_left;
				else if (key == platform::keys::RIGHT) bit = lib64::joystick_right;
				else if (key == platform::keys::SPACE) bit = lib64::joystick_fire;

				if (bit)
				{
					g_joystick.fetch_or(bit);
					if (!g_paused.load()) g_joystick_taps.fetch_or(bit);
					if (key != platform::keys::SPACE) return true;
				}
			}

			const auto c64 = c64_key(key);
			if (!c64) return false;
			for (const auto& held : g_held_keys)
				if (held.key == key) return true;

			g_held_keys.push_back({key, *c64});
			send_key(*c64, true);
			return true;
		}

	public:
		lib64_app() : shell(make_options()) {}

		static ui::shell_options make_options()
		{
			ui::shell_options options;
			options.title = std::string(kProductName);
			options.colors = render::color_style{core::rgba(0, 0, 0), core::rgba(255, 255, 255),
			                                     core::rgba(64, 64, 64)};
			options.accepts_drops = true;
			// A tune plays on, and a game runs on, behind a minimized window.
			options.run_minimized = true;
			return options;
		}

		bool parse_command_line(const std::string_view command_line) override
		{
			g_headless = false;
			g_start_path.clear();
			ui::agent_command_line agent_switches;
			for (const auto part : core::split(core::trim(command_line), true, core::is_white_space))
			{
				if (part.empty() || agent_switches.read(part)) continue;
				if (core::icmp(part, "-test") == 0 || core::icmp(part, "/test") == 0)
				{
					g_headless = true;
				}
				else if (g_start_path.is_empty() && part[0] != '-')
				{
					g_start_path = core::file_path(part);
				}
			}
			// -test is an offscreen UI run, not platform's console-only mode.
			auto& options = initial_options();
			options.offscreen = g_headless;
			options.gpu = !g_headless;
			// -mcp serves the window to an agent, out of sight unless -mcp-ui:visible asks for it, and -tool: calls one
			// of its tools.
			const auto console = serve_agent(command_line);
			g_unseen = options.offscreen;
			// Before run reads the settings, which then come from the app's folder.
			configure_settings();
			if (agent()) add_agent_tools(*agent());
			return console;
		}

		bool load_settings(const platform::setting_file_ptr& store) override
		{
			load_ui_settings(store);
			g_show_debug.store(g_headless || g_settings.show_debug);

			// The shell scales these from 100%. The least client holds the picture at its own pixels at any scale,
			// and the panel is measured in pixels, so both are given back at 100%.
			g_dpi = std::max(96, platform::primary_screen_dpi());
			const auto unscaled = [](const int pixels)
			{
				return (pixels * 96 + g_dpi - 1) / g_dpi;
			};
			const int panel = g_show_debug.load() ? unscaled(default_panel_width() + splitter_width()) : 0;
			auto& options = initial_options();
			options.client_size = {kFramebufferW * 2 + panel + 96, kFramebufferH * 2 + 80 + kMenuReserve};
			options.minimum_client = {unscaled(kFramebufferW + splitter_width()),
			                          unscaled(kFramebufferH) + kMenuReserve};
			return true;
		}

		std::vector<ui::command_ptr> make_menus() override { return build_menu(); }

		// Exit would end the session, so it is the watching user's alone.
		std::vector<ui::agent_command> agent_commands() override
		{
			auto commands = shell::agent_commands();
			for (auto& c : commands)
			{
				if (c.name != "file_exit") continue;
				c.need = ui::agent_tier::refused;
				c.why = "ends the session: close the session's input instead";
				c.user_may_run = true;
			}
			return commands;
		}

		// What ui_state and the tools that act say the window shows: what the title says, what is in the drive and
		// the port, a tune's sub-tune, and in a text mode the screen's text, which ui_state reads out too.
		std::string agent_view(core::json::writer& json, const size_t listed) override
		{
			const auto mode = g_arrow_mode.load();
			const char* arrows = mode == arrow_mode::cursor      ? "cursor keys"
			                     : mode == arrow_mode::joystick1 ? "joystick 1"
			                                                     : "joystick 2";
			json.text("media", g_media).text("kind", media_kind_name(g_media_kind));
			json.boolean("disk", g_disk_inserted).boolean("cartridge", g_cart_inserted).text("arrow_keys", arrows);
			json.boolean("paused", g_paused.load()).boolean("debug_panel", g_show_debug.load());
			json.boolean("audio", g_audio_ok.load());

			std::string text = g_media.empty() ? "No media" : g_media + " (" + media_kind_name(g_media_kind) + ")";
			if (g_sid_playing.load())
			{
				int song = 0, songs = 0;
				{
					std::lock_guard lock(g_machine_mutex);
					song = g_machine.sid_song();
					songs = g_machine.sid_song_count();
				}
				json.integer("song", song).integer("songs", songs);
				text += ", sub-tune " + std::to_string(song) + " of " + std::to_string(songs);
			}
			text += std::string(", arrow keys as ") + arrows;
			if (g_paused.load()) text += ", paused";

			if (const auto screen = screen_lines(); !screen.empty())
			{
				json.text("screen", screen);
				if (listed > 0) text += ". The screen:\n" + screen;
			}
			return text;
		}

		ui::element_ptr make_content() override
		{
			g_screen = std::make_shared<ui::surface_element>(ui::surface_element::style{.whole_multiples = true});
			g_splitter = std::make_shared<ui::canvas_element>([](render::draw_context& dc, const core::recti bounds)
			{ dc.draw_rect(bounds, vic_color(11)); });
			g_panel = std::make_shared<ui::surface_element>(ui::surface_element::style{.background = vic_color(6)});
			return std::make_shared<screen_layout>();
		}

		bool start(std::string_view) override
		{
			g_frame = window();

			g_machine.set_render_enabled(true);
			g_machine.exec(3'000'000);
			g_machine.set_audio_enabled(true);
			g_running.store(true);
			g_shutting_down.store(false);
			if (!g_start_path.is_empty())
			{
				const auto path = g_start_path;
				g_start_path.clear();
				report(load_file(path));
			}
			return true;
		}

		// The emulator runs on a thread of its own, so it plays on while a menu, a dialog or a window being dragged
		// holds the UI thread; the loop here only waits for events and for the frames the thread hands over.
		bool owns_loop() const override { return true; }

		int main_loop() override;

		bool key(const char32_t key, const platform::key_state keys) override
		{
			// Alt combinations belong to the native window/menu handling, not the C64 matrix.
			if (keys.alt) return false;
			return dispatch_c64_key(key, keys);
		}

		bool key_up(const char32_t key, const platform::key_state keys) override
		{
			const auto taken = shell::key_up(key, keys);
			if (key == platform::keys::PRIOR) g_restore_sent.store(false);
			release_joystick_key(key);
			release_held_key(key);
			return taken;
		}

		void idle() override
		{
			// An open menu takes the keyboard, and with it the releases: the C64 lets go of its keys then, as it
			// does when the window loses the keyboard.
			if (ui::is_menu_active() && (!g_held_keys.empty() || g_joystick.load() != 0 || g_restore_sent.load()))
				release_all_keys();
		}

		void system_event(const platform::os_event_type event) override
		{
			switch (event)
			{
			case platform::os_event_type::session_ending: save_settings(); break;
			case platform::os_event_type::graphics_device_lost: shell::system_event(event); break;
			case platform::os_event_type::system_suspending: stop_audio(); break;
			case platform::os_event_type::system_resumed:
				if (!g_headless) start_audio();
				break;
			default: break;
			}
		}

		bool can_exit() override
		{
			// The close box and taskbar close arrive here without going through a menu command.
			if (!g_headless) save_settings();
			return shell::can_exit();
		}

		void stop() override
		{
			g_shutting_down.store(true);
			stop_emulation_worker();
			stop_audio();
		}

		void final_exit() override
		{
			shell::final_exit();
			g_screen.reset();
			g_panel.reset();
			g_splitter.reset();
			g_panel_picture.reset();
			g_frame.reset();
		}

		void on_window_destroy() override
		{
			shell::on_window_destroy();
			g_shutting_down.store(true);
			stop_emulation_worker();
			stop_audio();
			g_running.store(false);
		}

		void focus_changed(const bool has_focus, const ui::control_ptr& child) override
		{
			shell::focus_changed(has_focus, child);
			if (!has_focus)
			{
				g_dragging = false;
				release_all_keys();
			}
		}

		// Below the menu bar the pointer acts on the splitter alone, so the app answers it here rather than through the
		// element tree's hit testing.
		void on_pointer_move(const platform::pointer_event& e) override
		{
			if (g_dragging && !e.captured) g_dragging = false;
			if (g_dragging)
			{
				g_panel_w = content_bounds().right - e.loc.x - splitter_width();
				g_panel_w = panel_width(g_client.cx);
				if (g_frame)
				{
					g_frame->layout();
					g_frame->invalidate();
				}
			}
			if (g_frame)
				g_frame->set_cursor(is_splitter(e.loc) || g_dragging ? platform::cursor::left_right
				                                                     : platform::cursor::normal);
		}

		void on_pointer_down(const platform::pointer_event& e) override
		{
			if (e.button != platform::pointer_button::left) return;
			if (is_splitter(e.loc))
			{
				g_dragging = true;
				if (g_frame) g_frame->set_cursor(platform::cursor::left_right);
			}
		}

		void on_pointer_up(const platform::pointer_event& e) override
		{
			if (e.button != platform::pointer_button::left) return;
			g_dragging = false;
			if (g_frame)
				g_frame->set_cursor(is_splitter(e.loc) ? platform::cursor::left_right : platform::cursor::normal);
		}

		void on_pointer_leave(const platform::pointer_event& /*e*/) override
		{
			g_dragging = false;
			if (g_frame) g_frame->set_cursor(platform::cursor::normal);
		}

		platform::drop_effect drag_over(const platform::clipboard_data& data, const platform::key_state,
		                                const core::pointi) override
		{
			return data.has_drop_files() ? platform::drop_effect::copy : platform::drop_effect::none;
		}

		platform::drop_effect drag_drop(platform::clipboard_data& data, const platform::key_state,
		                                const core::pointi) override
		{
			if (!data.has_drop_files()) return platform::drop_effect::none;
			const auto paths = data.drop_paths();
			if (!paths.empty()) report(load_file(paths.front()));
			return platform::drop_effect::copy;
		}

		int run_headless();
	};

	class fake_audio_stream final : public platform::audio_stream
	{
		int _capacity;
		int _queued = 0;
		bool _reject_next = false;
		size_t _last_block_size = 0;

	public:
		explicit fake_audio_stream(const int capacity) : _capacity(capacity) {}

		int queued_blocks() const override { return _queued; }
		bool can_write() const override { return _queued < _capacity; }
		void wait_for_buffer(const core::thread_event&, std::chrono::milliseconds) override {}

		bool write(const std::span<const int16_t> samples) override
		{
			if (!can_write() || samples.empty()) return false;
			if (_reject_next)
			{
				_reject_next = false;
				return false;
			}
			++_queued;
			_last_block_size = samples.size();
			return true;
		}

		void set_volume(float) override {}

		void stop() override
		{
			_queued = 0;
			_last_block_size = 0;
		}

		void drain_one()
		{
			if (_queued > 0) --_queued;
		}

		void reject_next_write() { _reject_next = true; }
		size_t last_block_size() const { return _last_block_size; }
	};

	bool check_screen_key(const int row, const int col, const bool pressed)
	{
		std::lock_guard lock(g_machine_mutex);
		return g_machine.key_held(row, col) == pressed;
	}

	bool wait_for_frame(const int64_t target)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (g_running.load() && g_emu_frames.load() < target && std::chrono::steady_clock::now() < deadline)
		{
			if (!platform::pump_events()) return false;
			platform::pump_ui_tasks();
			sleep_ms(1);
		}
		return g_emu_frames.load() >= target;
	}

	// A frame already running when the input changed read the old input, so a check waits for the
	// end of one that started after the change.
	bool wait_for_next_frame()
	{
		return wait_for_frame(g_emu_frames.load() + 2);
	}

	int lib64_app::run_headless()
	{
		platform::attach_console();
		int failures = 0;
		int checks = 0;
		const auto check = [&](const bool ok, const std::string_view what)
		{
			++checks;
			platform::write_stdout(std::string(ok ? "PASS " : "FAIL ") + std::string(what) + "\n");
			if (!ok) ++failures;
		};

		check(start_emulation_worker(), "offscreen emulation worker starts");
		const int64_t initial_frames = g_emu_frames.load();
		check(wait_for_frame(initial_frames + 120), "background worker publishes PAL frames");
		for (int i = 0; i < 4 && g_running.load(); ++i)
		{
			if (!platform::pump_events()) break;
			platform::pump_ui_tasks();
			if (g_frame) g_frame->redraw_now();
			sleep_ms(1);
		}

		check(g_client.cx > 0 && g_client.cy > 0, "offscreen window reports a client area");
		check(!g_settings_available, "headless test leaves user settings untouched");
		const auto scale = std::max(96, platform::primary_screen_dpi()) / 96.0;
		const int menu_height = content_bounds().top - core::round(content()->padding.cy * frame()->scale_factor());
		check(core::round(options().minimum_client.cx * scale) >= kFramebufferW + splitter_width() &&
		          core::round(options().minimum_client.cy * scale) >= kFramebufferH + menu_height,
		      "window minimum preserves framebuffer, splitter and menu bar");
		const auto picture = g_screen->picture_bounds();
		const int multiple = picture.width() / kFramebufferW;
		check(multiple >= 1 && picture.width() == kFramebufferW * multiple &&
		          picture.height() == kFramebufferH * multiple,
		      "picture is scaled by a whole multiple");
		check(g_screen->bounds.intersection(picture) == picture, "picture is letterboxed inside its element");
		check(g_screen->picture() && g_screen->picture()->dimensions() == core::sizei{kFramebufferW, kFramebufferH} &&
		          g_panel_picture && g_panel_picture->dimensions() == g_panel->bounds.extent(),
		      "pictures cover the framebuffer and the debug panel");
		const auto drawn = [](const core::const_surface_ptr& surface)
		{
			if (!surface || surface->empty()) return false;
			const auto extent = surface->dimensions();
			for (int y = 0; y < extent.cy; ++y)
			{
				const auto* const row = reinterpret_cast<const uint32_t*>(surface->pixels_line(y));
				if (std::any_of(row, row + extent.cx, [](const uint32_t pixel) { return pixel != 0; })) return true;
			}
			return false;
		};
		check(drawn(g_screen->picture()) && drawn(g_panel_picture), "framebuffer and debug panel reach their pictures");

		// A panel too narrow for its lines at the screen's scale shows them smaller rather than cut off.
		{
			core::surface narrow;
			narrow.alloc({(kPanelColumns * 8 + 2) * 2 - 1, 1000}, core::pixel_format::bgrx8);
			core::surface roomy;
			roomy.alloc({(kPanelColumns * 8 + 2) * text_scale(), 2000}, core::pixel_format::bgrx8);
			check(draw_debug_panel(narrow, g_frames[g_frame_read].debug) == 1 &&
			          draw_debug_panel(roomy, g_frames[g_frame_read].debug) == text_scale(),
			      "the debug panel's text shrinks to fit its panel, and only then");
		}

		// The menus: files first, the machine's own commands apart from them, each option checkable whether or not
		// it is checked, and Exit the watching user's alone.
		{
			const auto commands = agent_commands();
			const auto find = [&](const std::string_view name)
			{
				return std::find_if(commands.begin(), commands.end(), [&](const auto& c) { return c.name == name; });
			};
			const auto exit = find("file_exit");
			check(exit != commands.end() && exit->need == ui::agent_tier::refused && exit->user_may_run,
			      "Exit is refused to an agent and left to the user");
			check(find("machine_reset") != commands.end() && find("machine_pause") != commands.end(),
			      "Reset and Pause are the Machine menu's");
			const auto checkable = [&](const std::string_view name)
			{
				const auto c = find(name);
				return c != commands.end() && c->command && c->command->checkable;
			};
			check(checkable("machine_pause") && checkable("input_joystick_1") && checkable("view_debug_panel"),
			      "options are checkable while unchecked");
		}

		// A .p00 is the program it wraps, started as a .prg is: loaded, then run - with SYS for this one, which loads
		// above BASIC and leaves 42 at $02.
		{
			const auto p00 = platform::temp_file(".p00");
			std::vector<uint8_t> bytes(26, 0);
			std::memcpy(bytes.data(), "C64File", 7);
			bytes.insert(bytes.end(), {0x00, 0xC0, 0xA9, 0x2A, 0x85, 0x02, 0x60});
			if (const auto file = platform::open_file(p00, platform::file_open_mode::create))
				file->write(bytes.data(), bytes.size());
			const auto why = load_file(p00);
			platform::delete_file(p00);
			wait_for_frame(g_emu_frames.load() + 25);
			std::lock_guard lock(g_machine_mutex);
			check(why.empty() && g_media_kind == lib64::media_kind::program && g_machine.peek(0x02) == 42,
			      "a .p00 starts as the program it holds");
		}

		const uint64_t paints = render::ui_perf.paints.load();
		const uint64_t redraws = render::ui_perf.redraws.load();
		wait_for_frame(g_emu_frames.load() + 10);
		check(render::ui_perf.redraws.load() > redraws && render::ui_perf.paints.load() == paints,
		      "each new frame is presented again without painting the window");

		// The pictures' textures are let go of, as a lost device's are, and made again in the recording context.
		system_event(platform::os_event_type::graphics_device_lost);
		{
			ui::test::recording_draw_context draw{core::recti(0, 0, content_bounds().right, content_bounds().bottom)};
			on_window_paint(draw);
			const auto screen = std::find_if(draw.textures.begin(), draw.textures.end(), [](const auto& texture)
			{ return texture.texture && texture.texture->surface == g_screen->picture(); });
			check(screen != draw.textures.end() && screen->bounds == g_screen->picture_bounds(),
			      "repaint draws the screen through render::draw_context");
			check(screen != draw.textures.end() && screen->texture->format() == core::pixel_format::bgrx8 &&
			          g_screen->picture()->format() == core::pixel_format::bgrx8,
			      "screen texture uses opaque RGB pixels");
		}
		// The window's own renderer makes the textures again.
		system_event(platform::os_event_type::graphics_device_lost);

		g_end_session_saved = false;
		system_event(platform::os_event_type::session_ending);
		check(g_end_session_saved, "end-session callback saves window settings");

		set_arrow_mode(arrow_mode::cursor);
		check(key_down(U'A', {}), "keyboard app accepts a C64 matrix key");
		wait_for_next_frame();
		check(check_screen_key(1, 2, true), "keyboard app queues a C64 matrix press");
		key_up(U'A', {});
		wait_for_next_frame();
		check(check_screen_key(1, 2, false), "key release lets go of the C64 matrix key");

		check(key_down(platform::keys::F1, {}), "F1 reaches the C64 key map");
		wait_for_next_frame();
		check(check_screen_key(0, 4, true), "F1 presses the C64 F1 matrix key");
		key_up(platform::keys::F1, {});
		wait_for_next_frame();
		check(check_screen_key(0, 4, false), "key release lets go of the C64 F1 key");

		key_down(U'A', {});
		{
			const ui::menu_scope open;
			idle();
		}
		wait_for_next_frame();
		check(g_held_keys.empty() && check_screen_key(1, 2, false), "an open menu lets go of the C64's keys");
		key_up(U'A', {});

		g_paused.store(true);
		check(key_down(platform::keys::PRIOR, {}), "Page Up reaches the app key handler");
		{
			std::lock_guard lock(g_machine_mutex);
			g_machine.flush_keys();
			check(g_machine.capture_debug().nmi_pending, "Page Up pulses RESTORE through the app");
		}
		key_up(platform::keys::PRIOR, {});
		check(!g_restore_sent.load(), "Page Up's release readies RESTORE again");
		g_paused.store(false);

		key_down(platform::keys::F9, {});
		key_down(platform::keys::F9, {.repeat = true});
		const bool paused_once = g_paused.load();
		key_up(platform::keys::F9, {});
		key_down(platform::keys::F9, {});
		key_up(platform::keys::F9, {});
		check(paused_once && !g_paused.load(), "a held F9 pauses once, and its next press resumes");

		set_arrow_mode(arrow_mode::joystick1);
		check(key_down(platform::keys::UP, {}), "joystick direction reaches the app");
		wait_for_next_frame();
		{
			std::lock_guard lock(g_machine_mutex);
			check((g_machine.joystick(1) & lib64::joystick_up) != 0, "joystick mode preserves a short directional tap");
		}
		key_up(platform::keys::UP, {});
		wait_for_next_frame();
		{
			std::lock_guard lock(g_machine_mutex);
			check((g_machine.joystick(1) & lib64::joystick_up) == 0, "joystick release reaches the emulated port");
		}
		set_arrow_mode(arrow_mode::cursor);

		auto fake = std::make_shared<fake_audio_stream>(1);
		audio_pacer adapter;
		adapter.set_stream(fake);
		// The emulation thread's pacer, as it is while the stream plays.
		ui::step_pacer pacer(kFramesPerSecond);
		pacer.pace_by(fake);
		lib64::machine audio_machine;
		audio_machine.set_audio_enabled(true);
		audio_machine.exec(kCyclesPerFrame);
		check(pacer.due(0.0) == 1, "a frame is due while the stream has room");
		check(adapter.submit(audio_machine) == audio_pacer::submit_result::submitted && fake->last_block_size() > 0,
		      "audio adapter writes one generated PCM block");
		// A frame's sound is generated once: what generate_audio gives after a submit says whether the
		// submit took it.
		std::vector<int16_t> left(4096);
		audio_machine.exec(kCyclesPerFrame);
		check(pacer.due(1.0) == 0 && adapter.submit(audio_machine) == audio_pacer::submit_result::not_ready &&
		          audio_machine.generate_audio(left) > 0,
		      "full audio ring holds the next frame and does not advance the SID clock");
		fake->drain_one();
		check(pacer.due(0.0) == 1, "a frame is due again once a block drains");
		audio_machine.exec(kCyclesPerFrame);
		fake->reject_next_write();
		check(adapter.submit(audio_machine) == audio_pacer::submit_result::rejected &&
		          audio_machine.generate_audio(left) == 0,
		      "audio adapter reports a write refused after can_write");

		if (g_splitter->is_visible())
		{
			// Each drag lays the panel out again, so each press finds the splitter where it now is.
			const auto press = []
			{
				return core::pointi{g_splitter->bounds.left + 1, g_splitter->bounds.top + 4};
			};
			const int old_panel = g_panel_w;
			on_pointer_down({.loc = press(), .keys = {}});
			auto move = core::pointi{std::max(0, g_splitter->bounds.left - 16), g_splitter->bounds.top + 4};
			on_pointer_move({.loc = move, .keys = {}, .captured = true});
			on_pointer_up({.loc = move, .keys = {}});
			check(g_panel_w != old_panel, "debug splitter resizes through ui mouse input");

			// Every button reaches the window's pointer handlers; the left one alone drags the splitter.
			on_pointer_down({.loc = press(), .button = platform::pointer_button::right, .keys = {}});
			check(!g_dragging, "a right press on the splitter does not drag it");

			const int captured_panel = g_panel_w;
			on_pointer_down({.loc = press(), .keys = {}});
			move.x = std::max(0, g_splitter->bounds.left - 32);
			on_pointer_move({.loc = move, .keys = {}});
			check(g_panel_w == captured_panel, "capture loss clears splitter dragging");

			// Narrower than its default, the panel's lines shrink to fit it.
			on_pointer_down({.loc = press(), .keys = {}});
			move = core::pointi{g_splitter->bounds.left + default_panel_width() / 2, g_splitter->bounds.top + 4};
			on_pointer_move({.loc = move, .keys = {}, .captured = true});
			on_pointer_up({.loc = move, .keys = {}});
			check(g_panel_w < default_panel_width(), "the splitter narrows the debug panel below its default");
		}

		close_app();
		check(!g_running.load(), "close request ends the offscreen app loop");
		platform::write_stdout("lib64 app headless: " + std::to_string(checks) + " checks, " +
		                       std::to_string(failures) + " failed\n");
		return failures == 0 ? 0 : 1;
	}

	int lib64_app::main_loop()
	{
		if (!g_headless) start_audio();
		if (!start_emulation_worker())
		{
			report("Failed to start the emulation worker.");
			if (g_frame) g_frame->close();
			return 1;
		}
		update_title();

		if (g_headless) return run_headless();

		// Frames arrive from the worker as UI tasks and keys as events, so the loop sleeps until one comes.
		while (g_running.load() && platform::pump_events()) platform::pump_ui_tasks(std::chrono::milliseconds(50));
		g_running.store(false);
		stop_emulation_worker();
		stop_audio();
		return 0;
	}
}

int main(int argc, char* argv[])
{
	core::set_app_name("lib64");
	auto app = std::make_shared<lib64_app>();
	return platform::run(app, argc, argv);
}
