// lib64 by Zac Walker
//
// The C64 host is a libdesktop ui::shell application: the shell makes its
// window, menu bar and keys. The emulator remains a byte-in/byte-out library,
// reached through its public headers alone: this file owns media files, which
// host key stands for which C64 key, presentation, menus, settings and the
// audio clock.

#include "lib64/assembler.h"
#include "lib64/basic.h"
#include "lib64/keyboard.h"
#include "lib64/machine.h"
#include "libdesktop/platform/test_support.h"
#include "libdesktop/ui.h"
#include "libdesktop/ui/compose.h"
#include "libdesktop/ui/shell.h"
#include "libdesktop/ui/test_support.h"
#include "libdesktop/ui/views.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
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

	enum class debug_mode
	{
		play,
		simple,
		advanced,
	};

	const char* debug_mode_name(const debug_mode mode)
	{
		switch (mode)
		{
		case debug_mode::simple: return "simple";
		case debug_mode::advanced: return "advanced";
		default: return "play";
		}
	}

	debug_mode parse_debug_mode(const std::string_view text)
	{
		if (core::icmp(text, "simple") == 0) return debug_mode::simple;
		if (core::icmp(text, "advanced") == 0) return debug_mode::advanced;
		return debug_mode::play;
	}

	lib64::machine g_machine;

	// The application's window, by its id: what runs apart from it - a menu's command, the frames the emulator hands
	// to the UI thread - finds it, and the content it shows, only as it uses them (app_window, content_of).
	ui::frame_id g_window = 0;
	// The window's content, the C64's picture beside the debug panel and the bar that sizes it (screen_layout).
	ui::element_id g_content = 0;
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
	std::atomic<debug_mode> g_debug_mode{debug_mode::play};
	std::atomic<bool> g_show_overlays{true};
	std::atomic<bool> g_audio_ok{false};

	bool debug_visible()
	{
		return g_debug_mode.load() != debug_mode::play;
	}
	bool g_sound_started = false;
	std::atomic<bool> g_sid_playing{false};
	std::atomic<arrow_mode> g_arrow_mode{arrow_mode::cursor};
	std::atomic<uint8_t> g_joystick{0};
	std::atomic<uint8_t> g_joystick_taps{0};
	std::atomic<uint8_t> g_agent_joy1{0};
	std::atomic<uint8_t> g_agent_joy2{0};
	std::atomic<int64_t> g_emu_frames{0};

	std::string g_media;
	lib64::media_kind g_media_kind = lib64::media_kind::unknown;
	bool g_cart_inserted = false;
	bool g_disk_inserted = false;
	core::file_path g_start_path;
	// The emulator's own thread, which runs it a PAL frame at a time.
	platform::worker_thread_ptr g_emulation_thread;
	std::atomic<bool> g_resume_skip_bp{false};
	std::atomic<bool> g_trap_paused_pending{false};

	lib64::sid_model g_sid_model = lib64::sid_model::mos6581;
	lib64::debug_event g_last_stop{};

	struct symbolic_bp
	{
		int id = 0;
		std::string expr;
		bool temporary = false;
		int ignore_count = 0;
	};

	struct symbolic_wp
	{
		int id = 0;
		std::string start_expr;
		std::string end_expr;
		int length = 0;
		uint8_t kind = 0;
		std::optional<uint8_t> match_value;
	};

	struct open_spec
	{
		core::file_path path;
		std::string inline_source;
		std::string format;
		std::string entry;
		int song = 0;
		std::optional<lib64::sid_model> sid_model;
		std::optional<uint16_t> load_address;
		core::file_path symbols_path;
	};

	struct mem_snapshot
	{
		lib64::memory_space space = lib64::memory_space::ram;
		uint16_t start = 0;
		std::vector<uint8_t> bytes;
	};

	std::string upper_ascii(std::string_view s)
	{
		std::string out(s);
		for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		return out;
	}

	std::string_view trim_ascii(std::string_view s)
	{
		const auto a = s.find_first_not_of(" \t\r\n");
		if (a == std::string_view::npos) return {};
		const auto b = s.find_last_not_of(" \t\r\n");
		return s.substr(a, b - a + 1);
	}

	std::vector<std::string> split_source_lines(const std::string_view text)
	{
		std::vector<std::string> lines;
		size_t pos = 0;
		while (pos <= text.size())
		{
			const size_t nl = text.find('\n', pos);
			std::string_view line = nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
			if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
			lines.emplace_back(line);
			if (nl == std::string_view::npos) break;
			pos = nl + 1;
		}
		return lines;
	}

	struct debug_symbols
	{
		struct loc_info
		{
			std::string file;
			int line = 0;
			std::string text;
		};

		std::unordered_map<std::string, uint16_t> by_name;
		std::vector<lib64::assembler_symbol> all;
		// Sorted by address: prefers code/data labels over constant equates for PC resolution.
		std::vector<std::pair<uint16_t, std::string>> labels_by_addr;
		std::unordered_map<uint16_t, std::string> exact_label;
		std::vector<lib64::source_location> source_map;
		std::unordered_map<std::string, std::vector<std::string>> source_lines;
		std::vector<lib64::assembled_segment> segments;

		void clear()
		{
			by_name.clear();
			all.clear();
			labels_by_addr.clear();
			exact_label.clear();
			source_map.clear();
			source_lines.clear();
			segments.clear();
		}

		void rebuild_index()
		{
			by_name.clear();
			labels_by_addr.clear();
			exact_label.clear();

			for (const auto& s : all)
			{
				const std::string key = upper_ascii(s.name);
				by_name[key] = s.address;
				if (!s.is_equate)
				{
					labels_by_addr.emplace_back(s.address, key);
					exact_label.try_emplace(s.address, key);
				}
			}
			// Fall back to equates for exact_label if no code label sits at that address (helpful for zero-page vars!).
			for (const auto& s : all)
			{
				if (s.is_equate) exact_label.try_emplace(s.address, upper_ascii(s.name));
			}
			// If external symbol file had only equates/unknown kinds, index all symbols for nearest lookup too.
			if (labels_by_addr.empty())
			{
				for (const auto& s : all) labels_by_addr.emplace_back(s.address, upper_ascii(s.name));
			}

			std::stable_sort(labels_by_addr.begin(), labels_by_addr.end(),
			                 [](const auto& a, const auto& b) { return a.first < b.first; });
			std::stable_sort(source_map.begin(), source_map.end(),
			                 [](const auto& a, const auto& b) { return a.address < b.address; });
		}

		void load_from_assembly(const lib64::assembler_result& r, const std::string& main_file,
		                        const std::string_view main_source,
		                        const std::unordered_map<std::string, std::string>& included_sources)
		{
			clear();
			all = r.symbols;
			source_map = r.source_map;
			segments = r.segments;
			source_lines[main_file] = split_source_lines(main_source);
			for (const auto& [name, text] : included_sources) source_lines[name] = split_source_lines(text);
			rebuild_index();
		}

		bool parse_number_token(std::string_view tok, int64_t& out) const
		{
			tok = trim_ascii(tok);
			if (tok.empty()) return false;
			int base = 10;
			if (tok[0] == '$')
			{
				base = 16;
				tok.remove_prefix(1);
			}
			else if (tok.size() >= 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
			{
				base = 16;
				tok.remove_prefix(2);
			}
			else if (tok[0] == '%')
			{
				base = 2;
				tok.remove_prefix(1);
			}
			if (tok.empty()) return false;
			unsigned long long v = 0;
			const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v, base);
			if (res.ec != std::errc{} || res.ptr != tok.data() + tok.size() || v > 0xFFFF) return false;
			out = static_cast<int64_t>(v);
			return true;
		}

		// Resolves "$D012", "0x0810", "2064", "MAIN_LOOP", "F_X+2", "SCREEN+$28", "IRQ-1".
		bool resolve_address(std::string_view expr, uint16_t& out, std::string& error) const
		{
			expr = trim_ascii(expr);
			if (expr.empty())
			{
				error = "Address or symbol is empty.";
				return false;
			}
			int64_t total = 0;
			char sign = '+';
			size_t pos = 0;
			while (pos <= expr.size())
			{
				size_t next = expr.size();
				for (size_t i = pos; i < expr.size(); ++i)
				{
					if ((expr[i] == '+' || expr[i] == '-') && i > pos)
					{
						next = i;
						break;
					}
				}
				const std::string_view term = trim_ascii(expr.substr(pos, next - pos));
				if (term.empty())
				{
					error = "Invalid address expression '" + std::string(expr) + "'.";
					return false;
				}
				int64_t val = 0;
				if (!parse_number_token(term, val))
				{
					const auto it = by_name.find(upper_ascii(term));
					if (it == by_name.end())
					{
						error = "Unknown symbol '" + std::string(term) + "'.";
						return false;
					}
					val = it->second;
				}
				total = sign == '+' ? (total + val) : (total - val);
				if (next >= expr.size()) break;
				sign = expr[next];
				pos = next + 1;
			}
			if (total < 0 || total > 0xFFFF)
			{
				error = "Address out of range ($0000-$FFFF): '" + std::string(expr) + "'.";
				return false;
			}
			out = static_cast<uint16_t>(total);
			return true;
		}

		std::string exact_symbol(const uint16_t addr) const
		{
			if (const auto it = exact_label.find(addr); it != exact_label.end()) return it->second;
			return {};
		}

		std::string format_symbol(const uint16_t addr, const uint16_t max_offset = 0x400) const
		{
			if (labels_by_addr.empty()) return {};
			const auto it = std::upper_bound(labels_by_addr.begin(), labels_by_addr.end(), addr,
			                                 [](const uint16_t a, const auto& p) { return a < p.first; });
			if (it == labels_by_addr.begin()) return {};
			const auto& best = *(it - 1);
			const uint16_t diff = static_cast<uint16_t>(addr - best.first);
			if (diff > max_offset) return {};
			if (diff == 0) return best.second;
			return std::format("{}+${:X}", best.second, diff);
		}

		std::optional<loc_info> locate(const uint16_t addr) const
		{
			if (source_map.empty()) return std::nullopt;
			const auto it = std::upper_bound(source_map.begin(), source_map.end(), addr,
			                                 [](const uint16_t a, const auto& loc) { return a < loc.address; });
			if (it == source_map.begin()) return std::nullopt;
			const auto& loc = *(it - 1);
			if (addr < loc.address || static_cast<uint32_t>(addr) >= static_cast<uint32_t>(loc.address) + loc.length)
				return std::nullopt;
			loc_info info{loc.file, loc.line, {}};
			if (const auto sit = source_lines.find(loc.file); sit != source_lines.end())
			{
				if (loc.line >= 1 && static_cast<size_t>(loc.line) <= sit->second.size())
					info.text = std::string(trim_ascii(sit->second[static_cast<size_t>(loc.line - 1)]));
			}
			return info;
		}
	};

	debug_symbols g_symbols;
	std::vector<symbolic_bp> g_symbolic_bps;
	std::vector<symbolic_wp> g_symbolic_wps;
	std::optional<open_spec> g_last_open;
	std::unordered_map<std::string, lib64::machine_snapshot> g_snapshots;
	std::unordered_map<std::string, mem_snapshot> g_mem_snapshots;

	struct ui_settings
	{
		uint32_t panel_w96 = 0;
		uint32_t adv_panel_w96 = 0;
		debug_mode mode = debug_mode::play;
		bool overlays = true;
	};

	ui_settings g_settings;
	// The user's settings are read and written: the window can be seen, and the app's folder was found.
	bool g_settings_available = false;
	int g_dpi = 96;
	int g_panel_w = 0;
	int g_adv_panel_w = 0;
	bool g_adv_user_sized = false;
	bool g_dragging = false;
	bool g_end_session_saved = false;

	core::sizei g_client;
	std::vector<int16_t> g_audio_scratch(4096);

	// A host key held down, and the C64 key it presses.
	struct held_key
	{
		platform::key key = platform::key::none;
		lib64::key c64 = {};
	};

	std::vector<held_key> g_held_keys;

	// The application's window while it stands: null before it is made and once it has gone.
	ui::window_frame* app_window()
	{
		return static_cast<ui::window_frame*>(ui::find_frame(g_window));
	}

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
		g_settings.adv_panel_w96 = static_cast<uint32_t>(std::max(0, store->get("panel", "adv_width", 0)));
		g_settings.overlays = store->get("panel", "overlays", true);
		const auto mode_str = store->get("panel", "mode", std::string{});
		if (!mode_str.empty()) g_settings.mode = parse_debug_mode(mode_str);
		else g_settings.mode = store->get("panel", "visible", false) ? debug_mode::simple : debug_mode::play;
	}

	void save_settings()
	{
		if (!app_window()) return;
		g_end_session_saved = true;
		if (g_headless || !g_settings_available) return;

		const auto store = platform::settings();
		store->write("panel", "width", std::max(0, core::mul_div(g_panel_w, 96, std::max(1, g_dpi))));
		store->write("panel", "adv_width", std::max(0, core::mul_div(g_adv_panel_w, 96, std::max(1, g_dpi))));
		store->write("panel", "mode", std::string(debug_mode_name(g_debug_mode.load())));
		store->write("panel", "visible", debug_visible());
		store->write("panel", "overlays", g_show_overlays.load());
	}

	// What could not be done, where something could not.
	void report(const std::string_view message)
	{
		if (message.empty()) return;
		if (app_window())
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

	bool named_like_assembly(const core::file_path& path)
	{
		const auto ext = path.extension();
		return core::icmp(ext, ".asm") == 0 || core::icmp(ext, ".s") == 0 || core::icmp(ext, ".a") == 0 ||
		       core::icmp(ext, ".6502") == 0;
	}

	bool named_like_basic(const core::file_path& path)
	{
		return core::icmp(path.extension(), ".bas") == 0;
	}

	void stop_audio();
	void stop_emulation_worker();
	void reset_audio_clock();
	void update_title();
	void present_frame();
	void apply_joystick();
	// The debug panel drawn again, where the window shows it.
	void redraw_panel();

	bool write_file_bytes(const core::file_path& path, const std::span<const uint8_t> data, std::string& why)
	{
		const auto file = platform::open_file(path, platform::file_open_mode::create);
		if (!file)
		{
			why = "Cannot open output file for writing: " + path.pack();
			return false;
		}
		if (!data.empty() && file->write(data.data(), data.size()) != data.size())
		{
			why = "Failed writing output file: " + path.pack();
			return false;
		}
		return true;
	}

	// Loads an external symbol file in 64Ready JSON ({"SYM": 2064}), VICE label
	// ("al C:0810 .start"), or plain "NAME = $0810" / "0810 NAME" format.
	bool load_external_symbols(const core::file_path& path, debug_symbols& out, std::string& error)
	{
		const auto bytes = read_file(path, error);
		if (bytes.empty()) return false;
		const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		const std::string_view trimmed = trim_ascii(text);

		out.clear();
		if (!trimmed.empty() && trimmed.front() == '{')
		{
			rapidjson::Document doc;
			if (doc.Parse(text.c_str(), text.size()).HasParseError() || !doc.IsObject())
			{
				error = "Invalid JSON symbol file.";
				return false;
			}
			for (const auto& m : doc.GetObject())
			{
				if (!m.name.IsString()) continue;
				uint16_t addr = 0;
				if (m.value.IsUint() && m.value.GetUint() <= 0xFFFF) addr = static_cast<uint16_t>(m.value.GetUint());
				else if (m.value.IsString())
				{
					int64_t v = 0;
					if (!out.parse_number_token(m.value.GetString(), v)) continue;
					addr = static_cast<uint16_t>(v);
				}
				else continue;
				out.all.push_back({upper_ascii(m.name.GetString()), addr, false, 0, std::string(path.name())});
			}
			out.rebuild_index();
			return true;
		}

		const auto parse_hex_word = [](std::string_view s, uint16_t& addr)
		{
			if (s.size() >= 2 && (s[0] == 'C' || s[0] == 'c') && s[1] == ':') s.remove_prefix(2);
			if (!s.empty() && s[0] == '$') s.remove_prefix(1);
			if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.remove_prefix(2);
			if (s.empty()) return false;
			unsigned int v = 0;
			const auto res = std::from_chars(s.data(), s.data() + s.size(), v, 16);
			if (res.ec != std::errc{} || res.ptr != s.data() + s.size() || v > 0xFFFF) return false;
			addr = static_cast<uint16_t>(v);
			return true;
		};

		int line_num = 0;
		for (const auto& raw : split_source_lines(text))
		{
			++line_num;
			std::string_view line = trim_ascii(raw);
			if (line.empty() || line[0] == ';' || line[0] == '#') continue;

			// "NAME = $0810" or "NAME = 2064"
			if (const size_t eq = line.find('='); eq != std::string_view::npos)
			{
				const std::string_view lhs = trim_ascii(line.substr(0, eq));
				std::string_view rhs = trim_ascii(line.substr(eq + 1));
				if (const size_t sc = rhs.find(';'); sc != std::string_view::npos) rhs = trim_ascii(rhs.substr(0, sc));
				int64_t val = 0;
				if (!lhs.empty() && out.parse_number_token(rhs, val))
					out.all.push_back(
						{upper_ascii(lhs), static_cast<uint16_t>(val), false, line_num, std::string(path.name())});
				continue;
			}

			// Tokenise whitespace-separated fields: VICE "al C:0810 .label" or "0810 label".
			std::vector<std::string_view> parts;
			size_t p = 0;
			while (p < line.size())
			{
				while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
				const size_t start = p;
				while (p < line.size() && line[p] != ' ' && line[p] != '\t') ++p;
				if (p > start) parts.push_back(line.substr(start, p - start));
			}
			uint16_t addr = 0;
			std::string_view sym;
			if (parts.size() >= 3 && (core::icmp(parts[0], "al") == 0 || core::icmp(parts[0], "add_label") == 0) &&
			    parse_hex_word(parts[1], addr))
			{
				sym = parts[2];
			}
			else if (parts.size() >= 2 && parse_hex_word(parts[0], addr))
			{
				sym = parts[1];
			}
			if (!sym.empty() && sym[0] == '.') sym.remove_prefix(1);
			if (!sym.empty()) out.all.push_back({upper_ascii(sym), addr, false, line_num, std::string(path.name())});
		}
		out.rebuild_index();
		return true;
	}

	// Re-resolves stored symbolic breakpoints and watchpoints against the current symbol table.
	void rebind_symbolic_traps_locked(int& rebound, std::vector<std::string>& unresolved)
	{
		g_machine.clear_breakpoints();
		g_machine.clear_watchpoints();

		std::vector<symbolic_bp> kept_bps;
		for (auto bp : g_symbolic_bps)
		{
			if (bp.temporary) continue;
			uint16_t addr = 0;
			std::string err;
			if (g_symbols.resolve_address(bp.expr, addr, err))
			{
				bp.id = g_machine.add_breakpoint(addr, false, bp.ignore_count);
				kept_bps.push_back(std::move(bp));
				++rebound;
			}
			else
			{
				unresolved.push_back("breakpoint " + bp.expr + ": " + err);
			}
		}
		g_symbolic_bps = std::move(kept_bps);

		std::vector<symbolic_wp> kept_wps;
		for (auto wp : g_symbolic_wps)
		{
			uint16_t start = 0, end = 0;
			std::string err;
			bool ok = g_symbols.resolve_address(wp.start_expr, start, err);
			if (ok)
			{
				if (!wp.end_expr.empty()) ok = g_symbols.resolve_address(wp.end_expr, end, err);
				else end = static_cast<uint16_t>(std::min<uint32_t>(0xFFFFu, start + std::max(1, wp.length) - 1));
			}
			if (ok)
			{
				wp.id = g_machine.add_watchpoint(start, end, wp.kind, wp.match_value);
				kept_wps.push_back(std::move(wp));
				++rebound;
			}
			else
			{
				unresolved.push_back("watchpoint " + wp.start_expr + ": " + err);
			}
		}
		g_symbolic_wps = std::move(kept_wps);
	}

	// Boots a freshly reset C64 until BASIC's READY. prompt appears and the KERNAL is outside any ROM IRQ.
	void boot_to_ready_locked()
	{
		static constexpr uint8_t kReadyCodes[] = {18, 5, 1, 4, 25, 46}; // "READY."
		g_machine.reset();
		for (int frame = 0; frame < 300; ++frame)
		{
			g_machine.exec_frame();
			for (uint16_t a = 0x0400; a <= 0x07E7 - 6; ++a)
			{
				bool matched = true;
				for (int k = 0; k < 6; ++k)
				{
					if ((g_machine.peek(lib64::memory_space::ram, static_cast<uint16_t>(a + k)) & 0x7F) !=
					    kReadyCodes[k])
					{
						matched = false;
						break;
					}
				}
				if (matched)
				{
					// Leave any KERNAL IRQ currently running so the program enters with I=0, just like SYS.
					for (int n = 0; n < 4000; ++n)
					{
						const auto r = g_machine.registers();
						const bool in_rom = (r.pc >= 0xA000 && r.pc < 0xC000) || r.pc >= 0xE000;
						if ((r.status & 0x04) == 0 || !in_rom) break;
						g_machine.exec(4);
					}
					return;
				}
			}
		}
	}

	// Loads segments into physical RAM and enters entry_pc as SYS does, with BASIC warm-start ($A474) on the stack.
	void enter_code_locked(const uint16_t entry_pc, const std::span<const lib64::assembled_segment> segments)
	{
		for (const auto& seg : segments) g_machine.load_ram(seg.origin, seg.bytes);

		auto regs = g_machine.registers();
		// Push BASIC warm-start return address ($A474 - 1 = $A473) so a top-level RTS returns cleanly to READY.
		constexpr uint16_t ret_addr = 0xA473;
		g_machine.poke(lib64::memory_space::ram, static_cast<uint16_t>(0x0100 + regs.sp), (ret_addr >> 8) & 0xFF);
		regs.sp = static_cast<uint8_t>(regs.sp - 1);
		g_machine.poke(lib64::memory_space::ram, static_cast<uint16_t>(0x0100 + regs.sp), ret_addr & 0xFF);
		regs.sp = static_cast<uint8_t>(regs.sp - 1);

		regs.pc = entry_pc;
		regs.status = static_cast<uint8_t>((regs.status & ~0x0Cu) | 0x20u); // clear I and D
		g_machine.set_registers(regs);
		g_machine.clear_trace();
		g_last_stop = {};
	}

	void capture_frame_locked()
	{
		frame_snapshot& target = g_frames[g_frame_write];
		std::memcpy(target.pixels.data(), g_machine.framebuffer().data(), target.pixels.size() * sizeof(uint32_t));
		if (debug_visible()) target.debug = g_machine.capture_debug();
		std::lock_guard flock(g_frame_mutex);
		std::swap(g_frame_write, g_frame_ready);
		g_frame_fresh = true;
	}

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

	struct open_outcome
	{
		std::string error;
		std::vector<lib64::assembler_error> asm_errors;
		bool assembled = false;
		uint16_t origin = 0;
		size_t assembled_bytes = 0;
		std::vector<lib64::assembled_segment> segments;
		size_t symbol_count = 0;
		int rebound_traps = 0;
		std::vector<std::string> unresolved_traps;
		lib64::debug_event stop{};
		std::string exported_prg;
	};

	// Starts a game/program from any supported source: .asm/.s/.a/.6502 (or inline assembly),
	// .bas (or inline BASIC), raw .bin (with load_address), .prg/.p00, .t64, .crt, .sid, or .d64/.d71/.d81.
	open_outcome open_source(const open_spec& spec, const std::string_view start_mode = "run",
	                         const bool rebind_traps = false, const core::file_path& export_prg = {},
	                         const bool basic_stub = false)
	{
		open_outcome out;
		const bool is_inline = !spec.inline_source.empty();
		const bool is_asm = (is_inline && (spec.format.empty() || core::icmp(spec.format, "asm") == 0)) ||
		                    (!is_inline && named_like_assembly(spec.path));
		const bool is_basic = (is_inline && core::icmp(spec.format, "basic") == 0) ||
		                      (!is_inline && named_like_basic(spec.path));

		if (is_asm)
		{
			std::string source_text;
			std::string display_name = "inline.asm";
			core::folder_path base_dir;
			if (is_inline)
			{
				source_text = spec.inline_source;
			}
			else
			{
				const auto bytes = read_file(spec.path, out.error);
				if (bytes.empty()) return out;
				source_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
				display_name = std::string(spec.path.name());
				base_dir = spec.path.folder();
			}

			std::unordered_map<std::string, std::string> included_sources;
			lib64::assembler_options opts;
			opts.filename = display_name;
			if (!base_dir.is_empty())
			{
				opts.read_file = [base_dir,
				                  &included_sources](const std::string_view rel) -> std::optional<std::vector<uint8_t>>
				{
					if (rel.empty()) return std::nullopt;
					const core::file_path target = base_dir.combine_file(rel);
					std::string ignore_err;
					auto data = read_file(target, ignore_err);
					if (data.empty()) return std::nullopt;
					included_sources.try_emplace(std::string(rel), reinterpret_cast<const char*>(data.data()),
					                             data.size());
					return data;
				};
			}

			const auto res = lib64::assemble(source_text, opts);
			if (!res.ok)
			{
				out.asm_errors = res.errors;
				out.error = std::format("{}:{}: {}", res.errors.empty() ? display_name : res.errors.front().file,
				                        res.error_line, res.error);
				return out;
			}

			out.assembled = true;
			out.origin = res.origin;
			out.assembled_bytes = res.bytes.size();
			out.segments = res.segments;
			out.symbol_count = res.symbols.size();

			if (!export_prg.is_empty())
			{
				const auto prg = lib64::make_prg(res.origin, res.bytes, basic_stub);
				if (!write_file_bytes(export_prg, prg, out.error)) return out;
				out.exported_prg = export_prg.pack();
			}

			if (start_mode == "assemble_only") return out;

			// Build symbols first so entry expressions can name symbols from this assembly.
			debug_symbols next_syms;
			next_syms.load_from_assembly(res, display_name, source_text, included_sources);

			uint16_t entry_pc = res.origin;
			if (!spec.entry.empty())
			{
				if (!next_syms.resolve_address(spec.entry, entry_pc, out.error)) return out;
			}

			const bool ejected = g_cart_inserted;
			const bool pause_at_entry = start_mode == "pause";
			{
				std::lock_guard lock(g_machine_mutex);
				if (ejected) g_machine.eject_crt();
				if (spec.sid_model)
				{
					g_sid_model = *spec.sid_model;
					g_machine.set_sid_model(g_sid_model);
				}

				g_symbols = std::move(next_syms);
				if (rebind_traps) rebind_symbolic_traps_locked(out.rebound_traps, out.unresolved_traps);

				if (res.origin == 0x0801 && !pause_at_entry && spec.entry.empty())
				{
					const auto prg = lib64::make_prg(res.origin, res.bytes, false);
					const auto started = g_machine.autostart_prg(prg);
					if (!started)
					{
						out.error = failure("Could not start assembled program.", started.error());
						return out;
					}
					for (int frame = 0; frame < kMaxStartFrames && g_machine.autostarting(); ++frame)
						g_machine.exec_frame();
					g_last_stop = {};
					g_paused.store(false);
				}
				else
				{
					boot_to_ready_locked();
					enter_code_locked(entry_pc, res.segments);
					if (pause_at_entry)
					{
						g_paused.store(true);
					}
					else
					{
						g_paused.store(false);
						apply_joystick();
						const auto ev = g_machine.exec_frame_debug(false);
						(void)g_machine.generate_audio(g_audio_scratch);
						g_emu_frames.fetch_add(1);
						if (ev.stopped())
						{
							out.stop = ev;
							g_last_stop = ev;
							g_paused.store(true);
						}
					}
				}
				reset_audio_clock();
				g_machine.set_audio_enabled(true);
				g_sid_playing.store(false);
				capture_frame_locked();
			}

			if (ejected) g_cart_inserted = false;
			g_media = display_name;
			g_media_kind = lib64::media_kind::program;
			g_last_open = spec;
			g_media_generation.fetch_add(1);
			present_frame();
			redraw_panel();
			update_title();
			return out;
		}

		if (is_basic)
		{
			std::string source_text;
			std::string display_name = "inline.bas";
			if (is_inline)
			{
				source_text = spec.inline_source;
			}
			else
			{
				const auto bytes = read_file(spec.path, out.error);
				if (bytes.empty()) return out;
				source_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
				display_name = spec.path.name();
			}

			const auto tok = lib64::tokenize_basic(source_text);
			if (!tok.ok)
			{
				out.error = std::format("{}:{}: {}", display_name, tok.error_line, tok.error);
				return out;
			}
			if (!export_prg.is_empty())
			{
				if (!write_file_bytes(export_prg, tok.prg, out.error)) return out;
				out.exported_prg = export_prg.pack();
			}
			if (start_mode == "assemble_only")
			{
				out.origin = 0x0801;
				out.assembled_bytes = tok.prg.size() >= 2 ? tok.prg.size() - 2 : 0;
				return out;
			}

			const bool ejected = g_cart_inserted;
			{
				std::lock_guard lock(g_machine_mutex);
				if (ejected) g_machine.eject_crt();
				if (spec.sid_model)
				{
					g_sid_model = *spec.sid_model;
					g_machine.set_sid_model(g_sid_model);
				}
				const auto started = g_machine.autostart_prg(tok.prg);
				if (!started)
				{
					out.error = failure("Could not start BASIC program.", started.error());
					return out;
				}
				for (int frame = 0; frame < kMaxStartFrames && g_machine.autostarting(); ++frame)
					g_machine.exec_frame();
				g_symbols.clear();
				g_last_stop = {};
				g_paused.store(start_mode == "pause");
				reset_audio_clock();
				g_machine.set_audio_enabled(true);
				g_sid_playing.store(false);
				capture_frame_locked();
			}

			if (ejected) g_cart_inserted = false;
			g_media = display_name;
			g_media_kind = lib64::media_kind::program;
			g_last_open = spec;
			g_media_generation.fetch_add(1);
			present_frame();
			update_title();
			return out;
		}

		// File-based binary media (.prg, .p00, .t64, .crt, .sid, .d64/.d71/.d81, or raw .bin with load_address).
		const auto bytes = read_file(spec.path, out.error);
		if (bytes.empty()) return out;

		// Optional external symbol file alongside media.
		debug_symbols ext_syms;
		bool has_ext_syms = false;
		if (!spec.symbols_path.is_empty())
		{
			if (!load_external_symbols(spec.symbols_path, ext_syms, out.error)) return out;
			has_ext_syms = true;
		}

		// Raw binary load when load_address is explicitly specified (e.g. .bin or headless 6502 test binary).
		if (spec.load_address)
		{
			const uint16_t load_addr = *spec.load_address;
			if (static_cast<size_t>(load_addr) + bytes.size() > 0x10000)
			{
				out.error = "Binary image extends past $FFFF.";
				return out;
			}
			uint16_t entry_pc = load_addr;
			if (!spec.entry.empty())
			{
				const debug_symbols& sym_ref = has_ext_syms ? ext_syms : g_symbols;
				if (!sym_ref.resolve_address(spec.entry, entry_pc, out.error)) return out;
			}

			const bool ejected = g_cart_inserted;
			const lib64::assembled_segment seg{load_addr, bytes};
			{
				std::lock_guard lock(g_machine_mutex);
				if (ejected) g_machine.eject_crt();
				if (spec.sid_model)
				{
					g_sid_model = *spec.sid_model;
					g_machine.set_sid_model(g_sid_model);
				}
				if (has_ext_syms) g_symbols = std::move(ext_syms);
				else g_symbols.clear();
				if (rebind_traps && has_ext_syms) rebind_symbolic_traps_locked(out.rebound_traps, out.unresolved_traps);

				boot_to_ready_locked();
				enter_code_locked(entry_pc, std::span<const lib64::assembled_segment>(&seg, 1));
				if (start_mode == "pause")
				{
					g_paused.store(true);
				}
				else
				{
					g_paused.store(false);
					apply_joystick();
					const auto ev = g_machine.exec_frame_debug(false);
					(void)g_machine.generate_audio(g_audio_scratch);
					g_emu_frames.fetch_add(1);
					if (ev.stopped())
					{
						out.stop = ev;
						g_last_stop = ev;
						g_paused.store(true);
					}
				}
				reset_audio_clock();
				g_machine.set_audio_enabled(true);
				g_sid_playing.store(false);
				capture_frame_locked();
			}
			if (ejected) g_cart_inserted = false;
			g_media = spec.path.name();
			g_media_kind = lib64::media_kind::program;
			g_last_open = spec;
			out.origin = load_addr;
			out.assembled_bytes = bytes.size();
			out.symbol_count = g_symbols.all.size();
			g_media_generation.fetch_add(1);
			present_frame();
			update_title();
			return out;
		}

		const auto kind = lib64::identify(bytes);
		if (kind == lib64::media_kind::unknown ||
		    (kind == lib64::media_kind::program && !named_like_program(spec.path)))
		{
			out.error = "Not a C64 assembly, BASIC, program, tape, cartridge, SID tune or disk image.";
			return out;
		}

		// All but a cartridge and a tune start from BASIC, which a cartridge left in would start in place of.
		const bool from_basic = kind != lib64::media_kind::cartridge && kind != lib64::media_kind::sid;
		const bool ejected = from_basic && g_cart_inserted;
		bool loaded = false;

		{
			std::lock_guard lock(g_machine_mutex);
			if (ejected) g_machine.eject_crt();
			if (spec.sid_model)
			{
				g_sid_model = *spec.sid_model;
				g_machine.set_sid_model(g_sid_model);
			}
			if (has_ext_syms)
			{
				g_symbols = std::move(ext_syms);
				if (rebind_traps) rebind_symbolic_traps_locked(out.rebound_traps, out.unresolved_traps);
			}
			else if (!rebind_traps)
			{
				g_symbols.clear();
			}

			// Direct break-at-entry for machine-code PRG/P00 when start == "pause".
			if (kind == lib64::media_kind::program && start_mode == "pause")
			{
				std::span<const uint8_t> prg_span(bytes);
				if (prg_span.size() > 28 && std::memcmp(prg_span.data(), "C64File", 7) == 0)
					prg_span = prg_span.subspan(26);
				if (const auto checked = lib64::machine::check_prg(prg_span); !checked)
				{
					out.error = failure(start_failure(kind), checked.error());
					return out;
				}
				const uint16_t load_addr = static_cast<uint16_t>(prg_span[0] | (prg_span[1] << 8));
				uint16_t entry_pc = load_addr;
				if (!spec.entry.empty())
				{
					if (!g_symbols.resolve_address(spec.entry, entry_pc, out.error)) return out;
				}
				const lib64::assembled_segment seg{load_addr,
				                                   std::vector<uint8_t>(prg_span.begin() + 2, prg_span.end())};
				boot_to_ready_locked();
				enter_code_locked(entry_pc, std::span<const lib64::assembled_segment>(&seg, 1));
				g_paused.store(true);
				loaded = true;
			}
			else
			{
				const auto petscii_entry = spec.entry.empty() ? std::vector<uint8_t>{} : lib64::to_petscii(spec.entry);
				const auto started = (kind == lib64::media_kind::sid && spec.song > 0)
				                         ? g_machine.load_sid(bytes, spec.song)
				                         : g_machine.autostart(bytes, petscii_entry);
				if (started)
				{
					// The boot and the load run at once rather than at the C64's speed: nobody waits for them.
					for (int frame = 0; frame < kMaxStartFrames && g_machine.autostarting(); ++frame)
						g_machine.exec_frame();
					loaded = true;
					g_last_stop = {};
					g_paused.store(start_mode == "pause");
				}
				else if (kind == lib64::media_kind::disk && started.error() == lib64::error::not_found &&
				         g_machine.insert_disk(bytes))
				{
					// A disk with no program on it goes in the drive all the same, for LOAD"$",8.
					g_machine.reset();
					g_machine.exec(3'000'000);
					loaded = true;
					g_last_stop = {};
					out.error = "No program found on this disk. It is still in the drive.";
				}
				else
				{
					out.error = failure(start_failure(kind), started.error());
				}
			}

			if (loaded)
			{
				reset_audio_clock();
				g_machine.set_audio_enabled(true);
				g_sid_playing.store(g_machine.sid_player_active());
				capture_frame_locked();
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
			g_media = spec.path.name();
			g_media_kind = kind;
			g_last_open = spec;
			out.symbol_count = g_symbols.all.size();
		}
		if (loaded || ejected)
		{
			g_media_generation.fetch_add(1);
			present_frame();
			update_title();
		}

		return out;
	}

	// Starts a file as File > Open and a drop do, as a user would.
	std::string load_file(const core::file_path& path, const std::string_view entry = {}, const int song = 0)
	{
		open_spec spec;
		spec.path = path;
		spec.entry = std::string(entry);
		spec.song = song;
		return open_source(spec).error;
	}

	void open_dialog()
	{
		const std::vector<platform::file_dialog_filter> filters = {
			{"C64 Files", "*.asm;*.s;*.bas;*.prg;*.p00;*.t64;*.crt;*.sid;*.d64;*.d71;*.d81"},
			{"Assembly Sources", "*.asm;*.s;*.a;*.6502"},
			{"BASIC Sources", "*.bas"},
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
		g_agent_joy1.store(0);
		g_agent_joy2.store(0);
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
		const uint8_t key_bits = mode == arrow_mode::cursor
		                             ? uint8_t(0)
		                             : static_cast<uint8_t>(g_joystick.load() | g_joystick_taps.exchange(0));
		const uint8_t p1 = static_cast<uint8_t>(g_agent_joy1.load() | (mode == arrow_mode::joystick1 ? key_bits : 0));
		const uint8_t p2 = static_cast<uint8_t>(g_agent_joy2.load() | (mode == arrow_mode::joystick2 ? key_bits : 0));
		g_machine.set_joystick(1, p1);
		g_machine.set_joystick(2, p2);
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
	std::optional<lib64::key> c64_key(const platform::key key)
	{
		if (const auto ch = platform::key_to_ascii(key); ch != '\0')
			return lib64::key_for_character(static_cast<char32_t>(static_cast<unsigned char>(ch)));

		using enum lib64::key;
		switch (key)
		{
		case platform::key::comma: return comma;
		case platform::key::period: return period;
		case platform::key::slash: return slash;
		case platform::key::semicolon: return semicolon;
		case platform::key::minus: return minus;
		case platform::key::equal: return plus;
		case platform::key::grave: return left_arrow;
		case platform::key::apostrophe: return colon;
		case platform::key::left_bracket: return at;
		case platform::key::right_bracket: return asterisk;
		case platform::key::backslash:
		case platform::key::oem_102: return up_arrow;
		case platform::key::page_down: return equals;
		case platform::key::end: return pound;
		case platform::key::enter: return return_;
		case platform::key::space: return space;
		case platform::key::backspace:
		case platform::key::del: return inst_del;
		case platform::key::shift: return left_shift;
		case platform::key::control: return ctrl;
		case platform::key::tab: return commodore;
		case platform::key::escape: return run_stop;
		case platform::key::home: return clr_home;
		case platform::key::down: return cursor_down;
		case platform::key::right: return cursor_right;
		case platform::key::up: return cursor_up;
		case platform::key::left: return cursor_left;
		case platform::key::f1: return f1;
		case platform::key::f2: return f2;
		case platform::key::f3: return f3;
		case platform::key::f4: return f4;
		case platform::key::f5: return f5;
		case platform::key::f6: return f6;
		case platform::key::f7: return f7;
		case platform::key::f8: return f8;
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
			g_last_stop = {};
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
			g_symbols.clear();
			g_last_stop = {};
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
		const bool now_paused = !g_paused.load();
		if (!now_paused) g_resume_skip_bp.store(true);
		g_paused.store(now_paused);
		update_title();
		redraw_panel();
	}

	void close_app()
	{
		auto* const window = app_window();
		if (!window) return;
		g_shutting_down.store(true);
		stop_emulation_worker();
		if (!g_headless) save_settings();
		window->close();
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
		auto* const window = app_window();
		if (!window) return;

		std::string title(kProductName);
		title += " - ";
		title += g_media.empty() ? "no media" : g_media;
		title += input_mode_name();
		if (g_paused.load()) title += " - Paused";
		if (!g_audio_ok.load()) title += " (no audio)";
		window->title(title);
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

	int default_adv_panel_width()
	{
		return core::mul_div(520, g_dpi, 96);
	}

	int panel_width(const int client_width)
	{
		const int max_width = std::max(0, client_width - splitter_width() - kFramebufferW);
		if (g_debug_mode.load() == debug_mode::advanced)
		{
			const int min_width = std::min(core::mul_div(360, g_dpi, 96), max_width);
			return std::clamp(g_adv_panel_w, min_width, max_width);
		}
		// The splitter can narrow the simple panel until its lines, shrinking to fit, are at the character ROM's own
		// size, which gives the picture room for a larger whole multiple.
		const int min_width = std::min(kPanelColumns * 8 + 2, max_width);
		return std::clamp(g_panel_w, min_width, max_width);
	}

	int splitter_x(const int client_width)
	{
		if (!debug_visible()) return -1;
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

	void emit_debug_lines(panel_writer& writer, const lib64::debug_snapshot& state, const int fps,
	                      const std::string_view pc_label = {}, const lib64::debug_event& stop = {})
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
		if (!pc_label.empty())
		{
			const int n = static_cast<int>(std::min<size_t>(kPanelColumns, pc_label.size()));
			// NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): bounded by explicit precision n
			writer.line(mark, "%.*s", n, pc_label.data());
		}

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
		if (state.halted) writer.line(mark, "CPU HALTED (JAM)");
		else if (fps < 0 && stop.stopped())
		{
			if (stop.reason == lib64::stop_reason::breakpoint)
				writer.line(mark, "BREAKPOINT #%d AT $%04X", stop.id, stop.pc);
			else if (stop.reason == lib64::stop_reason::watchpoint)
				writer.line(mark, "WATCH $%04X %02X->%02X", stop.address, stop.old_value, stop.new_value);
			else if (stop.reason == lib64::stop_reason::brk) writer.line(mark, "STOPPED AT BRK $%04X", stop.pc);
			else writer.line(mark, "PAUSED AT $%04X", stop.pc);
		}
		else if (fps < 0) writer.line(text, "EMULATION PAUSED");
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
		std::string pc_label;
		lib64::debug_event stop{};
		{
			std::lock_guard lock(g_machine_mutex);
			stop = g_last_stop;
			const auto sym = g_symbols.format_symbol(state.pc);
			const auto loc = g_symbols.locate(state.pc);
			if (!sym.empty() && loc) pc_label = std::format("{} {}:{}", sym, loc->file, loc->line);
			else if (!sym.empty()) pc_label = sym;
			else if (loc) pc_label = std::format("{}:{}", loc->file, loc->line);
		}

		const auto extent = target.dimensions();
		const int fps = emulated_fps();
		panel_writer measure(target, 0, 0, extent.cx, extent.cy, 1, true);
		emit_debug_lines(measure, state, fps, pc_label, stop);

		// Fitted to the widest line the panel can show, not this frame's widest, so the scale holds as the lines change.
		const int width = std::max(measure.width(), kPanelColumns * 8);
		int scale = text_scale();
		while (scale > 1 && ((width + 2) * scale > extent.cx || (measure.height() + 2) * scale > extent.cy)) --scale;

		const int x = std::max(scale, (extent.cx - measure.width() * scale) / 2);
		const int y = std::max(scale, (extent.cy - measure.height() * scale) / 2);
		panel_writer draw(target, x, y, extent.cx, extent.cy, scale);
		emit_debug_lines(draw, state, fps, pc_label, stop);
		return scale;
	}

	// The debug panel is a picture of its own, the panel's size, drawn again with each frame and each layout.
	void draw_panel(ui::surface_element& panel, ui::frame& frame)
	{
		if (!panel.is_visible()) return;
		const auto extent = panel.bounds.extent();
		if (extent.cx <= 0 || extent.cy <= 0) return;
		if (!g_panel_picture || g_panel_picture->dimensions() != extent)
		{
			g_panel_picture = std::make_shared<core::surface>();
			g_panel_picture->alloc(extent, core::pixel_format::bgrx8);
		}

		for (int y = 0; y < extent.cy; ++y)
			std::fill_n(reinterpret_cast<uint32_t*>(g_panel_picture->pixels_line(y)), extent.cx, lib64::palette[6]);
		draw_debug_panel(*g_panel_picture, g_frames[g_frame_read].debug);
		panel.present(g_panel_picture, frame);
	}

	// -----------------------------------------------------------------------
	// Advanced debugger workbench (native libdesktop controls, 6502 source /
	// disassembly view, live 64 KiB hex viewer, sprite/VIC/CIA/SID inspector,
	// traps/stack/trace view, and C64 picture raster & sprite overlays).
	// -----------------------------------------------------------------------

	void ui_step_into();
	void ui_step_over();
	void ui_step_out();
	void ui_step_frame();
	void ui_reload_source();
	void set_debug_mode(debug_mode mode);
	void cycle_debug_mode();
	void toggle_breakpoint_at_ui(uint16_t addr);
	std::string extract_operand_symbol(const lib64::disassembly_line& line, const debug_symbols& syms);
	std::string watch_kind_text(uint8_t kind);

	class debug_view_theme final : public ui::view_theme
	{
	public:
		debug_view_theme()
		{
			window_background = core::rgba(22, 25, 31);
			tool_background = core::rgba(30, 34, 42);
			header_background = core::rgba(34, 38, 48);
			text = core::rgba(232, 236, 244);
			dim_text = core::rgba(140, 148, 165);
			group_text = core::rgba(245, 200, 90);
			line = core::rgba(46, 52, 66);
		}

		core::color32 style_color(const ui::text_style s) const override
		{
			switch (s)
			{
			case ui::text_style::normal_bkgnd: return window_background;
			case ui::text_style::normal_text: return text;
			case ui::text_style::sel_margin: return core::rgba(26, 30, 38);
			case ui::text_style::code_keyword: return core::rgba(104, 178, 255);      // 6502 mnemonics
			case ui::text_style::code_preprocessor: return core::rgba(197, 134, 245); // directives
			case ui::text_style::code_comment: return core::rgba(106, 168, 102);      // ; comments
			case ui::text_style::code_number: return core::rgba(165, 224, 175);       // $hex, %bin, #imm
			case ui::text_style::code_string: return core::rgba(224, 158, 118);       // "strings"
			case ui::text_style::code_function: return core::rgba(250, 214, 112);     // labels & active PC
			case ui::text_style::code_escape: return core::rgba(245, 96, 96);         // breakpoint marker
			case ui::text_style::code_type: return core::rgba(128, 140, 162);         // gutter addresses
			default: return ui::view_theme::style_color(s);
			}
		}
	};

	const debug_view_theme& debugger_theme()
	{
		static const debug_view_theme theme;
		return theme;
	}

	bool is_6502_mnemonic(const std::string_view word)
	{
		if (word.size() != 3) return false;
		const std::string u = upper_ascii(word);
		static constexpr std::string_view kOps[] = {
			"ADC", "AND", "ASL", "BCC", "BCS", "BEQ", "BIT", "BMI", "BNE", "BPL", "BRK", "BVC", "BVS", "CLC",
			"CLD", "CLI", "CLV", "CMP", "CPX", "CPY", "DEC", "DEX", "DEY", "EOR", "INC", "INX", "INY", "JMP",
			"JSR", "LDA", "LDX", "LDY", "LSR", "NOP", "ORA", "PHA", "PHP", "PLA", "PLP", "ROL", "ROR", "RTI",
			"RTS", "SBC", "SEC", "SED", "SEI", "STA", "STX", "STY", "TAX", "TAY", "TSX", "TXA", "TXS", "TYA",
		};
		for (const auto op : kOps)
			if (u == op) return true;
		return false;
	}

	bool is_6502_directive(std::string_view word)
	{
		if (!word.empty() && (word.front() == '.' || word.front() == '!')) word.remove_prefix(1);
		const std::string u = upper_ascii(word);
		return u == "ORG" || u == "EQU" || u == "BYTE" || u == "BYT" || u == "DB" || u == "DFB" || u == "WORD" ||
		       u == "DW" || u == "TEXT" || u == "ASC" || u == "ASCII" || u == "ASCIIZ" || u == "FILL" || u == "DS" ||
		       u == "RES" || u == "INCLUDE" || u == "INCBIN" || u == "BINARY";
	}

	// Syntax highlighter for the Code tab (supports both annotated .asm source and disassembly with gutter).
	uint32_t highlight_6502(const uint32_t, const std::string_view line, const std::span<ui::text_block> buf,
	                        int& count)
	{
		count = 0;
		const auto push = [&](const size_t pos, const ui::text_style style)
		{
			if (static_cast<size_t>(count) < buf.size())
				buf[static_cast<size_t>(count++)] = {static_cast<int>(pos), style};
		};
		if (line.empty()) return 0;

		size_t i = 0;
		// Gutter prefix: "[*| ][>| ] $XXXX LLLL | " or "[*| ][>| ]$XXXX  XX XX XX  "
		const bool active_pc = (line.size() >= 2 && line[1] == '>') || line[0] == '>';
		if (line[0] == '*')
		{
			push(0, ui::text_style::code_escape);
			i = 1;
		}
		const size_t bar = line.find('|');
		if (bar != std::string_view::npos && bar < 24)
		{
			push(i, active_pc ? ui::text_style::code_function : ui::text_style::code_type);
			i = bar + 1;
			if (active_pc)
			{
				// Keep the entire active PC line bright gold so the stopped instruction stands out immediately.
				push(i, ui::text_style::code_function);
				return 0;
			}
			push(i, ui::text_style::normal_text);
		}
		else if (active_pc)
		{
			push(i, ui::text_style::code_function);
			if (i < line.size()) ++i;
			push(i, ui::text_style::normal_text);
		}

		while (i < line.size())
		{
			const char c = line[i];
			if (c == ';')
			{
				push(i, ui::text_style::code_comment);
				return 0;
			}
			if (c == '"')
			{
				push(i, ui::text_style::code_string);
				++i;
				while (i < line.size() && line[i] != '"') ++i;
				if (i < line.size()) ++i;
				push(i, ui::text_style::normal_text);
				continue;
			}
			if (c == '#' || c == '$' || c == '%' || std::isdigit(static_cast<unsigned char>(c)))
			{
				push(i, ui::text_style::code_number);
				++i;
				while (i < line.size() && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '$' ||
				                           line[i] == '%' || line[i] == '<' || line[i] == '>' || line[i] == '_'))
					++i;
				push(i, ui::text_style::normal_text);
				continue;
			}
			if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '!')
			{
				const size_t start = i++;
				while (i < line.size() && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_')) ++i;
				const std::string_view word = line.substr(start, i - start);
				if (i < line.size() && line[i] == ':')
				{
					++i;
					push(start, ui::text_style::code_function);
					push(i, ui::text_style::normal_text);
				}
				else if (is_6502_mnemonic(word))
				{
					push(start, ui::text_style::code_keyword);
					push(i, ui::text_style::normal_text);
				}
				else if (is_6502_directive(word))
				{
					push(start, ui::text_style::code_preprocessor);
					push(i, ui::text_style::normal_text);
				}
				continue;
			}
			++i;
		}
		return 0;
	}

	// Read-only monospace document view for Code and Traps/Trace tabs.
	class debug_doc_view final : public ui::read_only_doc_view
	{
	public:
		std::function<void(int line_index)> on_line_click;

		debug_doc_view() : ui::read_only_doc_view(debugger_theme())
		{
			_sel_margin = false;
			_word_wrap = false;
			traits.focus_on_click = false;
		}
		render::font_face body_font() const override { return render::font_face::code; }
		// NOLINTNEXTLINE(bugprone-parent-virtual-call): restore doc_view horizontal scrolling disabled by read_only_doc_view
		void recalc_horz_scrollbar() override { doc_view::recalc_horz_scrollbar(); }

		void show(const std::string_view value, ui::highlight_fn highlight, const int reveal_line = -1)
		{
			const int prev_scroll = scroll_line();
			auto buf = std::make_shared<ui::text_buffer>(default_view_host());
			buf->set_text(value);
			buf->read_only(true);
			set_buffer(buf, std::move(highlight));
			doc_view::layout();
			recalc_vert_scrollbar();
			if (reveal_line >= 0)
			{
				const int visible = std::max(10, _screen_lines);
				const int target = std::max(0, reveal_line - visible / 3);
				scroll_to_line(target);
			}
			else if (prev_scroll > 0)
			{
				scroll_to_line(prev_scroll);
			}
		}

		bool on_event(const ui::control_event& event) override
		{
			if (on_line_click)
			{
				if (const auto* pd = std::get_if<ui::pointer_down_event>(&event);
				    pd && pd->button == platform::pointer_button::left)
				{
					const auto loc = text_at(pd->loc);
					if (loc.y >= 0) on_line_click(loc.y);
				}
			}
			return ui::read_only_doc_view::on_event(event);
		}
	};

	class byte_rows final : public ui::text_buffer
	{
	public:
		using text_buffer::text_buffer;

		void rows(const std::span<const uint8_t> bytes)
		{
			_lines.clear();
			for (size_t at = 0; at < bytes.size(); at += ui::hex_view::bytes_per_line)
			{
				const size_t n = std::min(bytes.size() - at, static_cast<size_t>(ui::hex_view::bytes_per_line));
				append_line({reinterpret_cast<const char*>(bytes.data() + at), n});
			}
			if (_lines.empty()) append_line({});
			read_only(true);
		}
	};

	class debug_hex_view final : public ui::hex_view
	{
	public:
		debug_hex_view() : ui::hex_view(default_view_host(), debugger_theme()) { traits.focus_on_click = false; }
		render::font_face body_font() const override { return render::font_face::code; }

		void show(const std::span<const uint8_t> bytes, const int jump_row = -1)
		{
			const int prev_scroll = scroll_line();
			auto buf = std::make_shared<byte_rows>(default_view_host());
			buf->rows(bytes);
			set_buffer(buf, {});
			if (jump_row >= 0) scroll_to_line(jump_row);
			else if (prev_scroll > 0) scroll_to_line(prev_scroll);
		}
	};

	void draw_badge(render::draw_context& dc, const core::recti rect, const std::string_view label,
	                const core::color fill, const core::color ink,
	                const render::font_face face = render::font_face::code)
	{
		if (rect.is_empty()) return;
		dc.draw_rounded_rect(rect, fill, std::max(2, dc.padding1 / 2));
		dc.draw_text(label, rect, face, render::text_style::single_line_center, ink, core::color{0, 0, 0, 0});
	}

	// Compact native-font telemetry dashboard at the top of the Advanced debugger pane.
	void draw_telemetry_card(render::draw_context& dc, const core::recti bounds)
	{
		if (bounds.is_empty()) return;
		const core::color bg = core::color(core::rgba(28, 32, 40));
		const core::color border = core::color(core::rgba(52, 58, 74));
		const core::color ink = core::color(core::rgba(232, 236, 244));
		const core::color dim = core::color(core::rgba(148, 158, 178));
		const core::color accent = core::color(core::rgba(74, 144, 236));
		const core::color clear{0, 0, 0, 0};

		dc.draw_rounded_rect(bounds, bg, std::max(3, dc.padding1));
		dc.draw_border(bounds, bounds, border, border);

		lib64::debug_snapshot state{};
		lib64::debug_event stop{};
		std::string pc_sym;
		std::optional<debug_symbols::loc_info> pc_loc;
		std::string irq_sym;
		std::string hw_irq_sym;
		const char* sid_name = "6581";
		{
			std::lock_guard lock(g_machine_mutex);
			state = g_machine.capture_debug();
			stop = g_last_stop;
			pc_sym = g_symbols.format_symbol(state.pc);
			pc_loc = g_symbols.locate(state.pc);
			irq_sym = g_symbols.format_symbol(state.irq_vector);
			hw_irq_sym = g_symbols.format_symbol(state.hw_irq_vector);
			sid_name = g_sid_model == lib64::sid_model::mos8580 ? "8580" : "6581";
		}

		const int pad = std::max(6, dc.padding2);
		const int row_h = std::max(18, dc.text_line_height(render::font_face::code) + 4);
		int y = bounds.top + pad;
		const int x0 = bounds.left + pad;
		const int x1 = bounds.right - pad;

		// Row 1: Status pill + symbol & source file:line.
		std::string pill_text;
		core::color pill_fill = core::color(core::rgba(46, 128, 78));
		if (state.halted)
		{
			pill_text = "HALTED (JAM)";
			pill_fill = core::color(core::rgba(186, 54, 54));
		}
		else if (g_paused.load() && stop.stopped())
		{
			if (stop.reason == lib64::stop_reason::breakpoint) pill_text = std::format("BREAKPOINT #{}", stop.id);
			else if (stop.reason == lib64::stop_reason::watchpoint)
				pill_text = std::format("WATCH ${:04X} {:02X}->{:02X}", stop.address, stop.old_value, stop.new_value);
			else if (stop.reason == lib64::stop_reason::brk) pill_text = "BRK TRAP";
			else if (stop.reason == lib64::stop_reason::raster) pill_text = std::format("RASTER {}", stop.raster);
			else pill_text = "PAUSED";
			pill_fill = stop.reason == lib64::stop_reason::watchpoint ? core::color(core::rgba(188, 86, 52))
			                                                          : core::color(core::rgba(184, 124, 34));
		}
		else if (g_paused.load())
		{
			pill_text = "PAUSED";
			pill_fill = core::color(core::rgba(58, 96, 168));
		}
		else
		{
			const int fps = emulated_fps();
			pill_text = std::format("RUNNING {} FPS", std::max(0, fps));
		}

		const int pill_w = dc.measure_text(pill_text, render::font_face::code, render::text_style::single_line, 400)
		                       .cx +
		                   pad * 2;
		draw_badge(dc, {x0, y, std::min(x1, x0 + pill_w), y + row_h - 2}, pill_text, pill_fill,
		           core::color(core::rgba(255, 255, 255)));

		std::string loc_str;
		if (!pc_sym.empty()) loc_str = pc_sym;
		if (pc_loc) loc_str += (loc_str.empty() ? "" : "  ") + std::format("{}:{}", pc_loc->file, pc_loc->line);
		if (!loc_str.empty())
		{
			dc.draw_text(loc_str, {x0 + pill_w + pad, y, x1, y + row_h}, render::font_face::code,
			             render::text_style::single_line, core::color(core::rgba(250, 214, 112)), clear);
		}
		y += row_h + 2;

		// Row 2: CPU registers + NV-BDIZC flag pills.
		const std::string regs_str = std::format("PC ${:04X}  A ${:02X}  X ${:02X}  Y ${:02X}  SP ${:02X}", state.pc,
		                                         state.a, state.x, state.y, state.sp);
		const int regs_w = dc.measure_text(regs_str, render::font_face::code, render::text_style::single_line, 600).cx;
		dc.draw_text(regs_str, {x0, y, std::min(x1, x0 + regs_w + pad), y + row_h}, render::font_face::code,
		             render::text_style::single_line, ink, clear);

		static constexpr char kFlags[] = "NV-BDIZC";
		const int bw = std::max(14,
		                        dc.measure_text("W", render::font_face::code, render::text_style::single_line, 40).cx +
		                            6);
		int fx = x1 - 8 * (bw + 2);
		if (fx > x0 + regs_w + pad)
		{
			for (int i = 0; i < 8; ++i)
			{
				const bool set = (state.status & (0x80 >> i)) != 0;
				const char ch[2] = {kFlags[i], 0};
				draw_badge(dc, {fx, y + 1, fx + bw, y + row_h - 3}, ch,
				           set ? accent : core::color(core::rgba(40, 45, 56)),
				           set ? core::color(core::rgba(255, 255, 255)) : dim);
				fx += bw + 2;
			}
		}
		y += row_h + 2;

		// Row 3: Banking port $01 + active IRQ vector.
		const std::string bank_str = std::format("$01 ${:02X} [{}{}{}{}{}]  IRQ ${:04X}{}  HW ${:04X}{}", state.port,
		                                         state.basic_on ? "BAS " : "", state.kernal_on ? "KER " : "",
		                                         state.io_on ? "I/O " : "", state.char_on ? "CHR " : "",
		                                         state.cart_inserted ? "CRT" : "", state.irq_vector,
		                                         irq_sym.empty() ? "" : "(" + irq_sym + ")", state.hw_irq_vector,
		                                         hw_irq_sym.empty() ? "" : "(" + hw_irq_sym + ")");
		dc.draw_text(bank_str, {x0, y, x1, y + row_h}, render::font_face::code, render::text_style::single_line, dim,
		             clear);
		y += row_h + 1;

		// Row 4: VIC-II / CIA / SID compact telemetry line (fits even for 9-char "MC BITMAP").
		const std::string hw_str = std::format("VIC {} R:{:03}/{:03} ${:04X}/${:04X} SPR:${:02X} CIA1:{:04X}{} SID:{}",
		                                       state.mode, state.raster, state.raster_compare, state.screen_base,
		                                       state.char_base, state.sprite_enable, state.timer[0],
		                                       state.timer_running[0] ? '>' : '.', sid_name);
		dc.draw_text(hw_str, {x0, y, x1, std::min(bounds.bottom - 2, y + row_h)}, render::font_face::code,
		             render::text_style::single_line, dim, clear);
	}

	// Tab 2 canvas: all 8 hardware sprites, VIC-II registers & colour palette, CIA timers, and SID voices/meters.
	void draw_sprites_vic_card(render::draw_context& dc, const core::recti bounds)
	{
		if (bounds.is_empty()) return;
		const core::color bg = core::color(core::rgba(22, 25, 31));
		const core::color card_bg = core::color(core::rgba(28, 32, 40));
		const core::color border = core::color(core::rgba(50, 56, 70));
		const core::color head = core::color(core::rgba(116, 178, 255));
		const core::color ink = core::color(core::rgba(232, 236, 244));
		const core::color dim = core::color(core::rgba(136, 146, 166));
		const core::color clear{0, 0, 0, 0};

		dc.draw_rect(bounds, bg);

		lib64::debug_snapshot state{};
		const char* sid_name = "6581";
		{
			std::lock_guard lock(g_machine_mutex);
			state = g_machine.capture_debug();
			sid_name = g_sid_model == lib64::sid_model::mos8580 ? "8580" : "6581";
		}

		const int pad = std::max(6, dc.padding1 + 2);
		const int row_h = std::max(15, dc.text_line_height(render::font_face::code) + 1);
		const int x0 = bounds.left + pad;
		const int x1 = bounds.right - pad;
		int y = bounds.top + pad;

		// --- Hardware Sprites card ---
		const int spr_card_h = 10 + row_h * 10;
		const core::recti spr_card{x0, y, x1, std::min(bounds.bottom - pad, y + spr_card_h)};
		dc.draw_rounded_rect(spr_card, card_bg, std::max(3, dc.padding1));
		dc.draw_border(spr_card, spr_card, border, border);

		int cy = spr_card.top + 6;
		const int cx = spr_card.left + pad;
		const int cr = spr_card.right - pad;
		dc.draw_text("HARDWARE SPRITES (0-7)", {cx, cy, cr, cy + row_h}, render::font_face::code,
		             render::text_style::single_line, head, clear);
		cy += row_h;
		dc.draw_text(" #  EN   X    Y  PTR  ADDR  COL FLAGS       HIT", {cx, cy, cr, cy + row_h},
		             render::font_face::code, render::text_style::single_line, dim, clear);
		cy += row_h;

		for (int i = 0; i < 8 && cy + row_h <= spr_card.bottom; ++i)
		{
			const auto& sp = state.sprites[i];
			const uint8_t bit = static_cast<uint8_t>(1u << i);
			const uint16_t addr = static_cast<uint16_t>(state.vic_bank + sp.pointer * 64);
			const bool ss = (state.sprite_sprite_hit & bit) != 0;
			const bool sb = (state.sprite_bg_hit & bit) != 0;
			const std::string line = std::format(" {}  {} {:3}  {:3}  ${:02X} ${:04X}  {:2} {}{}{}{}  {}{}", i,
			                                     sp.enabled ? "ON " : "off", sp.x, sp.y, sp.pointer, addr, sp.color,
			                                     sp.multicolor ? "MC " : ".. ", sp.expand_x ? "2X " : ".. ",
			                                     sp.expand_y ? "2Y " : ".. ", sp.behind_bg ? "BG" : "FG",
			                                     ss ? "S" : ".", sb ? "B" : ".");
			dc.draw_text(line, {cx, cy, cr - 18, cy + row_h}, render::font_face::code, render::text_style::single_line,
			             sp.enabled ? ink : dim, clear);
			// Live C64 colour swatch for sprite i on the right edge.
			const core::recti swatch{cr - 14, cy + 3, cr, cy + row_h - 3};
			dc.draw_rect(swatch, vic_color(sp.color));
			dc.draw_border(swatch, swatch, border, border);
			cy += row_h;
		}
		y = spr_card.bottom + pad;

		// --- VIC-II card ---
		if (y + row_h * 5 < bounds.bottom)
		{
			const int vic_h = row_h * 5 + 12;
			const core::recti vic_card{x0, y, x1, std::min(bounds.bottom - pad, y + vic_h)};
			dc.draw_rounded_rect(vic_card, card_bg, std::max(3, dc.padding1));
			dc.draw_border(vic_card, vic_card, border, border);

			cy = vic_card.top + 6;
			dc.draw_text("VIC-II", {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line,
			             head, clear);
			cy += row_h;
			dc.draw_text(std::format("MODE {:9}  RASTER {:03}/{:03}  XSCR {}  YSCR {}", state.mode, state.raster,
			                         state.raster_compare, state.ctrl2 & 7, state.ctrl1 & 7),
			             {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line, ink,
			             clear);
			cy += row_h;
			dc.draw_text(std::format("D011:${:02X} D016:${:02X} D018:${:02X}  IRQ:${:02X}/${:02X}", state.ctrl1,
			                         state.ctrl2, state.mem_ptr, state.vic_irq_status, state.vic_irq_enable),
			             {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line, dim,
			             clear);
			cy += row_h;
			dc.draw_text(std::format("BANK:${:04X}  SCR:${:04X}  CHR:${:04X}  BMP:${:04X}", state.vic_bank,
			                         state.screen_base, state.char_base, state.bitmap_base),
			             {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line, dim,
			             clear);
			cy += row_h;

			// Colour swatches: Border, BG0..BG3, Sprite MC0..MC1.
			struct swatch_info
			{
				const char* tag;
				uint8_t col;
			};
			const swatch_info swatches[] = {
				{"BRD", state.border},       {"BG0", state.background},   {"BG1", state.bg_colors[0]},
				{"BG2", state.bg_colors[1]}, {"BG3", state.bg_colors[2]}, {"MC0", state.sprite_mc[0]},
				{"MC1", state.sprite_mc[1]},
			};
			int sx = cx;
			const int sw_step = std::max(
				62, dc.measure_text("BRD:F", render::font_face::code, render::text_style::single_line, 100).cx + 22);
			for (const auto& sw : swatches)
			{
				if (sx + sw_step - 4 > cr) break;
				dc.draw_rect({sx, cy + 2, sx + 12, cy + row_h - 2}, vic_color(sw.col));
				dc.draw_border({sx, cy + 2, sx + 12, cy + row_h - 2}, {sx, cy + 2, sx + 12, cy + row_h - 2}, border,
				               border);
				dc.draw_text(std::format("{}:{:X}", sw.tag, sw.col), {sx + 15, cy, sx + sw_step - 2, cy + row_h},
				             render::font_face::code, render::text_style::single_line, dim, clear);
				sx += sw_step;
			}
			y = vic_card.bottom + pad;
		}

		// --- CIA & SID card ---
		if (y + row_h * 3 < bounds.bottom)
		{
			const int cs_h = row_h * 7 + 10;
			const core::recti cs_card{x0, y, x1, std::min(bounds.bottom - pad, y + cs_h)};
			dc.draw_rounded_rect(cs_card, card_bg, std::max(3, dc.padding1));
			dc.draw_border(cs_card, cs_card, border, border);

			cy = cs_card.top + 6;
			dc.draw_text(std::format("CIA1 / CIA2 & SID ({})", sid_name), {cx, cy, cr, cy + row_h},
			             render::font_face::code, render::text_style::single_line, head, clear);
			cy += row_h;
			for (int c = 0; c < 2 && cy + row_h <= cs_card.bottom; ++c)
			{
				dc.draw_text(std::format("CIA{}  TA ${:04X}{}  TB ${:04X}{}  ICR ${:02X}/${:02X}", c + 1,
				                         state.timer[c * 2], state.timer_running[c * 2] ? '>' : '.',
				                         state.timer[c * 2 + 1], state.timer_running[c * 2 + 1] ? '>' : '.',
				                         state.cia_icr[c], state.cia_mask[c]),
				             {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line, dim,
				             clear);
				cy += row_h;
			}
			for (int v = 0; v < 3 && cy + row_h <= cs_card.bottom; ++v)
			{
				const uint8_t* const r = state.sid + v * 7;
				const unsigned freq = static_cast<unsigned>(r[0] | (r[1] << 8));
				const std::string vstr = std::format("SID{}  F:${:04X}  W:${:02X}  AD:${:02X}  SR:${:02X}  E:${:02X}",
				                                     v + 1, freq, r[4], r[5], r[6], state.sid_env[v]);
				const int bar_w = std::min(90, std::max(40, (cr - cx) / 5));
				dc.draw_text(vstr, {cx, cy, cr - bar_w - 8, cy + row_h}, render::font_face::code,
				             render::text_style::single_line, state.sid_env[v] > 0 ? ink : dim, clear);
				const core::recti track{cr - bar_w, cy + 4, cr, cy + row_h - 4};
				dc.draw_rect(track, core::color(core::rgba(42, 48, 60)));
				const int fill_w = static_cast<int>((static_cast<int>(state.sid_env[v]) * track.width()) / 255);
				if (fill_w > 0)
					dc.draw_rect({track.left, track.top, track.left + fill_w, track.bottom},
					             core::color(core::rgba(82, 188, 132)));
				cy += row_h;
			}
			if (cy + row_h <= cs_card.bottom)
			{
				const unsigned cutoff = static_cast<unsigned>((state.sid[0x15] & 0x07) | (state.sid[0x16] << 3));
				dc.draw_text(std::format("VOL {:X}   FILTER ${:02X}   CUTOFF ${:04X}", state.sid[0x18] & 0x0F,
				                         state.sid[0x17], cutoff),
				             {cx, cy, cr, cy + row_h}, render::font_face::code, render::text_style::single_line, dim,
				             clear);
			}
		}
	}

	// Translucent raster-line & sprite-bounding-box overlay drawn over the C64 picture in Advanced mode.
	void draw_picture_overlay(render::draw_context& dc, const core::recti bounds)
	{
		if (bounds.is_empty() || !g_show_overlays.load() || g_debug_mode.load() != debug_mode::advanced) return;
		const lib64::debug_snapshot& state = g_frames[g_frame_read].debug;
		const double sx = static_cast<double>(bounds.width()) / kFramebufferW;
		const double sy = static_cast<double>(bounds.height()) / kFramebufferH;
		const auto map_x = [&](const double fb_x)
		{
			return bounds.left + static_cast<int>(std::lround(fb_x * sx));
		};
		const auto map_y = [&](const double fb_y)
		{
			return bounds.top + static_cast<int>(std::lround(fb_y * sy));
		};

		// 1. Raster-compare ($D012) IRQ split line (amber), when raster IRQ is enabled.
		if ((state.vic_irq_enable & 0x01) != 0)
		{
			const int cy = static_cast<int>(state.raster_compare) - lib64::first_visible_raster;
			if (cy >= 0 && cy < kFramebufferH)
			{
				const int py = map_y(cy);
				const core::color amber = core::color(core::rgba(255, 190, 50, 210));
				dc.draw_rect({bounds.left, py, bounds.right, py + std::max(1, static_cast<int>(sy / 2))}, amber);
				const std::string tag = std::format("IRQ {}", state.raster_compare);
				const int tw = dc.measure_text(tag, render::font_face::code, render::text_style::single_line, 120).cx +
				               8;
				const int th = std::max(14, dc.text_line_height(render::font_face::code));
				draw_badge(dc, {bounds.right - tw - 4, std::max(bounds.top, py - th), bounds.right - 4, py}, tag,
				           core::color(core::rgba(140, 92, 12, 220)), core::color(core::rgba(255, 240, 190)));
			}
		}

		// 2. Current raster beam line (cyan).
		{
			const int cy = static_cast<int>(state.raster) - lib64::first_visible_raster;
			if (cy >= 0 && cy < kFramebufferH)
			{
				const int py = map_y(cy);
				const core::color cyan = core::color(core::rgba(80, 225, 255, 200));
				dc.draw_rect({bounds.left, py, bounds.right, py + std::max(1, static_cast<int>(sy / 2))}, cyan);
				const std::string tag = std::format("R {}", state.raster);
				const int tw = dc.measure_text(tag, render::font_face::code, render::text_style::single_line, 100).cx +
				               8;
				const int th = std::max(14, dc.text_line_height(render::font_face::code));
				draw_badge(dc, {bounds.left + 4, std::max(bounds.top, py - th), bounds.left + 4 + tw, py}, tag,
				           core::color(core::rgba(14, 96, 124, 220)), core::color(core::rgba(215, 248, 255)));
			}
		}

		// 3. Enabled hardware sprite bounding boxes.
		for (int i = 0; i < 8; ++i)
		{
			const auto& sp = state.sprites[i];
			if (!sp.enabled) continue;
			int vic_x = static_cast<int>(sp.x);
			if (vic_x >= 0x1F8) continue;
			if (vic_x >= 0x1F8 - 48) vic_x -= 0x1F8;
			const int fb_x = vic_x + 8; // vic_x - 24 + BORDER_X (32)
			const int fb_y = static_cast<int>(sp.y) + 1 - lib64::first_visible_raster;
			const int fb_w = sp.expand_x ? 48 : 24;
			const int fb_h = sp.expand_y ? 42 : 21;
			const core::recti box{map_x(fb_x), map_y(fb_y), map_x(fb_x + fb_w), map_y(fb_y + fb_h)};
			const core::recti clipped = box.intersection(bounds);
			if (clipped.is_empty()) continue;

			const core::color box_col = core::color(core::rgba(255, 110, 200, 200));
			dc.draw_border(clipped, clipped, box_col, box_col);
			const std::string full_tag = std::format("#{} ${:02X}", i, sp.pointer);
			const std::string short_tag = std::format("#{}", i);
			const int full_tw = dc.measure_text(full_tag, render::font_face::code, render::text_style::single_line, 100)
			                        .cx +
			                    6;
			const int short_tw =
				dc.measure_text(short_tag, render::font_face::code, render::text_style::single_line, 40).cx + 4;
			const bool use_full = clipped.width() >= full_tw + 4;
			const std::string& tag = use_full ? full_tag : short_tag;
			const int tw = use_full ? full_tw : short_tw;
			const int th = std::max(12, dc.text_line_height(render::font_face::code) - 3);
			const bool fits_inside = clipped.width() >= tw + 2 && clipped.height() >= th + 2;
			const core::recti badge = fits_inside ? core::recti{clipped.left + 1, clipped.top + 1,
			                                                    clipped.left + 1 + tw, clipped.top + 1 + th}
			                                      : core::recti{clipped.left, std::max(bounds.top, clipped.top - th),
			                                                    clipped.left + tw, clipped.top};
			draw_badge(dc, badge, tag, core::color(core::rgba(120, 24, 88, 195)),
			           core::color(core::rgba(255, 225, 245)));
		}
	}

	// Native libdesktop Advanced Debugger workbench pane.
	class advanced_debug_panel final : public ui::elements
	{
	public:
		advanced_debug_panel()
		{
			// Debugger buttons act on click without stealing keyboard focus from the emulated C64.
			const auto nf = [](ui::button_ptr b)
			{
				if (b) b->traits.focus_on_click = false;
				return b;
			};

			_toolbar = add_owned(
				ui::row({.align = ui::flex_align::center, .wrap = true, .gap = 4, .padding = 6},
			            ui::bind(_pause_btn, nf(ui::push_button("Pause", [] { toggle_pause(); }))),
			            nf(ui::push_button("Step", [] { ui_step_into(); })),
			            nf(ui::push_button("Over", [] { ui_step_over(); })),
			            nf(ui::push_button("Out", [] { ui_step_out(); })),
			            nf(ui::push_button("+Frame", [] { ui_step_frame(); })),
			            nf(ui::push_button("Reload", [] { ui_reload_source(); })),
			            ui::bind(_overlay_chk, nf(ui::checkbox("Overlays", g_show_overlays.load(), [](const bool on)
			{
				g_show_overlays.store(on);
				if (auto* const w = app_window())
				{
					w->layout();
					w->invalidate();
				}
			})))));

			_telemetry = add_owned(std::make_unique<ui::canvas_element>(
				[](render::draw_context& dc, const core::recti b) { draw_telemetry_card(dc, b); }));

			// Tab 0: Code (Source or Symbol-Annotated Disassembly, click line to toggle breakpoint).
			auto code_view = std::make_unique<debug_doc_view>();
			_code_view = code_view.get();
			_code_view->on_line_click = [this](const int line_idx)
			{
				if (line_idx >= 0 && static_cast<size_t>(line_idx) < _code_line_addrs.size() &&
				    _code_line_addrs[static_cast<size_t>(line_idx)])
				{
					toggle_breakpoint_at_ui(*_code_line_addrs[static_cast<size_t>(line_idx)]);
				}
			};
			auto code_page = ui::column({.gap = 4, .padding = 4},
			                            ui::row({.align = ui::flex_align::center, .gap = 4},
			                                    nf(ui::push_button("Source",
			                                                       [this]
			{
				_show_source = true;
				_force_scroll_pc = true;
				refresh(true);
			})),
			                                    nf(ui::push_button("Disasm",
			                                                       [this]
			{
				_show_source = false;
				_force_scroll_pc = true;
				refresh(true);
			})),
			                                    nf(ui::push_button("Follow PC",
			                                                       [this]
			{
				_force_scroll_pc = true;
				refresh(true);
			})),
			                                    ui::label("Click a line to toggle breakpoint")),
			                            ui::grow(std::move(code_view)));

			// Tab 1: Live 64 KiB Memory hex viewer with quick-jump buttons.
			auto hex_view = std::make_unique<debug_hex_view>();
			_hex_view = hex_view.get();
			auto mem_page = ui::column({.gap = 4, .padding = 4},
			                           ui::row({.align = ui::flex_align::center, .wrap = true, .gap = 4},
			                                   nf(ui::push_button("ZP", [this] { jump_memory(0x0000); })),
			                                   nf(ui::push_button("Stack", [this] { jump_memory(0x0100); })),
			                                   nf(ui::push_button("Screen", [this] { jump_memory_screen(); })),
			                                   nf(ui::push_button("Code", [this] { jump_memory_code(); })),
			                                   nf(ui::push_button("VIC", [this] { jump_memory(0xD000); })),
			                                   nf(ui::push_button("Color", [this] { jump_memory(0xD800); })),
			                                   ui::bind(_raw_ram_chk, nf(ui::checkbox("Raw RAM", false,
			                                                                          [this](const bool raw)
			{
				_raw_ram = raw;
				refresh(true);
			})))),
			                           ui::grow(std::move(hex_view)));

			// Tab 2: Hardware Sprites, VIC-II, CIA & SID inspector.
			auto sprites_page = std::make_unique<ui::canvas_element>([](render::draw_context& dc, const core::recti b)
			{ draw_sprites_vic_card(dc, b); });

			// Tab 3: Breakpoints, Watchpoints, Stack & Trace flight recorder.
			auto traps_view = std::make_unique<debug_doc_view>();
			_traps_view = traps_view.get();
			auto traps_page = ui::column({.gap = 4, .padding = 4},
			                             ui::row({.align = ui::flex_align::center, .gap = 6},
			                                     ui::bind(_trace_chk, nf(ui::checkbox("Trace", false,
			                                                                          [this](const bool on)
			{
				{
					std::lock_guard lock(g_machine_mutex);
					g_machine.set_trace_enabled(on, 256);
				}
				refresh(true);
			}))),
			                                     ui::bind(_brk_chk, nf(ui::checkbox("Break on BRK", false,
			                                                                        [this](const bool on)
			{
				{
					std::lock_guard lock(g_machine_mutex);
					g_machine.set_break_on_brk(on);
				}
				refresh(true);
			}))),
			                                     nf(ui::push_button("Clear Traps",
			                                                        [this]
			{
				{
					std::lock_guard lock(g_machine_mutex);
					g_machine.clear_breakpoints();
					g_machine.clear_watchpoints();
					g_symbolic_bps.clear();
					g_symbolic_wps.clear();
					g_last_stop = {};
				}
				refresh(true);
			}))),
			                             ui::grow(std::move(traps_view)));

			ui::tab_styles tstyles;
			tstyles.look = ui::tab_look::strip;
			tstyles.takes_keyboard = false;
			_tabs = add_owned(ui::tabs({{"Code", std::move(code_page)},
			                            {"Memory", std::move(mem_page)},
			                            {"Sprites & VIC", std::move(sprites_page)},
			                            {"Traps & Trace", std::move(traps_page)}},
			                           {.selected = [this](int) { refresh(true); }}, tstyles));
		}

		void render(render::draw_context& dc, const core::pointi offset) const override
		{
			if (!is_visible() || bounds.is_empty()) return;
			dc.draw_rect(bounds.offset(offset), core::color(core::rgba(20, 22, 28)));
			ui::elements::render(dc, offset);
		}

		void layout(render::measure_context& mc, const core::recti bounds_in) override
		{
			bounds = bounds_in;
			if (!is_visible() || bounds.is_empty()) return;

			const int pad = std::max(4, core::round(6 * mc.scale_factor));
			const int w = std::max(0, bounds.width());
			const int tb_h = std::max(core::round(34 * mc.scale_factor), _toolbar->measure(mc, w).cy);
			const int tele_h = core::round(112 * mc.scale_factor);

			int y = bounds.top;
			_toolbar->layout(mc, {bounds.left, y, bounds.right, std::min(bounds.bottom, y + tb_h)});
			y += tb_h;
			_telemetry->layout(mc, {bounds.left + pad, y, bounds.right - pad, std::min(bounds.bottom, y + tele_h)});
			y += tele_h + pad;
			_tabs->layout(mc, {bounds.left + pad, y, bounds.right - pad, std::max(y, bounds.bottom - pad)});
		}

		void refresh(const bool force_heavy)
		{
			if (!is_visible()) return;
			const bool paused = g_paused.load();
			if (_pause_btn) _pause_btn->text(paused ? "Run" : "Pause");
			if (_overlay_chk) _overlay_chk->checked(g_show_overlays.load());

			const double now = core::now();
			const bool do_heavy = force_heavy || paused || (now - _last_heavy_s >= 0.25);
			if (!do_heavy) return;
			_last_heavy_s = now;

			const int tab = _tabs ? _tabs->selected() : 0;
			if (tab == 0) refresh_code();
			else if (tab == 1) refresh_memory(-1);
			else if (tab == 3) refresh_traps();

			if (auto* const w = app_window()) w->invalidate();
		}

	private:
		template <class E> E* add_owned(std::unique_ptr<E> child)
		{
			E* ptr = child.get();
			add(std::move(child));
			return ptr;
		}

		void jump_memory(const uint16_t addr)
		{
			refresh_memory(static_cast<int>(addr / ui::hex_view::bytes_per_line));
			if (auto* const w = app_window()) w->invalidate();
		}

		void jump_memory_screen()
		{
			uint16_t base = 0x0400;
			{
				std::lock_guard lock(g_machine_mutex);
				base = g_machine.capture_debug().screen_base;
			}
			jump_memory(base);
		}

		void jump_memory_code()
		{
			uint16_t addr = 0x0810;
			{
				std::lock_guard lock(g_machine_mutex);
				addr = g_machine.registers().pc;
			}
			jump_memory(addr);
		}

		void refresh_code()
		{
			if (!_code_view) return;
			std::string text;
			int reveal_line = -1;
			_code_line_addrs.clear();

			std::lock_guard lock(g_machine_mutex);
			const auto state = g_machine.capture_debug();
			const auto bps = g_machine.breakpoints();
			const auto has_bp = [&](const uint16_t addr)
			{
				for (const auto& b : bps)
					if (b.enabled && b.address == addr) return true;
				return false;
			};

			const auto pc_loc = g_symbols.locate(state.pc);
			const bool can_show_source = _show_source && pc_loc && !g_symbols.source_lines.empty();
			if (can_show_source)
			{
				const auto sit = g_symbols.source_lines.find(pc_loc->file);
				if (sit != g_symbols.source_lines.end())
				{
					// Build quick line -> first address map for this file.
					std::unordered_map<int, uint16_t> line_to_addr;
					for (const auto& sl : g_symbols.source_map)
					{
						if (sl.file == pc_loc->file) line_to_addr.try_emplace(sl.line, sl.address);
					}
					const auto& lines = sit->second;
					// Window around PC (+/- 160 lines) keeps huge 12k-line files like rat72.asm instantaneous!
					const int center = std::max(1, pc_loc->line);
					const int first_line = std::max(1, center - 160);
					const int last_line = std::min(static_cast<int>(lines.size()), center + 160);
					_code_line_addrs.reserve(static_cast<size_t>(last_line) - static_cast<size_t>(first_line) + 1);

					for (int ln = first_line; ln <= last_line; ++ln)
					{
						const auto ait = line_to_addr.find(ln);
						const bool is_pc = (ln == pc_loc->line);
						const bool is_bp = ait != line_to_addr.end() && has_bp(ait->second);
						if (is_pc) reveal_line = ln - first_line;
						_code_line_addrs.push_back(ait != line_to_addr.end() ? std::optional<uint16_t>(ait->second)
						                                                     : std::nullopt);
						if (ait != line_to_addr.end())
						{
							text += std::format("{}{} ${:04X} {:5d} | {}\n", is_bp ? '*' : ' ', is_pc ? '>' : ' ',
							                    ait->second, ln, lines[static_cast<size_t>(ln - 1)]);
						}
						else
						{
							text += std::format("        {:5d} | {}\n", ln, lines[static_cast<size_t>(ln - 1)]);
						}
					}
				}
			}

			if (text.empty())
			{
				// Symbol-annotated disassembly window (64 instructions starting slightly before PC).
				uint16_t start = state.pc;
				if (state.disassembly_count > 0) start = state.disassembly[0].address;
				uint16_t cursor = start;
				for (int i = 0; i < 64; ++i)
				{
					const auto lbl = g_symbols.exact_symbol(cursor);
					if (!lbl.empty())
					{
						_code_line_addrs.push_back(cursor);
						text += std::format("              | {}:\n", lbl);
					}
					lib64::disassembly_line dl{};
					dl.address = cursor;
					for (int b = 0; b < 3; ++b) dl.bytes[b] = g_machine.peek(static_cast<uint16_t>(cursor + b));
					dl.length = static_cast<uint8_t>(lib64::disassemble(cursor, dl.bytes, dl.text, sizeof(dl.text)));
					const bool is_pc = (cursor == state.pc);
					const bool is_bp = has_bp(cursor);
					if (is_pc) reveal_line = static_cast<int>(_code_line_addrs.size());
					_code_line_addrs.push_back(cursor);

					std::string raw;
					for (int b = 0; b < dl.length; ++b)
					{
						if (b > 0) raw += ' ';
						raw += std::format("{:02X}", dl.bytes[b]);
					}
					const auto op_sym = extract_operand_symbol(dl, g_symbols);
					const auto loc = g_symbols.locate(cursor);
					text += std::format("{}{} ${:04X} | {:8}  {:14}", is_bp ? '*' : ' ', is_pc ? '>' : ' ', cursor, raw,
					                    dl.text);
					if (!op_sym.empty()) text += "  ; " + op_sym;
					if (loc && !loc->text.empty()) text += std::format("  [{}:{}]", loc->file, loc->line);
					text += '\n';
					cursor = static_cast<uint16_t>(cursor + dl.length);
				}
			}

			const bool should_scroll = _force_scroll_pc || !_last_code_pc || *_last_code_pc != state.pc;
			_last_code_pc = state.pc;
			_force_scroll_pc = false;
			_code_view->show(text, highlight_6502, should_scroll ? reveal_line : -1);
		}

		void refresh_memory(const int jump_row)
		{
			if (!_hex_view) return;
			std::vector<uint8_t> mem(65536);
			{
				std::lock_guard lock(g_machine_mutex);
				for (uint32_t a = 0; a < 65536; ++a)
				{
					const auto addr = static_cast<uint16_t>(a);
					if (_raw_ram)
					{
						mem[a] = g_machine.peek(lib64::memory_space::ram, addr);
					}
					else if (addr >= 0xD000 && addr < 0xD400)
					{
						mem[a] = g_machine.peek(lib64::memory_space::vic, addr);
					}
					else if (addr >= 0xD400 && addr < 0xD800)
					{
						mem[a] = g_machine.peek(lib64::memory_space::sid, addr);
					}
					else if (addr >= 0xD800 && addr < 0xDC00)
					{
						mem[a] = g_machine.peek(lib64::memory_space::color, addr);
					}
					else if (addr >= 0xDC00 && addr < 0xDD00)
					{
						mem[a] = g_machine.peek(lib64::memory_space::cia1, addr);
					}
					else if (addr >= 0xDD00 && addr < 0xDE00)
					{
						mem[a] = g_machine.peek(lib64::memory_space::cia2, addr);
					}
					else
					{
						mem[a] = g_machine.peek(lib64::memory_space::cpu, addr);
					}
				}
			}
			_hex_view->show(mem, jump_row);
		}

		void refresh_traps()
		{
			if (!_traps_view) return;
			std::string text;
			{
				std::lock_guard lock(g_machine_mutex);
				if (_trace_chk) _trace_chk->checked(g_machine.trace_enabled());
				if (_brk_chk) _brk_chk->checked(g_machine.break_on_brk());

				const auto bps = g_machine.breakpoints();
				const auto wps = g_machine.watchpoints();
				const auto state = g_machine.capture_debug();
				const auto tr = g_machine.trace();

				text += std::format("; === BREAKPOINTS ({}) ===\n", bps.size());
				if (bps.empty()) text += "  (none - click a line in Code or use c64_trap)\n";
				for (const auto& b : bps)
				{
					const auto sym = g_symbols.format_symbol(b.address);
					const auto loc = g_symbols.locate(b.address);
					text += std::format("  #{:<2d} ${:04X}  {:20} hits={}", b.id, b.address, sym, b.hits);
					if (loc) text += std::format("  ; {}:{}", loc->file, loc->line);
					text += '\n';
				}

				text += std::format("\n; === WATCHPOINTS ({}) ===\n", wps.size());
				if (wps.empty()) text += "  (none)\n";
				for (const auto& w : wps)
				{
					auto sym = g_symbols.exact_symbol(w.start);
					if (sym.empty()) sym = g_symbols.format_symbol(w.start, 0x40);
					text += std::format("  #{:<2d} ${:04X}-${:04X} {:10} {:16} hits={}\n", w.id, w.start, w.end,
					                    watch_kind_text(w.kind), sym, w.hits);
				}

				// Candidate JSR call stack from $0100+SP+1..$01FF.
				const int used = 0xFF - state.sp;
				text += std::format("\n; === CALL STACK (SP=${:02X}, {} bytes) ===\n", state.sp, used);
				int frames = 0;
				for (int off = state.sp + 1; off < 0xFF; ++off)
				{
					const uint8_t lo = g_machine.peek(lib64::memory_space::ram, static_cast<uint16_t>(0x0100 + off));
					const uint8_t hi = g_machine.peek(lib64::memory_space::ram,
					                                  static_cast<uint16_t>(0x0100 + off + 1));
					const uint16_t pushed = static_cast<uint16_t>(lo | (hi << 8));
					if (pushed >= 2 && g_machine.peek(static_cast<uint16_t>(pushed - 2)) == 0x20)
					{
						const uint16_t site = static_cast<uint16_t>(pushed - 2);
						const uint16_t callee = static_cast<uint16_t>(
							g_machine.peek(static_cast<uint16_t>(pushed - 1)) | (g_machine.peek(pushed) << 8));
						const auto ssym = g_symbols.format_symbol(site);
						const auto csym = g_symbols.format_symbol(callee);
						text += std::format("  $01{:02X}: JSR ${:04X} ({})  from ${:04X} ({})\n", off, callee, csym,
						                    site, ssym);
						++frames;
					}
				}
				if (frames == 0) text += "  (no JSR frames on stack)\n";

				text += std::format("\n; === EXECUTION TRACE ({} entries, {}) ===\n", tr.size(),
				                    g_machine.trace_enabled() ? "recording" : "off");
				const size_t from = tr.size() > 32 ? tr.size() - 32 : 0;
				for (size_t i = from; i < tr.size(); ++i)
				{
					const auto& te = tr[i];
					char dis[24] = {};
					(void)lib64::disassemble(te.pc, te.bytes, dis, sizeof(dis));
					const auto sym = g_symbols.format_symbol(te.pc);
					text += std::format("  ${:04X} | {:14} A={:02X} X={:02X} Y={:02X} SP={:02X} R={:3}{}\n", te.pc, dis,
					                    te.a, te.x, te.y, te.sp, te.raster, sym.empty() ? "" : "  ; " + sym);
				}
			}
			_traps_view->show(text, highlight_6502, -1);
		}

		ui::elements* _toolbar = nullptr;
		ui::canvas_element* _telemetry = nullptr;
		ui::tab_view* _tabs = nullptr;
		ui::button* _pause_btn = nullptr;
		ui::button* _overlay_chk = nullptr;
		ui::button* _raw_ram_chk = nullptr;
		ui::button* _trace_chk = nullptr;
		ui::button* _brk_chk = nullptr;
		debug_doc_view* _code_view = nullptr;
		debug_hex_view* _hex_view = nullptr;
		debug_doc_view* _traps_view = nullptr;
		std::vector<std::optional<uint16_t>> _code_line_addrs;
		std::optional<uint16_t> _last_code_pc;
		bool _show_source = true;
		bool _force_scroll_pc = true;
		bool _raw_ram = false;
		double _last_heavy_s = 0.0;
	};

	// What the shell shows below the menu bar: the C64's picture (with optional raster/sprite overlay in Advanced mode),
	// and to its right, when in Simple or Advanced mode, the splitter and the active debugger panel.
	class screen_layout final : public ui::elements
	{
		bool _laid_out = false;

	public:
		screen_layout(std::unique_ptr<ui::surface_element> screen, ui::element_ptr overlay, ui::element_ptr splitter,
		              std::unique_ptr<ui::surface_element> panel, std::unique_ptr<advanced_debug_panel> advanced)
		{
			add(std::move(screen));
			add(std::move(overlay));
			add(std::move(splitter));
			add(std::move(panel));
			add(std::move(advanced));
		}

		// What it holds, in the order it was given them.
		ui::surface_element& screen() const { return static_cast<ui::surface_element&>(*_children[0]); }
		ui::element& overlay() const { return *_children[1]; }
		ui::element& splitter() const { return *_children[2]; }
		ui::surface_element& panel() const { return static_cast<ui::surface_element&>(*_children[3]); }
		advanced_debug_panel& advanced() const { return static_cast<advanced_debug_panel&>(*_children[4]); }

		void layout(render::measure_context& mc, const core::recti bounds_in) override
		{
			bounds = bounds_in;
			const auto old_dpi = g_dpi;
			g_dpi = std::max(96, static_cast<int>(mc.scale_factor * 96.0 + 0.5));
			if (!_laid_out)
			{
				g_panel_w = g_settings.panel_w96 > 0 ? core::mul_div(static_cast<int>(g_settings.panel_w96), g_dpi, 96)
				                                     : default_panel_width();
				g_adv_panel_w = g_settings.adv_panel_w96 > 0
				                    ? core::mul_div(static_cast<int>(g_settings.adv_panel_w96), g_dpi, 96)
				                    : default_adv_panel_width();
				g_adv_user_sized = g_settings.adv_panel_w96 > 0;
				_laid_out = true;
			}
			else if (old_dpi != g_dpi)
			{
				g_panel_w = core::mul_div(g_panel_w, g_dpi, std::max(1, old_dpi));
				g_adv_panel_w = core::mul_div(g_adv_panel_w, g_dpi, std::max(1, old_dpi));
			}

			g_client = bounds.extent();
			const debug_mode mode = g_debug_mode.load();
			if (mode == debug_mode::advanced && !g_adv_user_sized)
			{
				// Prefer giving the C64 screen a crisp 2x (768px) while keeping the Advanced workbench roomy.
				const int room_at_2x = g_client.cx - kFramebufferW * 2 - splitter_width();
				const int min_adv = core::mul_div(460, g_dpi, 96);
				const int max_adv = core::mul_div(660, g_dpi, 96);
				if (room_at_2x >= min_adv) g_adv_panel_w = std::min(room_at_2x, max_adv);
				else g_adv_panel_w = default_adv_panel_width();
			}
			const int splitter_at = splitter_x(g_client.cx);
			const bool show_simple = (mode == debug_mode::simple) && splitter_at >= 0;
			const bool show_adv = (mode == debug_mode::advanced) && splitter_at >= 0;
			const bool show_split = show_simple || show_adv;

			splitter().is_visible(show_split);
			panel().is_visible(show_simple);
			advanced().is_visible(show_adv);
			overlay().is_visible(show_adv && g_show_overlays.load());

			if (!show_split)
			{
				screen().layout(mc, bounds);
				return;
			}

			const int splitter_left = bounds.left + splitter_at;
			const int panel_left = splitter_left + splitter_width();
			const core::recti screen_rect{bounds.left, bounds.top, splitter_left, bounds.bottom};
			screen().layout(mc, screen_rect);
			if (overlay().is_visible()) overlay().layout(mc, screen_rect);
			splitter().layout(mc, {splitter_left, bounds.top, panel_left, bounds.bottom});

			const core::recti pane_rect{panel_left, bounds.top, bounds.right, bounds.bottom};
			if (show_simple)
			{
				panel().layout(mc, pane_rect);
				// The paint that follows a layout shows the panel at its new size.
				draw_panel(panel(), ui::no_frame());
			}
			else if (show_adv)
			{
				advanced().layout(mc, pane_rect);
			}
		}
	};

	// The window's content, found in the window's tree by its id: null where the window does not show it.
	screen_layout* content_of(ui::window_frame& window)
	{
		auto* const host = window.listener();
		screen_layout* found = nullptr;
		if (host)
			host->visit_elements([&found](ui::element& root, core::pointi)
			{
				ui::walk_tree(root, {}, true, [&found](ui::element& e, core::pointi, bool, bool)
				{
					if (e.id() == g_content) found = static_cast<screen_layout*>(&e);
				});
			});
		return found;
	}

	void redraw_panel()
	{
		auto* const window = app_window();
		auto* const content = window ? content_of(*window) : nullptr;
		if (!content) return;
		if (g_debug_mode.load() == debug_mode::simple) draw_panel(content->panel(), *window);
		else if (g_debug_mode.load() == debug_mode::advanced) content->advanced().refresh(true);
	}

	void set_debug_mode(const debug_mode mode)
	{
		g_debug_mode.store(mode);
		if (mode != debug_mode::play)
		{
			std::lock_guard lock(g_machine_mutex);
			capture_frame_locked();
		}
		if (auto* const window = app_window())
		{
			window->layout();
			present_frame();
			if (auto* const content = content_of(*window); content && mode == debug_mode::advanced)
				content->advanced().refresh(true);
			window->invalidate();
		}
		update_title();
	}

	void cycle_debug_mode()
	{
		switch (g_debug_mode.load())
		{
		case debug_mode::play: set_debug_mode(debug_mode::simple); break;
		case debug_mode::simple: set_debug_mode(debug_mode::advanced); break;
		case debug_mode::advanced: set_debug_mode(debug_mode::play); break;
		}
	}

	void toggle_breakpoint_at_ui(const uint16_t addr)
	{
		{
			std::lock_guard lock(g_machine_mutex);
			const auto bps = g_machine.breakpoints();
			int existing_id = 0;
			for (const auto& b : bps)
				if (b.address == addr) existing_id = b.id;
			if (existing_id != 0)
			{
				g_machine.remove_breakpoint(existing_id);
				std::erase_if(g_symbolic_bps, [existing_id](const symbolic_bp& sb) { return sb.id == existing_id; });
			}
			else
			{
				const int id = g_machine.add_breakpoint(addr);
				const auto sym = g_symbols.exact_symbol(addr);
				g_symbolic_bps.push_back({id, sym.empty() ? std::format("${:04X}", addr) : sym, false, 0});
			}
		}
		redraw_panel();
	}

	void ui_step_common(const std::function<lib64::debug_event()>& step_fn, const int add_frames = 0)
	{
		g_paused.store(true);
		{
			std::lock_guard lock(g_machine_mutex);
			apply_joystick();
			const auto ev = step_fn();
			(void)g_machine.generate_audio(g_audio_scratch);
			if (add_frames > 0) g_emu_frames.fetch_add(add_frames);
			g_last_stop = ev.stopped() ? ev : lib64::debug_event{};
			capture_frame_locked();
		}
		present_frame();
		redraw_panel();
		update_title();
	}

	void ui_step_into()
	{
		ui_step_common([] { return g_machine.step_instruction(); });
	}

	void ui_step_over()
	{
		ui_step_common([] { return g_machine.step_over(); });
	}

	void ui_step_out()
	{
		ui_step_common([] { return g_machine.step_out(); });
	}

	void ui_step_frame()
	{
		ui_step_common([] { return g_machine.exec_frame_debug(true); }, 1);
	}

	void ui_reload_source()
	{
		if (!g_last_open) return;
		const auto outcome = open_source(*g_last_open, g_paused.load() ? "pause" : "run", true);
		if (!outcome.error.empty()) report(outcome.error);
		redraw_panel();
	}

	// The newest frame the worker published is presented as the screen's picture, which the element copies into a
	// surface of its own: its texture is updated in place and only the picture is presented again, as is the debug
	// panel beside it.
	void present_frame()
	{
		auto* const window = app_window();
		auto* const content = window ? content_of(*window) : nullptr;
		if (!content) return;
		{
			std::lock_guard lock(g_frame_mutex);
			if (!g_frame_fresh) return;
			std::swap(g_frame_ready, g_frame_read);
			g_frame_fresh = false;
		}

		content->screen().present(core::packed_view(g_frames[g_frame_read].pixels.data(), kFramebufferW, kFramebufferH),
		                          *window);
		if (g_debug_mode.load() == debug_mode::simple) draw_panel(content->panel(), *window);
		else if (g_debug_mode.load() == debug_mode::advanced) content->advanced().refresh(false);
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
			const bool trap_paused = g_trap_paused_pending.exchange(false);
			if (trap_paused) update_title();
			present_frame();
			if (trap_paused) redraw_panel();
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
			if (g_paused.load()) return true;

			const bool audio = g_audio_ok.load();
			apply_joystick();
			// To the end of the frame, so the picture is a whole one after the boot's odd-length run too.
			const bool user_traps = !g_machine.breakpoints().empty() || !g_machine.watchpoints().empty() ||
			                        g_machine.break_on_brk();
			if (user_traps)
			{
				const auto ev = g_machine.exec_frame_debug(g_resume_skip_bp.exchange(false));
				if (ev.stopped())
				{
					g_last_stop = ev;
					g_paused.store(true);
					g_trap_paused_pending.store(true);
				}
			}
			else
			{
				g_machine.exec_frame();
			}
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
			if (debug_visible()) target.debug = g_machine.capture_debug();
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

	void release_held_key(const platform::key key)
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

	void release_joystick_key(const platform::key key)
	{
		uint8_t bit = 0;
		if (key == platform::key::up) bit = lib64::joystick_up;
		else if (key == platform::key::down) bit = lib64::joystick_down;
		else if (key == platform::key::left) bit = lib64::joystick_left;
		else if (key == platform::key::right) bit = lib64::joystick_right;
		else if (key == platform::key::space) bit = lib64::joystick_fire;
		if (bit) g_joystick.fetch_and(static_cast<uint8_t>(~bit));
	}

	// The id names the command to an agent's command_run, whatever its text says: its menu's path, file_open. A row
	// given a checked state is checkable, checked or not.
	ui::command_ptr make_command(const std::string_view id, const std::string_view text,
	                             std::function<void()> invoke = {}, const std::optional<bool> checked = {},
	                             const bool enabled = true, const platform::key key = platform::key::none,
	                             const uint32_t key_state = 0)
	{
		auto result = std::make_shared<ui::command>();
		result->id = id;
		result->text = text;
		result->invoke = std::move(invoke);
		result->checked = checked.value_or(false);
		result->checkable = checked.has_value();
		result->enable = enabled;
		if (key != platform::key::none) result->accelerators.push_back({key, key_state});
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
		                      "Ctrl+Shift+R: reload current source\n"
		                      "F9: pause or resume\n"
		                      "F10: step over (Ctrl: step into, Shift: +1 frame, Ctrl+Shift: step out)\n"
		                      "F11: cycle view mode (Play / Simple / Advanced)\n"
		                      "F12: about lib64",
		                      kProductName, {platform::message_box_buttons::ok, platform::message_box_icon::info});
	}

	void show_about()
	{
		platform::message_box(nullptr,
		                      "lib64\n\nA Commodore 64 emulator.\n\n"
		                      "Open or drop a .ASM, .BAS, .PRG, .P00, .T64, .CRT, .SID, .D64, .D71 or .D81 file, "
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
		const auto ctrl = platform::keyboard_accelerator_t::primary;
		auto file = std::make_shared<ui::command>();
		file->text = "&File";
		file->menu = [ctrl]
		{
			std::vector<ui::command_ptr> result;
			result.emplace_back(make_command("file_open", "&Open...", open_dialog, {}, true, platform::key::o, ctrl));
			result.emplace_back(make_command("file_eject_media", "&Eject Media", eject_media, {},
			                                 g_cart_inserted || g_disk_inserted, platform::key::e, ctrl));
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
				make_command("machine_reset", "&Reset", reset_machine, {}, true, platform::key::r, ctrl),
				make_command("machine_pause", "&Pause", toggle_pause, g_paused.load(), true, platform::key::f9),
			};
		};

		auto debug_menu = std::make_shared<ui::command>();
		debug_menu->text = "&Debug";
		debug_menu->menu = [ctrl]
		{
			const auto shift = platform::keyboard_accelerator_t::shift;
			return std::vector<ui::command_ptr>{
				make_command("debug_step_into", "Step &Into", ui_step_into, {}, true, platform::key::f10, ctrl),
				make_command("debug_step_over", "Step &Over", ui_step_over, {}, true, platform::key::f10),
				make_command("debug_step_out", "Step O&ut", ui_step_out, {}, true, platform::key::f10, ctrl | shift),
				make_command("debug_step_frame", "Step &Frame", ui_step_frame, {}, true, platform::key::f10, shift),
				nullptr,
				make_command("debug_reload", "&Reload Source", ui_reload_source, {}, g_last_open.has_value(),
			                 platform::key::r, ctrl | shift),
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
			const auto mode = g_debug_mode.load();
			return std::vector<ui::command_ptr>{
				make_command("view_play", "&Play", [] { set_debug_mode(debug_mode::play); }, mode == debug_mode::play),
				make_command("view_simple_debugger", "&Simple Debugger", [] { set_debug_mode(debug_mode::simple); },
			                 mode == debug_mode::simple),
				make_command("view_advanced_debugger", "&Advanced Debugger",
			                 [] { set_debug_mode(debug_mode::advanced); }, mode == debug_mode::advanced),
				nullptr,
				make_command("view_debug_panel", "&Cycle Debug Mode", cycle_debug_mode, debug_visible(), true,
			                 platform::key::f11),
				make_command("view_overlays", "Raster && Sprite &Overlays",
			                 []
			{
				g_show_overlays.store(!g_show_overlays.load());
				if (auto* const window = app_window())
				{
					window->layout();
					window->invalidate();
				}
			}, g_show_overlays.load(), mode == debug_mode::advanced),
			};
		};

		auto help = std::make_shared<ui::command>();
		help->text = "&Help";
		help->menu = []
		{
			return std::vector<ui::command_ptr>{
				make_command("help_keyboard", "&Keyboard...", show_keyboard_help),
				make_command("help_about", "&About...", show_about, {}, true, platform::key::f12),
			};
		};

		return {std::move(file),  std::move(machine_menu), std::move(debug_menu),
		        std::move(input), std::move(view),         std::move(help)};
	}

	std::string screen_lines();

	const char* stop_reason_name(const lib64::stop_reason r)
	{
		switch (r)
		{
		case lib64::stop_reason::breakpoint: return "breakpoint";
		case lib64::stop_reason::watchpoint: return "watchpoint";
		case lib64::stop_reason::brk: return "brk";
		case lib64::stop_reason::jam: return "jam";
		case lib64::stop_reason::raster: return "raster";
		case lib64::stop_reason::step_done: return "step_done";
		case lib64::stop_reason::cycle_limit: return "cycle_limit";
		default: return "none";
		}
	}

	std::string format_flags(const uint8_t status)
	{
		static constexpr char kNames[] = "NV-BDIZC";
		std::string out(8, '.');
		for (int i = 0; i < 8; ++i)
			if (status & (0x80 >> i)) out[static_cast<size_t>(i)] = kNames[i];
		return out;
	}

	bool parse_memory_space(const std::string_view name, lib64::memory_space& out)
	{
		if (name.empty() || core::icmp(name, "cpu") == 0) out = lib64::memory_space::cpu;
		else if (core::icmp(name, "ram") == 0) out = lib64::memory_space::ram;
		else if (core::icmp(name, "color") == 0 || core::icmp(name, "colour") == 0) out = lib64::memory_space::color;
		else if (core::icmp(name, "vic") == 0) out = lib64::memory_space::vic;
		else if (core::icmp(name, "cia1") == 0) out = lib64::memory_space::cia1;
		else if (core::icmp(name, "cia2") == 0) out = lib64::memory_space::cia2;
		else if (core::icmp(name, "sid") == 0) out = lib64::memory_space::sid;
		else return false;
		return true;
	}

	const char* memory_space_name(const lib64::memory_space space)
	{
		switch (space)
		{
		case lib64::memory_space::cpu: return "cpu";
		case lib64::memory_space::ram: return "ram";
		case lib64::memory_space::color: return "color";
		case lib64::memory_space::vic: return "vic";
		case lib64::memory_space::cia1: return "cia1";
		case lib64::memory_space::cia2: return "cia2";
		case lib64::memory_space::sid: return "sid";
		}
		return "cpu";
	}

	bool resolve_json_address(const core::mcp::value& v, const debug_symbols& syms, uint16_t& out, std::string& expr,
	                          std::string& error)
	{
		if (v.IsInt64())
		{
			const int64_t n = v.GetInt64();
			if (n < 0 || n > 0xFFFF)
			{
				error = "Address out of range ($0000-$FFFF).";
				return false;
			}
			out = static_cast<uint16_t>(n);
			expr = std::format("${:04X}", out);
			return true;
		}
		if (v.IsDouble())
		{
			const double d = v.GetDouble();
			if (d < 0.0 || d > 65535.0)
			{
				error = "Address out of range ($0000-$FFFF).";
				return false;
			}
			out = static_cast<uint16_t>(d);
			expr = std::format("${:04X}", out);
			return true;
		}
		if (v.IsString())
		{
			expr.assign(v.GetString(), v.GetStringLength());
			return syms.resolve_address(expr, out, error);
		}
		error = "Address must be an integer or a symbol/hex string.";
		return false;
	}

	bool resolve_arg_address(const core::mcp::call& call, const std::string_view key, const debug_symbols& syms,
	                         uint16_t& out, std::string& expr, std::string& error)
	{
		const auto& args = call.arguments();
		const std::string key_str(key);
		if (!args.HasMember(key_str.c_str()))
		{
			error = "Missing required argument '" + key_str + "'.";
			return false;
		}
		return resolve_json_address(args[key_str.c_str()], syms, out, expr, error);
	}

	std::string extract_operand_symbol(const lib64::disassembly_line& line, const debug_symbols& syms)
	{
		const std::string_view text(line.text);
		const size_t dollar = text.find('$');
		if (dollar == std::string_view::npos) return {};
		// Do not resolve immediate literals (#$XX) as memory addresses.
		if (dollar > 0 && text[dollar - 1] == '#') return {};
		size_t end = dollar + 1;
		while (end < text.size() && std::isxdigit(static_cast<unsigned char>(text[end]))) ++end;
		const size_t digits = end - (dollar + 1);
		if (digits != 2 && digits != 4) return {};
		unsigned int addr = 0;
		const auto res = std::from_chars(text.data() + dollar + 1, text.data() + end, addr, 16);
		if (res.ec != std::errc{} || addr > 0xFFFF) return {};
		auto exact = syms.exact_symbol(static_cast<uint16_t>(addr));
		if (!exact.empty()) return exact;
		if (digits == 4) return syms.format_symbol(static_cast<uint16_t>(addr), 0x40);
		return {};
	}

	std::string write_stop_event(core::json::writer& json, const lib64::debug_event& ev, const debug_symbols& syms)
	{
		const auto pc_sym = syms.format_symbol(ev.pc);
		const auto loc = syms.locate(ev.pc);
		json.object()
			.text("reason", stop_reason_name(ev.reason))
			.integer("id", ev.id)
			.integer("pc", ev.pc)
			.text("pc_hex", std::format("${:04X}", ev.pc))
			.integer("raster", ev.raster)
			.integer("cycles", ev.cycles);
		if (!pc_sym.empty()) json.text("symbol", pc_sym);
		if (loc)
		{
			if (!loc->file.empty()) json.text("file", loc->file);
			json.integer("line", loc->line);
			if (!loc->text.empty()) json.text("source_line", loc->text);
		}
		std::string summary = std::format("Stopped ({}) at ${:04X}", stop_reason_name(ev.reason), ev.pc);
		if (!pc_sym.empty()) summary += " (" + pc_sym + ")";
		if (loc) summary += std::format(" [{}:{}]", loc->file, loc->line);

		if (ev.reason == lib64::stop_reason::watchpoint)
		{
			const auto addr_sym = syms.format_symbol(ev.address, 0x40);
			json.integer("address", ev.address)
				.text("address_hex", std::format("${:04X}", ev.address))
				.boolean("is_write", ev.is_write)
				.integer("old_value", ev.old_value)
				.integer("new_value", ev.new_value);
			if (!addr_sym.empty()) json.text("address_symbol", addr_sym);
			summary += ev.is_write
			               ? std::format(" wrote ${:04X}: ${:02X} -> ${:02X}", ev.address, ev.old_value, ev.new_value)
			               : std::format(" read ${:04X}: ${:02X}", ev.address, ev.new_value);
			if (!addr_sym.empty()) summary += " (" + addr_sym + ")";
		}
		json.end_object();
		return summary;
	}

	uint8_t parse_joystick_array(const core::mcp::value& arr)
	{
		uint8_t bits = 0;
		if (!arr.IsArray()) return 0;
		for (const auto& d : arr.GetArray())
		{
			if (!d.IsString()) continue;
			const std::string_view dir(d.GetString(), d.GetStringLength());
			if (dir == "up") bits |= lib64::joystick_up;
			else if (dir == "down") bits |= lib64::joystick_down;
			else if (dir == "left") bits |= lib64::joystick_left;
			else if (dir == "right") bits |= lib64::joystick_right;
			else if (dir == "fire") bits |= lib64::joystick_fire;
		}
		return bits;
	}

	std::optional<lib64::key> parse_c64_key_name(const std::string_view name)
	{
		if (name.size() == 1)
			return lib64::key_for_character(static_cast<char32_t>(static_cast<unsigned char>(name[0])));
		using enum lib64::key;
		if (core::icmp(name, "run_stop") == 0 || core::icmp(name, "runstop") == 0 || core::icmp(name, "esc") == 0 ||
		    core::icmp(name, "escape") == 0)
			return run_stop;
		if (core::icmp(name, "return") == 0 || core::icmp(name, "enter") == 0) return return_;
		if (core::icmp(name, "space") == 0) return space;
		if (core::icmp(name, "del") == 0 || core::icmp(name, "backspace") == 0 || core::icmp(name, "inst_del") == 0)
			return inst_del;
		if (core::icmp(name, "home") == 0 || core::icmp(name, "clr_home") == 0) return clr_home;
		if (core::icmp(name, "ctrl") == 0 || core::icmp(name, "control") == 0) return ctrl;
		if (core::icmp(name, "commodore") == 0 || core::icmp(name, "cbm") == 0) return commodore;
		if (core::icmp(name, "shift") == 0 || core::icmp(name, "left_shift") == 0) return left_shift;
		if (core::icmp(name, "right_shift") == 0) return right_shift;
		if (core::icmp(name, "up") == 0 || core::icmp(name, "cursor_up") == 0) return cursor_up;
		if (core::icmp(name, "down") == 0 || core::icmp(name, "cursor_down") == 0) return cursor_down;
		if (core::icmp(name, "left") == 0 || core::icmp(name, "cursor_left") == 0) return cursor_left;
		if (core::icmp(name, "right") == 0 || core::icmp(name, "cursor_right") == 0) return cursor_right;
		if (core::icmp(name, "f1") == 0) return f1;
		if (core::icmp(name, "f2") == 0) return f2;
		if (core::icmp(name, "f3") == 0) return f3;
		if (core::icmp(name, "f4") == 0) return f4;
		if (core::icmp(name, "f5") == 0) return f5;
		if (core::icmp(name, "f6") == 0) return f6;
		if (core::icmp(name, "f7") == 0) return f7;
		if (core::icmp(name, "f8") == 0) return f8;
		return std::nullopt;
	}

	std::string watch_kind_text(const uint8_t kind)
	{
		std::string s;
		if (kind & lib64::watch_kind::read) s += "read";
		if (kind & lib64::watch_kind::write) s += (s.empty() ? "" : "+") + std::string("write");
		if (kind & lib64::watch_kind::change) s += (s.empty() ? "" : "+") + std::string("change");
		return s.empty() ? "none" : s;
	}

	// What an agent's session adds to the generic tools: multi-source loading (.asm/.bas/.bin/media/symbols),
	// disk/tape/symbol browsing, PETSCII typing, screen/frame waiting, joystick control, SID monitor/model control,
	// deterministic stepping (frames/instructions/step_over/step_out/raster/until), scripted test & cycle-profile runs,
	// rich passive inspection (sprites/vectors/annotated disasm/stack/trace/screen dump/memory), memory/register
	// mutation & diffing, symbolic breakpoints/watchpoints, and in-memory save states.
	core::mcp::tool_result make_agent_view_result(ui::agent_host& host, const std::optional<bool> matched = std::nullopt)
	{
		core::json::writer json;
		json.object();
		if (matched) json.boolean("matched", *matched);
		auto text = host.app().agent_view(json, 20);
		json.end_object();
		return core::mcp::structured_result(std::move(text), json.str());
	}

	void add_c64_open_tool(ui::agent_host& host)
	{
		// 1. c64_open: load/assemble/reload games and programs from any source.
		{
			core::mcp::tool open;
			open.name = "c64_open";
			open.title = "Open, assemble or reload C64 code and media";
			open.description =
				"Loads a game or program from a file path (.asm/.s/.a/.6502 assembly, .bas BASIC, .prg/.p00, "
				".t64, .crt, .sid, .d64/.d71/.d81, or raw .bin with load_address), from inline source text "
				"(source + format='asm'|'basic'), or by reloading the last opened file (reload=true, which "
				"automatically rebinds symbolic breakpoints and watchpoints). Supports start='run' (default), "
				"'pause' (break at entry before first instruction), or 'assemble_only' (validate/export without "
				"touching the running C64).";
			open.input_schema =
				R"json({"type":"object","properties":{"path":{"type":"string","minLength":1,"description":"Full path of the C64 media, .asm, .bas or .bin file"},"source":{"type":"string","minLength":1,"description":"Inline 6502 assembly or BASIC source text to assemble/tokenize and load"},"format":{"type":"string","enum":["asm","basic"],"description":"Source language when inline source is given (default 'asm')"},"reload":{"type":"boolean","description":"Re-read and reload the last opened file from disk, rebinding symbolic traps"},"entry":{"type":"string","description":"Disk/tape program name or pattern, OR entry address/symbol for .asm/.bin/.prg"},"song":{"type":"integer","minimum":1,"maximum":256,"description":"Optional 1-based sub-tune for a .sid file"},"sid_model":{"type":"string","enum":["6581","8580"],"description":"Select SID chip model (6581 or 8580) before starting"},"load_address":{"type":["integer","string"],"description":"Load address (e.g. 2064 or '$0810') when opening a raw .bin file"},"symbols_path":{"type":"string","description":"Optional external symbol file (.lbl, .sym, .sym.json) to load alongside binary media"},"start":{"type":"string","enum":["run","pause","assemble_only"],"description":"run (default), pause (break at entry PC), or assemble_only (check/export only)"},"export_prg":{"type":"string","description":"Optional output path to save assembled/tokenized code as a .prg (requires write tier)"},"basic_stub":{"type":"boolean","description":"When exporting an assembled .prg, prepend a '10 SYS <origin>' BASIC header at $0801"}},"additionalProperties":false})json";
			open.handler = [&host](const core::mcp::call_ptr& call)
			{
				const bool reload = call->flag("reload", false);
				const auto path_str = call->text("path");
				const auto source_str = call->text("source");
				if (!reload && path_str.empty() && source_str.empty())
				{
					return call->finish(core::mcp::tool_result::error("Provide 'path', 'source', or reload=true."));
				}

				const auto export_str = call->text("export_prg");
				if (!export_str.empty() && !host.options().allow.allows(ui::agent_tier::write))
				{
					return call->finish(
						core::mcp::tool_result::error("export_prg writes a file and requires -mcp-allow:write."));
				}

				open_spec spec;
				bool rebind = false;
				if (reload)
				{
					if (!g_last_open)
						return call->finish(core::mcp::tool_result::error("No previous source to reload."));
					spec = *g_last_open;
					rebind = true;
				}
				else if (!source_str.empty())
				{
					spec.inline_source = source_str;
					spec.format = call->text("format", "asm");
					rebind = !g_symbolic_bps.empty() || !g_symbolic_wps.empty();
				}
				else
				{
					spec.path = core::file_path(path_str);
					if (g_last_open && !g_last_open->path.is_empty() &&
					    core::icmp(g_last_open->path.pack(), spec.path.pack()) == 0)
						rebind = true;
				}

				if (call->has("entry")) spec.entry = call->text("entry");
				if (call->has("song")) spec.song = static_cast<int>(*call->number("song"));
				if (call->has("sid_model"))
				{
					const auto m = call->text("sid_model");
					spec.sid_model = (m == "8580") ? lib64::sid_model::mos8580 : lib64::sid_model::mos6581;
				}
				if (call->has("load_address"))
				{
					uint16_t addr = 0;
					std::string expr, err;
					if (!resolve_arg_address(*call, "load_address", g_symbols, addr, expr, err))
						return call->finish(core::mcp::tool_result::error(err));
					spec.load_address = addr;
				}
				if (call->has("symbols_path")) spec.symbols_path = core::file_path(call->text("symbols_path"));

				const auto start_mode = call->text("start", "run");
				const auto outcome = open_source(spec, start_mode, rebind, core::file_path(export_str),
				                                 call->flag("basic_stub", false));

				if (!outcome.error.empty())
				{
					if (!outcome.asm_errors.empty())
					{
						core::json::writer json;
						json.object().boolean("ok", false).key("errors").array();
						std::string text = std::format("Assembly failed ({} error{}):", outcome.asm_errors.size(),
						                               outcome.asm_errors.size() == 1 ? "" : "s");
						for (const auto& e : outcome.asm_errors)
						{
							json.object()
								.text("file", e.file)
								.integer("line", e.line)
								.text("message", e.message)
								.end_object();
							text += std::format("\n  {}:{}: {}", e.file, e.line, e.message);
						}
						json.end_array().end_object();
						return call->finish(core::mcp::structured_result(std::move(text), json.str(), true));
					}
					return call->finish(core::mcp::tool_result::error(outcome.error));
				}

				core::json::writer json;
				json.object().boolean("ok", true);
				std::string text;
				if (outcome.assembled)
				{
					json.integer("origin", outcome.origin)
						.text("origin_hex", std::format("${:04X}", outcome.origin))
						.integer("size", static_cast<int64_t>(outcome.assembled_bytes))
						.integer("symbol_count", static_cast<int64_t>(outcome.symbol_count))
						.key("segments")
						.array();
					for (const auto& seg : outcome.segments)
					{
						const uint16_t end = static_cast<uint16_t>(seg.origin +
						                                           (seg.bytes.empty() ? 0 : seg.bytes.size() - 1));
						json.object()
							.integer("origin", seg.origin)
							.text("origin_hex", std::format("${:04X}", seg.origin))
							.integer("end", end)
							.text("end_hex", std::format("${:04X}", end))
							.integer("size", static_cast<int64_t>(seg.bytes.size()))
							.end_object();
					}
					json.end_array();
					text = std::format("Assembled {} bytes at ${:04X} ({} segment{}, {} symbols)",
					                   outcome.assembled_bytes, outcome.origin, outcome.segments.size(),
					                   outcome.segments.size() == 1 ? "" : "s", outcome.symbol_count);
				}
				else if (outcome.symbol_count > 0)
				{
					json.integer("symbol_count", static_cast<int64_t>(outcome.symbol_count));
				}
				if (!outcome.exported_prg.empty())
				{
					json.text("exported_prg", outcome.exported_prg);
					text += (text.empty() ? "" : "\n") + std::string("Exported PRG: ") + outcome.exported_prg;
				}
				if (outcome.rebound_traps > 0 || !outcome.unresolved_traps.empty())
				{
					json.integer("rebound_traps", outcome.rebound_traps).key("unresolved_traps").array();
					for (const auto& u : outcome.unresolved_traps) json.text(u);
					json.end_array();
				}
				if (outcome.stop.stopped())
				{
					json.key("stop");
					const auto stop_text = write_stop_event(json, outcome.stop, g_symbols);
					text += (text.empty() ? "" : "\n") + stop_text;
				}
				if (start_mode != "assemble_only")
				{
					const auto view_text = host.app().agent_view(json, 20);
					text += (text.empty() ? "" : "\n") + view_text;
				}
				json.end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(open), ui::agent_tier::read, true);
		}
	}

	void add_c64_list_tool(ui::agent_host& host)
	{
		// 2. c64_list: inspect disk/tape directories, SID headers, or loaded symbols without resetting the machine.
		{
			core::mcp::tool list;
			list.name = "c64_list";
			list.title = "List disk/tape contents, SID header, or loaded symbols";
			list.description =
				"Non-destructively inspects a .d64/.d71/.d81 disk directory, .t64 tape archive or .sid tune header "
				"(pass path), OR queries the active assembly/external symbol table (symbols=true with optional "
				"filter/kind, or resolve='<addr_or_symbol>').";
			list.input_schema =
				R"json({"type":"object","properties":{"path":{"type":"string","minLength":1,"description":"Optional path to a .d64/.d71/.d81/.t64/.sid file to inspect"},"symbols":{"type":"boolean","description":"List symbols currently loaded from assembly or an external symbol file"},"filter":{"type":"string","description":"Case-insensitive substring filter for symbol names"},"kind":{"type":"string","enum":["all","labels","equates"],"description":"Filter symbol kind (default 'all')"},"resolve":{"type":["integer","string"],"description":"Resolve an address or symbol expression to address, label and source location"},"limit":{"type":"integer","minimum":1,"maximum":500,"description":"Maximum symbols to return (default 100)"}},"additionalProperties":false})json";
			list.annotations.read_only = true;
			list.annotations.idempotent = true;
			list.handler = [](const core::mcp::call_ptr& call)
			{
				const auto path_str = call->text("path");
				if (!path_str.empty())
				{
					std::string err;
					const auto bytes = read_file(core::file_path(path_str), err);
					if (bytes.empty()) return call->finish(core::mcp::tool_result::error(err));

					const auto kind = lib64::identify(bytes);
					core::json::writer json;
					json.object();
					if (kind == lib64::media_kind::disk)
					{
						const auto dir = lib64::read_disk_directory(bytes);
						if (!dir) return call->finish(core::mcp::tool_result::error(lib64::describe(dir.error())));
						const char* fmt = dir->format == lib64::disk_format::d64   ? "d64"
						                  : dir->format == lib64::disk_format::d71 ? "d71"
						                                                           : "d81";
						json.text("kind", "disk")
							.text("format", fmt)
							.text("name", dir->name)
							.text("id", dir->id)
							.integer("free_blocks", dir->free_blocks)
							.key("entries")
							.array();
						std::string text = std::format("{} \"{}\" {} ({} blocks free):", fmt, dir->name, dir->id,
						                               dir->free_blocks);
						for (const auto& e : dir->entries)
						{
							json.object()
								.text("name", e.filename)
								.text("type", e.type_name())
								.integer("blocks", e.blocks)
								.boolean("closed", e.closed())
								.boolean("locked", e.locked())
								.end_object();
							text += std::format("\n  {:3}  \"{}\" {}", e.blocks, e.filename, e.type_name());
						}
						json.end_array().end_object();
						return call->finish(core::mcp::structured_result(std::move(text), json.str()));
					}
					if (kind == lib64::media_kind::tape)
					{
						const auto dir = lib64::read_tape_directory(bytes);
						if (!dir) return call->finish(core::mcp::tool_result::error(lib64::describe(dir.error())));
						json.text("kind", "tape").text("name", dir->name).key("entries").array();
						std::string text = std::format("T64 \"{}\":", dir->name);
						for (const auto& e : dir->entries)
						{
							json.object()
								.text("name", e.filename)
								.integer("start", e.start_address)
								.integer("length", static_cast<int64_t>(e.length))
								.end_object();
							text += std::format("\n  \"{}\" ${:04X} ({} bytes)", e.filename, e.start_address, e.length);
						}
						json.end_array().end_object();
						return call->finish(core::mcp::structured_result(std::move(text), json.str()));
					}
					if (kind == lib64::media_kind::sid)
					{
						const auto tune = lib64::read_sid_tune(bytes);
						if (!tune) return call->finish(core::mcp::tool_result::error(lib64::describe(tune.error())));
						json.text("kind", "sid")
							.text("format", tune->rsid ? "RSID" : "PSID")
							.integer("version", tune->version)
							.text("title", tune->title)
							.text("author", tune->author)
							.text("released", tune->released)
							.integer("songs", tune->songs)
							.integer("start_song", tune->start_song)
							.text("sid_model", tune->chip_8580 ? "8580" : "6581")
							.text("clock", tune->ntsc ? "NTSC" : "PAL")
							.integer("load_address", tune->load_address)
							.integer("init_address", tune->init_address)
							.integer("play_address", tune->play_address)
							.end_object();
						std::string text = std::format("{} \"{}\" by {} ({}) - {} song(s), start {}, {} {}",
						                               tune->rsid ? "RSID" : "PSID", tune->title, tune->author,
						                               tune->released, tune->songs, tune->start_song,
						                               tune->chip_8580 ? "8580" : "6581", tune->ntsc ? "NTSC" : "PAL");
						return call->finish(core::mcp::structured_result(std::move(text), json.str()));
					}
					return call->finish(
						core::mcp::tool_result::error("path must be a .d64, .d71, .d81, .t64 or .sid file."));
				}

				std::lock_guard lock(g_machine_mutex);
				if (call->has("resolve"))
				{
					uint16_t addr = 0;
					std::string expr, err;
					if (!resolve_arg_address(*call, "resolve", g_symbols, addr, expr, err))
						return call->finish(core::mcp::tool_result::error(err));
					const auto exact = g_symbols.exact_symbol(addr);
					const auto nearest = g_symbols.format_symbol(addr, 0xFFFF);
					const auto loc = g_symbols.locate(addr);

					core::json::writer json;
					json.object().integer("address", addr).text("hex", std::format("${:04X}", addr));
					if (!exact.empty()) json.text("exact_symbol", exact);
					if (!nearest.empty()) json.text("symbol", nearest);
					if (loc)
					{
						if (!loc->file.empty()) json.text("file", loc->file);
						json.integer("line", loc->line);
						if (!loc->text.empty()) json.text("source_line", loc->text);
					}
					json.end_object();

					std::string text = std::format("{} -> ${:04X}", expr, addr);
					if (!nearest.empty()) text += " (" + nearest + ")";
					if (loc) text += std::format(" [{}:{}] {}", loc->file, loc->line, loc->text);
					return call->finish(core::mcp::structured_result(std::move(text), json.str()));
				}

				const auto filter = upper_ascii(call->text("filter"));
				const auto kind = call->text("kind", "all");
				const int limit = static_cast<int>(call->number("limit").value_or(100));

				core::json::writer json;
				json.object().integer("total", static_cast<int64_t>(g_symbols.all.size())).key("symbols").array();
				std::string text;
				int shown = 0, matched = 0;
				for (const auto& s : g_symbols.all)
				{
					if (kind == "labels" && s.is_equate) continue;
					if (kind == "equates" && !s.is_equate) continue;
					if (!filter.empty() && upper_ascii(s.name).find(filter) == std::string::npos) continue;
					++matched;
					if (shown >= limit) continue;
					++shown;
					json.object()
						.text("name", s.name)
						.integer("address", s.address)
						.text("hex", std::format("${:04X}", s.address))
						.boolean("is_equate", s.is_equate)
						.integer("line", s.line);
					if (!s.file.empty()) json.text("file", s.file);
					json.end_object();
					text += std::format("\n  {:24} ${:04X}  {}", s.name, s.address, s.is_equate ? "equ" : "label");
				}
				json.end_array().integer("matched", matched).integer("shown", shown).end_object();
				std::string header = std::format("{} symbol(s) matched (showing {} of {} total)", matched, shown,
				                                 g_symbols.all.size());
				call->finish(core::mcp::structured_result(header + text, json.str()));
			};
			host.add(std::move(list), ui::agent_tier::read, true);
		}
	}

	void add_c64_input_tools(ui::agent_host& host)
	{
		const auto view_result = [&host](const std::optional<bool> matched = std::nullopt)
		{ return make_agent_view_result(host, matched); };

		// 3. c64_type
		{
			core::mcp::tool type;
			type.name = "c64_type";
			type.title = "Type at the C64's screen editor";
			type.description = "Types text into the KERNAL's keyboard buffer as the screen editor asks for keys - at "
							   "BASIC's READY. or an INPUT - with a line break as RETURN and lower case typed as the "
							   "C64's upper case. Answers once the screen editor has taken it (with the updated "
							   "screen), or after five seconds of machine time drops what it did not ask for. For "
							   "games that scan the keyboard matrix directly, use ui_input or c64_joystick.";
			type.input_schema =
				R"json({"type":"object","properties":{"text":{"type":"string","description":"Text to type (newlines press RETURN)"}},"required":["text"],"additionalProperties":false})json";
			type.handler = [&host, view_result](const core::mcp::call_ptr& call)
			{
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
				const auto answer = [view_result](const bool typed)
				{
					return typed ? view_result(true)
					             : core::mcp::tool_result::error(
									   "The C64 has not taken the text: it is paused, and Machine > Pause carries on.");
				};
				host.answer_when(call, "c64_type", taken, 0.05, 10.0, false, answer);
			};
			host.add(std::move(type), ui::agent_tier::read, true);
		}

		// 4. c64_wait
		{
			core::mcp::tool wait;
			wait.name = "c64_wait";
			wait.title = "Wait for C64 screen or frames";
			wait.description =
				"Waits until text appears (text) or disappears (gone) on the 40x25 C64 text screen, autostarting "
				"finishes (autostart_done), or a number of PAL frames elapse (frames), then returns the updated "
				"state and screen.";
			wait.input_schema =
				R"json({"type":"object","properties":{"text":{"type":"string","description":"Substring to wait for on the C64 text screen (case-insensitive)"},"gone":{"type":"string","description":"Substring to wait to disappear from the text screen"},"autostart_done":{"type":"boolean","description":"Wait until any queued typing/autostart finishes"},"frames":{"type":"integer","minimum":1,"maximum":3000,"description":"Wait until at least this many PAL frames have elapsed"},"timeout_s":{"type":"number","minimum":0,"maximum":60,"description":"Max seconds to wait (default 10)"}},"additionalProperties":false})json";
			wait.annotations.read_only = true;
			wait.handler = [&host, view_result](const core::mcp::call_ptr& call)
			{
				const auto text = call->text("text");
				const auto gone = call->text("gone");
				const bool auto_done = call->flag("autostart_done", false);
				const auto frames = call->number("frames");
				if (text.empty() && gone.empty() && !auto_done && !frames)
				{
					return call->finish(core::mcp::tool_result::error(
						"Specify at least one condition: text, gone, autostart_done, or frames."));
				}
				const std::optional<int64_t> target_frame = frames
				                                                ? std::optional<int64_t>(g_emu_frames.load() +
				                                                                         static_cast<int64_t>(*frames))
				                                                : std::nullopt;
				const auto ready = [text, gone, auto_done, target_frame]
				{
					if (target_frame && g_emu_frames.load() < *target_frame) return false;
					if (auto_done)
					{
						std::lock_guard lock(g_machine_mutex);
						if (g_machine.autostarting()) return false;
					}
					if (!text.empty() || !gone.empty())
					{
						const auto scr = screen_lines();
						if (!text.empty() && core::ifind(scr, text) == std::string_view::npos) return false;
						if (!gone.empty() && core::ifind(scr, gone) != std::string_view::npos) return false;
					}
					return true;
				};
				host.answer_when(call, "c64_wait", ready, 0.0, call->number("timeout_s").value_or(10.0), false,
				                 [view_result](const bool met) { return view_result(met); });
			};
			host.add(std::move(wait), ui::agent_tier::read, true);
		}

		// 5. c64_joystick
		{
			core::mcp::tool joy;
			joy.name = "c64_joystick";
			joy.title = "Control a C64 joystick port";
			joy.description =
				"Drives joystick port 1 or 2 directly (independent of the Input menu arrow-key mode): pass directions "
				"from up, down, left, right, fire (empty to release). With hold_s > 0 (default 0.2 when directions "
				"are given), holds for that long then releases; with hold_s = 0, leaves the port in that state.";
			joy.input_schema =
				R"json({"type":"object","properties":{"port":{"type":"integer","enum":[1,2],"description":"Joystick port (1 or 2, default 2)"},"directions":{"type":"array","items":{"type":"string","enum":["up","down","left","right","fire"]},"description":"Lines pressed simultaneously; empty releases all"},"hold_s":{"type":"number","minimum":0,"maximum":10,"description":"Seconds to hold before releasing (0 keeps state; default 0.2 when pressing)"}},"additionalProperties":false})json";
			joy.handler = [&host, view_result](const core::mcp::call_ptr& call)
			{
				const int port = static_cast<int>(call->number("port").value_or(2));
				uint8_t bits = 0;
				for (const auto& dir : call->texts("directions"))
				{
					if (dir == "up") bits |= lib64::joystick_up;
					else if (dir == "down") bits |= lib64::joystick_down;
					else if (dir == "left") bits |= lib64::joystick_left;
					else if (dir == "right") bits |= lib64::joystick_right;
					else if (dir == "fire") bits |= lib64::joystick_fire;
				}
				auto& target = (port == 1) ? g_agent_joy1 : g_agent_joy2;
				target.store(bits);

				const double hold_s = call->number("hold_s").value_or(bits != 0 ? 0.2 : 0.0);
				if (bits == 0 || hold_s <= 0.0) return call->finish(view_result());

				const double deadline = core::now() + hold_s;
				host.answer_when(call, "c64_joystick", [deadline] { return core::now() >= deadline; }, 0.0,
				                 hold_s + 0.5, false, [&target, view_result](bool)
				{
					target.store(0);
					return view_result();
				});
			};
			host.add(std::move(joy), ui::agent_tier::write, true);
		}
	}

	void add_c64_sid_tool(ui::agent_host& host)
	{
		// 6. c64_sid
		{
			core::mcp::tool sid;
			sid.name = "c64_sid";
			sid.title = "Inspect or control SID audio, model and sub-tunes";
			sid.description =
				"Reads the live SID chip state (3 voices: frequency, pulse width, control/waveform, ADSR, envelope "
				"level, muted; filter cutoff, resonance, volume; active sub-tune and chip model). Optionally selects a "
				"1-based sub-tune (song), switches chip model ('6581' or '8580'), or mutes voices (mute_voices).";
			sid.input_schema =
				R"json({"type":"object","properties":{"song":{"type":"integer","minimum":1,"maximum":256,"description":"Optional 1-based SID sub-tune to select"},"mute_voices":{"type":"array","items":{"type":"integer","minimum":0,"maximum":2},"description":"Optional list of voices (0..2) to mute; unmentioned voices are unmuted"},"model":{"type":"string","enum":["6581","8580"],"description":"Optional SID chip model to switch to (6581 or 8580)"}},"additionalProperties":false})json";
			sid.handler = [](const core::mcp::call_ptr& call)
			{
				lib64::sid_snapshot snap{};
				int song = 0, songs = 0;
				bool playing = false;
				std::array<bool, 3> muted{};
				lib64::sid_model model = g_sid_model;
				{
					std::lock_guard lock(g_machine_mutex);
					if (call->has("model"))
					{
						g_sid_model = (call->text("model") == "8580") ? lib64::sid_model::mos8580
						                                              : lib64::sid_model::mos6581;
						g_machine.set_sid_model(g_sid_model);
					}
					if (call->has("song"))
					{
						const int wanted = static_cast<int>(*call->number("song"));
						if (const auto res = g_machine.sid_select_song(wanted); !res)
							return call->finish(core::mcp::tool_result::error(lib64::describe(res.error())));
					}
					if (call->has("mute_voices"))
					{
						std::array<bool, 3> want{false, false, false};
						const auto& args = call->arguments();
						if (args.HasMember("mute_voices") && args["mute_voices"].IsArray())
						{
							for (const auto& v : args["mute_voices"].GetArray())
							{
								if (v.IsInt() && v.GetInt() >= 0 && v.GetInt() < 3)
									want[static_cast<size_t>(v.GetInt())] = true;
							}
						}
						for (int i = 0; i < 3; ++i) g_machine.set_sid_voice_muted(i, want[static_cast<size_t>(i)]);
					}
					snap = g_machine.capture_sid();
					playing = g_machine.sid_player_active();
					song = g_machine.sid_song();
					songs = g_machine.sid_song_count();
					model = g_sid_model;
					for (int i = 0; i < 3; ++i) muted[static_cast<size_t>(i)] = g_machine.sid_voice_muted(i);
				}
				update_title();

				const char* model_name = (model == lib64::sid_model::mos8580) ? "8580" : "6581";
				core::json::writer json;
				json.object()
					.boolean("sid_player_active", playing)
					.text("model", model_name)
					.integer("song", song)
					.integer("songs", songs);
				json.integer("volume", snap.regs[24] & 0x0F);
				json.integer("filter_cutoff", (static_cast<int>(snap.regs[22]) << 3) | (snap.regs[21] & 0x07));
				json.integer("filter_res_routing", snap.regs[23]);
				json.key("voices").array();
				std::string text = playing ? std::format("SID {} tune: song {} of {}", model_name, song, songs)
				                           : std::format("SID {} live state", model_name);
				for (int i = 0; i < 3; ++i)
				{
					const int base = i * 7;
					const int freq = snap.regs[base] | (static_cast<int>(snap.regs[base + 1]) << 8);
					const int pw = snap.regs[base + 2] | (static_cast<int>(snap.regs[base + 3] & 0x0F) << 8);
					const int ctrl = snap.regs[base + 4];
					json.object()
						.integer("voice", i)
						.integer("frequency", freq)
						.integer("pulse_width", pw)
						.integer("control", ctrl)
						.integer("attack_decay", snap.regs[base + 5])
						.integer("sustain_release", snap.regs[base + 6])
						.integer("envelope", snap.envelope[i])
						.boolean("muted", muted[static_cast<size_t>(i)])
						.end_object();
					text += std::format("\n  voice {}: freq ${:04X}, ctrl ${:02X}, env {}{}", i, freq, ctrl,
					                    snap.envelope[i], muted[static_cast<size_t>(i)] ? " (muted)" : "");
				}
				json.end_array().end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(sid), ui::agent_tier::read, true);
		}
	}

	void add_c64_step_tool(ui::agent_host& host)
	{
		// 7. c64_step: deterministic execution by frames, instructions, step_over, step_out, raster, cycles or until.
		{
			core::mcp::tool step_tool;
			step_tool.name = "c64_step";
			step_tool.title = "Step C64 frames, instructions, subroutines or raster lines";
			step_tool.description =
				"Pauses the background worker and steps synchronously while honouring breakpoints, watchpoints, BRK "
				"and JAM traps. Supports PAL frames (default), exact CPU instructions, step_over (skips JSR calls), "
				"step_out (runs until RTS/RTI), raster (runs to VIC-II raster line 0..311), cycles, or until "
				"(one-shot breakpoint at an address or symbol). Leaves paused by default (pause_after=true).";
			step_tool.input_schema =
				R"json({"type":"object","properties":{"mode":{"type":"string","enum":["frames","instructions","step_over","step_out","raster","cycles","until"],"description":"Stepping mode (inferred from parameters if omitted; defaults to 'frames')"},"frames":{"type":"integer","minimum":1,"maximum":3000,"description":"PAL frames to execute when mode='frames' (default 1)"},"instructions":{"type":"integer","minimum":1,"maximum":100000,"description":"Exact 6510 instructions to step"},"cycles":{"type":"integer","minimum":1,"maximum":5000000,"description":"Exact CPU cycles to run"},"raster":{"type":"integer","minimum":0,"maximum":311,"description":"Target VIC-II raster line to run to"},"until":{"type":["integer","string"],"description":"One-shot breakpoint address or symbol expression to run until"},"max_cycles":{"type":"integer","minimum":1,"maximum":10000000,"description":"Safety cycle cap for step_over/step_out/raster/until"},"pause_after":{"type":"boolean","description":"Leave paused after stepping (default true)"}},"additionalProperties":false})json";
			step_tool.handler = [&host](const core::mcp::call_ptr& call)
			{
				std::string mode = call->text("mode");
				if (mode.empty())
				{
					if (call->has("until")) mode = "until";
					else if (call->has("raster")) mode = "raster";
					else if (call->has("instructions")) mode = "instructions";
					else if (call->has("cycles")) mode = "cycles";
					else mode = "frames";
				}
				const bool pause_after = call->flag("pause_after", true);

				g_paused.store(true);
				lib64::debug_event stop{};
				lib64::debug_snapshot state{};
				int frames_run = 0;
				int64_t cycles_run = 0;

				{
					std::lock_guard lock(g_machine_mutex);
					const int64_t start_cycles = g_machine.cycles();
					apply_joystick();

					if (mode == "frames")
					{
						const int frames = static_cast<int>(call->number("frames").value_or(1));
						for (int i = 0; i < frames; ++i)
						{
							apply_joystick();
							stop = g_machine.exec_frame_debug(i == 0);
							(void)g_machine.generate_audio(g_audio_scratch);
							++frames_run;
							if (stop.stopped()) break;
						}
						g_emu_frames.fetch_add(frames_run);
					}
					else if (mode == "instructions")
					{
						const int count = static_cast<int>(call->number("instructions").value_or(1));
						for (int i = 0; i < count; ++i)
						{
							stop = g_machine.step_instruction();
							if (stop.stopped()) break;
						}
						(void)g_machine.generate_audio(g_audio_scratch);
					}
					else if (mode == "step_over")
					{
						const int32_t cap = static_cast<int32_t>(
							call->number("max_cycles").value_or(kCyclesPerFrame * 10));
						stop = g_machine.step_over(cap);
						(void)g_machine.generate_audio(g_audio_scratch);
					}
					else if (mode == "step_out")
					{
						const int32_t cap = static_cast<int32_t>(
							call->number("max_cycles").value_or(kCyclesPerFrame * 10));
						stop = g_machine.step_out(cap);
						(void)g_machine.generate_audio(g_audio_scratch);
					}
					else if (mode == "raster")
					{
						if (!call->has("raster"))
							return call->finish(
								core::mcp::tool_result::error("mode='raster' requires 'raster' (0..311)."));
						const auto target = static_cast<uint16_t>(*call->number("raster"));
						const int32_t cap = static_cast<int32_t>(
							call->number("max_cycles").value_or(kCyclesPerFrame * 2));
						stop = g_machine.run_to_raster(target, cap);
						(void)g_machine.generate_audio(g_audio_scratch);
					}
					else if (mode == "cycles")
					{
						const int32_t cyc = static_cast<int32_t>(call->number("cycles").value_or(1));
						stop = g_machine.exec_debug(cyc, true);
						(void)g_machine.generate_audio(g_audio_scratch);
					}
					else if (mode == "until")
					{
						uint16_t target = 0;
						std::string expr, err;
						if (!resolve_arg_address(*call, "until", g_symbols, target, expr, err))
							return call->finish(core::mcp::tool_result::error(err));
						const int32_t cap = static_cast<int32_t>(
							call->number("max_cycles").value_or(kCyclesPerFrame * 20));
						const int temp_id = g_machine.add_breakpoint(target, true, 0);
						stop = g_machine.exec_debug(cap, true);
						g_machine.remove_breakpoint(temp_id);
						if (!stop.stopped())
						{
							stop.reason = lib64::stop_reason::cycle_limit;
							stop.pc = g_machine.registers().pc;
							stop.raster = g_machine.capture_debug().raster;
							stop.cycles = g_machine.cycles();
						}
						(void)g_machine.generate_audio(g_audio_scratch);
					}

					cycles_run = g_machine.cycles() - start_cycles;
					if (frames_run == 0 && cycles_run >= kCyclesPerFrame)
						g_emu_frames.fetch_add(cycles_run / kCyclesPerFrame);
					g_last_stop = stop.stopped() ? stop : lib64::debug_event{};
					state = g_machine.capture_debug();
					capture_frame_locked();
				}

				present_frame();
				if (!pause_after && !stop.stopped())
				{
					g_resume_skip_bp.store(true);
					g_paused.store(false);
				}
				redraw_panel();
				update_title();

				core::json::writer json;
				json.object()
					.text("mode", mode)
					.text("stop_reason", stop_reason_name(stop.reason))
					.integer("frames_run", frames_run)
					.integer("cycles_run", cycles_run);
				std::string text;
				if (stop.stopped())
				{
					json.key("stop");
					text = write_stop_event(json, stop, g_symbols);
				}

				const auto pc_sym = g_symbols.format_symbol(state.pc);
				const auto loc = g_symbols.locate(state.pc);
				json.key("cpu")
					.object()
					.integer("pc", state.pc)
					.text("pc_hex", std::format("${:04X}", state.pc))
					.integer("a", state.a)
					.integer("x", state.x)
					.integer("y", state.y)
					.integer("sp", state.sp)
					.integer("status", state.status)
					.text("flags", format_flags(state.status))
					.integer("raster", state.raster)
					.integer("cycles", state.cycles)
					.boolean("halted", state.halted);
				if (!pc_sym.empty()) json.text("symbol", pc_sym);
				if (state.disassembly_count > 0) json.text("instruction", state.disassembly[state.current].text);
				if (loc)
				{
					if (!loc->file.empty()) json.text("file", loc->file);
					json.integer("line", loc->line);
					if (!loc->text.empty()) json.text("source_line", loc->text);
				}
				json.end_object();

				const std::string cur_insn = state.disassembly_count > 0 ? state.disassembly[state.current].text : "";
				std::string cpu_line =
					std::format("PC ${:04X}{}  {}  A ${:02X} X ${:02X} Y ${:02X} SP ${:02X} {}  raster {}  (+{} cyc)",
				                state.pc, pc_sym.empty() ? "" : " (" + pc_sym + ")", cur_insn, state.a, state.x,
				                state.y, state.sp, format_flags(state.status), state.raster, cycles_run);
				if (loc) cpu_line += std::format(" [{}:{}] {}", loc->file, loc->line, loc->text);
				if (!text.empty()) text += "\n";
				text += cpu_line + "\n" + host.app().agent_view(json, 20);
				json.end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(step_tool), ui::agent_tier::write, true);
		}
	}

	void add_c64_run_script_tool(ui::agent_host& host)
	{
		// 8. c64_run_script: fast deterministic frame-scheduled test, probe and cycle-profiler runner.
		{
			core::mcp::tool runner;
			runner.name = "c64_run_script";
			runner.title = "Run deterministic C64 input script, memory probes and cycle profiler";
			runner.description =
				"Executes up to 'frames' PAL frames synchronously at full native speed with frame-keyed joystick/key "
				"inputs, optional one-shot or per-frame pokes, memory probes (sampled periodically or on change), "
				"optional early stop on text or debug traps, and an optional cycle profiler that aggregates CPU "
				"cycles per symbol/routine, measures IRQ time, and tracks main-loop span budgets (e.g. "
				"span_start='MAIN_LOOP' or span_start='SCREEN_WORK', span_end='WAIT_FRAME').";
			runner.input_schema =
				R"json({"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":30000,"description":"Maximum PAL frames to run"},"pause_after":{"type":"boolean","description":"Leave paused after finishing (default true)"},"inputs":{"type":"array","description":"Frame-scheduled joystick or keyboard events","items":{"type":"object","properties":{"frame":{"type":"integer","minimum":0},"port":{"type":"integer","enum":[1,2]},"directions":{"type":"array","items":{"type":"string","enum":["up","down","left","right","fire"]}},"key":{"type":"string"},"pressed":{"type":"boolean"}},"required":["frame"],"additionalProperties":false}},"pokes":{"type":"array","description":"Frame-scheduled memory writes (set repeat=true to re-apply every frame from 'frame' onward)","items":{"type":"object","properties":{"frame":{"type":"integer","minimum":0},"target":{"type":["integer","string"]},"bytes":{"type":"array","items":{"type":"integer","minimum":0,"maximum":255},"minItems":1},"space":{"type":"string","enum":["ram","cpu","color","vic","cia1","cia2","sid"]},"repeat":{"type":"boolean"}},"required":["frame","target","bytes"],"additionalProperties":false}},"probes":{"type":"array","items":{"type":["integer","string"]},"description":"Addresses or symbols to read during and after the run"},"probe_every":{"type":"integer","minimum":1,"maximum":1000,"description":"Record probe sample every N frames (if omitted, records only when a probe value changes)"},"stop_on_text":{"type":"string","description":"Stop early when this case-insensitive substring appears on the 40x25 text screen"},"stop_on_traps":{"type":"boolean","description":"Stop early on breakpoints/watchpoints/BRK/JAM (default true)"},"profile":{"type":"boolean","description":"Collect per-symbol cycle profile and IRQ/span metrics"},"profile_from":{"type":"integer","minimum":0,"description":"Start profiling at this relative frame (default 0)"},"profile_to":{"type":"integer","minimum":1,"description":"Stop profiling at this relative frame (default frames)"},"span_start":{"type":["integer","string"],"description":"Optional label/address marking start of a measured loop/update span"},"span_end":{"type":["integer","string"],"description":"Optional label/address marking end of the span (defaults to span_start for loop period)"},"profile_top":{"type":"integer","minimum":1,"maximum":100,"description":"Top hotspot symbols to return (default 20)"}},"required":["frames"],"additionalProperties":false})json";
			runner.handler = [&host](const core::mcp::call_ptr& call)
			{
				struct sched_input
				{
					int frame = 0;
					int port = 0;
					uint8_t joy = 0;
					bool has_joy = false;
					bool is_restore = false;
					std::optional<lib64::key> key;
					bool pressed = true;
				};
				struct sched_poke
				{
					int frame = 0;
					uint16_t addr = 0;
					lib64::memory_space space = lib64::memory_space::ram;
					std::vector<uint8_t> bytes;
					bool repeat = false;
				};
				struct probe_item
				{
					std::string label;
					uint16_t addr = 0;
				};

				const int total_frames = static_cast<int>(call->number("frames").value_or(1));
				const bool pause_after = call->flag("pause_after", true);
				const bool stop_on_traps = call->flag("stop_on_traps", true);
				const auto stop_text = call->text("stop_on_text");
				const auto probe_every = call->number("probe_every");
				const bool do_profile = call->flag("profile", false);
				const int profile_from = static_cast<int>(call->number("profile_from").value_or(0));
				const int profile_to = static_cast<int>(call->number("profile_to").value_or(total_frames));
				const int profile_top = static_cast<int>(call->number("profile_top").value_or(20));

				std::vector<sched_input> inputs;
				std::vector<sched_poke> pokes;
				std::vector<probe_item> probes;
				std::optional<uint16_t> span_start_addr;
				std::optional<uint16_t> span_end_addr;
				std::string span_start_label, span_end_label;

				{
					std::lock_guard lock(g_machine_mutex);
					const auto& args = call->arguments();
					if (args.HasMember("inputs") && args["inputs"].IsArray())
					{
						for (const auto& item : args["inputs"].GetArray())
						{
							sched_input si;
							si.frame = item["frame"].GetInt();
							if (item.HasMember("directions"))
							{
								si.has_joy = true;
								si.port = item.HasMember("port") ? item["port"].GetInt() : 2;
								si.joy = parse_joystick_array(item["directions"]);
							}
							if (item.HasMember("key") && item["key"].IsString())
							{
								const std::string_view kname(item["key"].GetString(), item["key"].GetStringLength());
								si.pressed = !item.HasMember("pressed") || item["pressed"].GetBool();
								if (core::icmp(kname, "restore") == 0) si.is_restore = true;
								else
								{
									si.key = parse_c64_key_name(kname);
									if (!si.key)
									{
										return call->finish(core::mcp::tool_result::error("Unknown C64 key name '" +
										                                                  std::string(kname) + "'."));
									}
								}
							}
							inputs.push_back(si);
						}
					}
					if (args.HasMember("pokes") && args["pokes"].IsArray())
					{
						for (const auto& item : args["pokes"].GetArray())
						{
							sched_poke sp;
							sp.frame = item["frame"].GetInt();
							std::string expr, err;
							if (!resolve_json_address(item["target"], g_symbols, sp.addr, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
							if (item.HasMember("space") && item["space"].IsString())
							{
								const std::string_view sname(item["space"].GetString(),
								                             item["space"].GetStringLength());
								if (!parse_memory_space(sname, sp.space))
									return call->finish(core::mcp::tool_result::error("Unknown memory space."));
							}
							for (const auto& b : item["bytes"].GetArray())
								sp.bytes.push_back(static_cast<uint8_t>(b.GetInt() & 0xFF));
							sp.repeat = item.HasMember("repeat") && item["repeat"].GetBool();
							pokes.push_back(std::move(sp));
						}
					}
					if (args.HasMember("probes") && args["probes"].IsArray())
					{
						for (const auto& item : args["probes"].GetArray())
						{
							uint16_t addr = 0;
							std::string expr, err;
							if (!resolve_json_address(item, g_symbols, addr, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
							probes.push_back({expr, addr});
						}
					}
					if (call->has("span_start"))
					{
						uint16_t addr = 0;
						std::string err;
						if (!resolve_arg_address(*call, "span_start", g_symbols, addr, span_start_label, err))
							return call->finish(core::mcp::tool_result::error(err));
						span_start_addr = addr;
					}
					if (call->has("span_end"))
					{
						uint16_t addr = 0;
						std::string err;
						if (!resolve_arg_address(*call, "span_end", g_symbols, addr, span_end_label, err))
							return call->finish(core::mcp::tool_result::error(err));
						span_end_addr = addr;
					}
				}

				g_paused.store(true);
				const auto t0 = std::chrono::steady_clock::now();

				struct sample_row
				{
					int frame = 0;
					std::vector<uint8_t> values;
				};
				std::vector<sample_row> samples;
				std::vector<uint8_t> last_probe_vals;
				std::vector<uint8_t> final_probe_vals;
				lib64::debug_event stop{};
				bool stopped_by_text = false;
				int frames_run = 0;
				int profile_frames = 0;
				int64_t cycles_run = 0;
				lib64::profile_data prof_data{};
				bool prof_active = false;
				std::vector<std::pair<uint16_t, std::string>> sym_labels;
				std::vector<lib64::assembled_segment> sym_segments;
				std::unordered_map<uint16_t, std::string> sym_exact;

				{
					std::lock_guard lock(g_machine_mutex);
					const int64_t start_cycles = g_machine.cycles();
					sym_labels = g_symbols.labels_by_addr;
					sym_segments = g_symbols.segments;
					sym_exact = g_symbols.exact_label;

					for (int f = 0; f < total_frames; ++f)
					{
						for (const auto& in : inputs)
						{
							if (in.frame != f) continue;
							if (in.has_joy)
							{
								if (in.port == 1) g_agent_joy1.store(in.joy);
								else g_agent_joy2.store(in.joy);
							}
							if (in.is_restore) g_machine.press_restore();
							if (in.key)
							{
								for (const auto [row, col] : lib64::key_positions(*in.key))
									g_machine.set_key(row, col, in.pressed);
							}
						}
						for (const auto& pk : pokes)
						{
							if (pk.frame == f || (pk.repeat && f >= pk.frame))
							{
								for (size_t k = 0; k < pk.bytes.size(); ++k)
									g_machine.poke(pk.space, static_cast<uint16_t>(pk.addr + k), pk.bytes[k]);
							}
						}

						if (do_profile && !prof_active && f >= profile_from && f < profile_to)
						{
							g_machine.start_profile(span_start_addr, span_end_addr);
							prof_active = true;
						}
						else if (prof_active && f >= profile_to)
						{
							prof_data = g_machine.stop_profile();
							prof_active = false;
						}

						apply_joystick();
						if (stop_on_traps) stop = g_machine.exec_frame_debug(f == 0);
						else g_machine.exec_frame();
						(void)g_machine.generate_audio(g_audio_scratch);
						++frames_run;
						if (prof_active) ++profile_frames;

						if (!probes.empty() && samples.size() < 200)
						{
							std::vector<uint8_t> cur;
							cur.reserve(probes.size());
							for (const auto& pr : probes)
								cur.push_back(g_machine.peek(lib64::memory_space::ram, pr.addr));
							const bool want_sample = probe_every ? ((f % static_cast<int>(*probe_every)) == 0)
							                                     : (cur != last_probe_vals);
							if (want_sample)
							{
								samples.push_back({f, cur});
								last_probe_vals = cur;
							}
						}

						if (stop.stopped()) break;

						if (!stop_text.empty())
						{
							// Check text screen without relocking g_machine_mutex.
							const auto st = g_machine.capture_debug();
							const std::string_view m = st.mode;
							if (m == "TEXT" || m == "MC TEXT" || m == "ECM TEXT")
							{
								const uint8_t mask = m == "ECM TEXT" ? 0x3F : 0xFF;
								const bool lc = (st.mem_ptr & 0x02) != 0;
								std::string scr;
								scr.reserve(1025);
								for (int row = 0; row < 25; ++row)
								{
									for (int col = 0; col < 40; ++col)
									{
										const uint8_t code = static_cast<uint8_t>(
											g_machine.peek(static_cast<uint16_t>(st.screen_base + row * 40 + col)) &
											mask);
										const uint8_t c = code & 0x7F;
										char ch = ' ';
										if (c == 0x00) ch = '@';
										else if (c <= 0x1A) ch = static_cast<char>((lc ? 'a' : 'A') + c - 1);
										else if (c >= 0x20 && c < 0x40) ch = static_cast<char>(c);
										else if (lc && c >= 0x41 && c <= 0x5A) ch = static_cast<char>('A' + c - 0x41);
										scr.push_back(ch);
									}
									scr.push_back('\n');
								}
								if (core::ifind(scr, stop_text) != std::string_view::npos)
								{
									stopped_by_text = true;
									break;
								}
							}
						}
					}

					if (prof_active)
					{
						prof_data = g_machine.stop_profile();
						prof_active = false;
					}
					for (const auto& pr : probes)
						final_probe_vals.push_back(g_machine.peek(lib64::memory_space::ram, pr.addr));
					cycles_run = g_machine.cycles() - start_cycles;
					g_emu_frames.fetch_add(frames_run);
					g_last_stop = stop.stopped() ? stop : lib64::debug_event{};
					capture_frame_locked();
				}

				const auto elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
				                            .count();
				present_frame();
				if (!pause_after && !stop.stopped() && !stopped_by_text)
				{
					g_resume_skip_bp.store(true);
					g_paused.store(false);
				}
				redraw_panel();
				update_title();

				core::json::writer json;
				json.object()
					.integer("frames_run", frames_run)
					.integer("cycles_run", cycles_run)
					.number("elapsed_ms", elapsed_ms)
					.text("stop_reason", stopped_by_text ? "text" : stop_reason_name(stop.reason));

				std::string text = std::format("Ran {} frames ({} cycles) in {:.1f} ms", frames_run, cycles_run,
				                               elapsed_ms);
				if (stop.stopped())
				{
					json.key("stop");
					text += "\n" + write_stop_event(json, stop, g_symbols);
				}
				else if (stopped_by_text)
				{
					text += "\nStopped: matched screen text \"" + stop_text + "\"";
				}

				if (!probes.empty())
				{
					json.key("final_probes").object();
					text += "\nProbes:";
					for (size_t i = 0; i < probes.size(); ++i)
					{
						json.integer(probes[i].label, final_probe_vals[i]);
						text += std::format(" {}=${:02X}", probes[i].label, final_probe_vals[i]);
					}
					json.end_object();
					json.key("samples").array();
					for (const auto& row : samples)
					{
						json.object().integer("frame", row.frame).key("values").object();
						for (size_t i = 0; i < probes.size(); ++i) json.integer(probes[i].label, row.values[i]);
						json.end_object().end_object();
					}
					json.end_array();
				}

				if (do_profile && profile_frames > 0 && prof_data.pc_cycles.size() == 65536)
				{
					struct hotspot
					{
						std::string name;
						uint16_t address = 0;
						uint64_t cycles = 0;
						uint64_t hits = 0;
					};
					std::unordered_map<std::string, hotspot> by_sym;
					for (uint32_t pc = 0; pc < 65536; ++pc)
					{
						const uint64_t cyc = prof_data.pc_cycles[pc];
						if (cyc == 0) continue;
						const auto pc16 = static_cast<uint16_t>(pc);
						std::string name;
						uint16_t base_addr = static_cast<uint16_t>(pc16 & 0xFF00);

						// Find which assembled segment (if any) owns this PC so labels from one
						// ORG segment never swallow cycles from another segment or from ROM.
						const lib64::assembled_segment* seg = nullptr;
						for (const auto& s : sym_segments)
						{
							if (pc >= s.origin && pc < static_cast<uint32_t>(s.origin) + s.bytes.size())
							{
								seg = &s;
								break;
							}
						}

						if (!sym_labels.empty() && (sym_segments.empty() || seg != nullptr))
						{
							const auto it = std::upper_bound(sym_labels.begin(), sym_labels.end(), pc16,
							                                 [](const uint16_t a, const auto& p)
							{ return a < p.first; });
							if (it != sym_labels.begin())
							{
								const auto& best = *(it - 1);
								if (!seg || best.first >= seg->origin)
								{
									name = best.second;
									base_addr = best.first;
								}
							}
						}
						if (name.empty() && seg)
						{
							base_addr = seg->origin;
							if (const auto it = sym_exact.find(seg->origin); it != sym_exact.end()) name = it->second;
							else name = std::format("SEG_${:04X}", seg->origin);
						}
						if (name.empty())
						{
							if (pc16 >= 0xE000)
							{
								name = "KERNAL";
								base_addr = 0xE000;
							}
							else if (pc16 >= 0xA000 && pc16 < 0xC000)
							{
								name = "BASIC";
								base_addr = 0xA000;
							}
							else
							{
								name = std::format("${:04X}", base_addr);
							}
						}
						auto& entry = by_sym[name];
						if (entry.name.empty())
						{
							entry.name = name;
							entry.address = base_addr;
						}
						entry.cycles += cyc;
						entry.hits += prof_data.pc_hits[pc];
					}
					std::vector<hotspot> ranked;
					ranked.reserve(by_sym.size());
					for (auto& [_, h] : by_sym) ranked.push_back(std::move(h));
					std::sort(ranked.begin(), ranked.end(),
					          [](const hotspot& a, const hotspot& b) { return a.cycles > b.cycles; });
					if (ranked.size() > static_cast<size_t>(profile_top))
						ranked.resize(static_cast<size_t>(profile_top));

					const double cyc_per_frame = static_cast<double>(prof_data.total_cycles) / profile_frames;
					const double irq_per_frame = static_cast<double>(prof_data.irq_cycles) / profile_frames;
					json.key("profile")
						.object()
						.integer("frames", profile_frames)
						.integer("total_cycles", static_cast<int64_t>(prof_data.total_cycles))
						.number("cycles_per_frame", cyc_per_frame)
						.integer("total_instructions", static_cast<int64_t>(prof_data.total_instructions))
						.integer("irq_count", static_cast<int64_t>(prof_data.irq_count))
						.number("irq_cycles_per_frame", irq_per_frame)
						.integer("max_irq_cycles", static_cast<int64_t>(prof_data.max_irq_cycles))
						.integer("nmi_count", static_cast<int64_t>(prof_data.nmi_count));

					text += std::format("\nProfile ({} frames): {:.0f} cyc/frame, {} IRQs ({:.0f} cyc/frame, max {})",
					                    profile_frames, cyc_per_frame, prof_data.irq_count, irq_per_frame,
					                    prof_data.max_irq_cycles);

					if (prof_data.span.active)
					{
						const auto& sp = prof_data.span;
						const double mean = sp.count > 0 ? static_cast<double>(sp.total_cycles) / sp.count : 0.0;
						const double over_pct = sp.count > 0 ? (100.0 * sp.over_budget / sp.count) : 0.0;
						json.key("span")
							.object()
							.text("start", span_start_label)
							.text("end", span_end_label.empty() ? span_start_label : span_end_label)
							.integer("count", static_cast<int64_t>(sp.count))
							.number("mean_cycles", mean)
							.integer("min_cycles", static_cast<int64_t>(sp.min_cycles))
							.integer("max_cycles", static_cast<int64_t>(sp.max_cycles))
							.integer("over_budget", static_cast<int64_t>(sp.over_budget))
							.number("over_budget_pct", over_pct)
							.end_object();
						text += std::format(
							"\n  Span {} -> {}: {} passes, mean {:.0f} cyc (min {}, max {}), {} over 1-frame budget "
							"({:.1f}%)",
							span_start_label, span_end_label.empty() ? span_start_label : span_end_label, sp.count,
							mean, sp.min_cycles, sp.max_cycles, sp.over_budget, over_pct);
					}

					json.key("hotspots").array();
					for (const auto& h : ranked)
					{
						const double pct = prof_data.total_cycles > 0 ? (100.0 * h.cycles / prof_data.total_cycles)
						                                              : 0.0;
						const double h_cpf = static_cast<double>(h.cycles) / profile_frames;
						const auto loc = g_symbols.locate(h.address);
						json.object()
							.text("symbol", h.name)
							.integer("address", h.address)
							.text("hex", std::format("${:04X}", h.address))
							.number("cycles_per_frame", h_cpf)
							.integer("total_cycles", static_cast<int64_t>(h.cycles))
							.number("pct", pct)
							.integer("hits", static_cast<int64_t>(h.hits));
						if (loc)
						{
							if (!loc->file.empty()) json.text("file", loc->file);
							json.integer("line", loc->line);
						}
						json.end_object();
						text += std::format("\n  {:20} {:6.0f} c/f ({:5.1f}%)", h.name, h_cpf, pct);
					}
					json.end_array().end_object();
				}

				const auto view_text = host.app().agent_view(json, 20);
				text += "\n" + view_text;
				json.end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(runner), ui::agent_tier::write, true);
		}
	}

	void add_c64_debug_tool(ui::agent_host& host)
	{
		// 9. c64_debug: rich side-effect-free inspection of 6510, VIC-II + sprites, vectors, CIA, SID,
		//    symbol-annotated disassembly, stack, execution trace, raw screen/colour dump, and multi-space peek.
		{
			core::mcp::tool dbg;
			dbg.name = "c64_debug";
			dbg.title = "Inspect C64 CPU, VIC-II sprites, vectors, disassembly, stack, trace and memory";
			dbg.description =
				"Side-effect-free snapshot of 6510 registers/flags, banking port $01, IRQ/NMI vectors, VIC-II "
				"mode/raster/scroll/all 8 sprites/collisions, CIA timers, symbol-annotated disassembly (with source "
				"file:line), optional multi-space memory peek (cpu/ram/color/vic/cia1/cia2/sid by address or symbol), "
				"optional stack decode (stack=true), instruction flight-recorder trace (trace=true), and raw 40x25 "
				"screen-code + colour-RAM dump (screen_dump=true).";
			dbg.input_schema =
				R"json({"type":"object","properties":{"address":{"type":"integer","minimum":0,"maximum":65535,"description":"Optional 16-bit C64 address to peek"},"symbol":{"type":"string","description":"Optional symbol or address expression (e.g. 'lives', 'F_X+2', '$D800') to peek"},"length":{"type":"integer","minimum":1,"maximum":4096,"description":"Bytes to peek when address or symbol is given (default 64)"},"space":{"type":"string","enum":["cpu","ram","color","vic","cia1","cia2","sid"],"description":"Address space to peek (default 'cpu')"},"disasm_target":{"type":["integer","string"],"description":"Optional address or symbol to disassemble instead of around PC"},"disasm_lines":{"type":"integer","minimum":1,"maximum":64,"description":"Instructions to disassemble (default 12)"},"stack":{"type":"boolean","description":"Decode the 6502 hardware stack ($0100+SP..$01FF) with candidate JSR call sites"},"trace":{"type":"boolean","description":"Include recent instructions from the flight-recorder trace buffer"},"trace_limit":{"type":"integer","minimum":1,"maximum":256,"description":"Maximum trace entries to include (default 32)"},"screen_dump":{"type":"boolean","description":"Include raw 40x25 screen-code hex rows and colour-RAM nibble rows"}},"additionalProperties":false})json";
			dbg.annotations.read_only = true;
			dbg.annotations.idempotent = true;
			dbg.handler = [](const core::mcp::call_ptr& call)
			{
				lib64::memory_space space = lib64::memory_space::cpu;
				if (!parse_memory_space(call->text("space", "cpu"), space))
					return call->finish(core::mcp::tool_result::error("Unknown memory space."));

				const int len = static_cast<int>(call->number("length").value_or(64));
				const int disasm_count = static_cast<int>(call->number("disasm_lines").value_or(12));
				const bool want_stack = call->flag("stack", false);
				const bool want_trace = call->flag("trace", false);
				const int trace_limit = static_cast<int>(call->number("trace_limit").value_or(32));
				const bool want_screen_dump = call->flag("screen_dump", false);

				lib64::debug_snapshot state{};
				lib64::debug_event last_stop{};
				debug_symbols syms_copy;
				bool want_mem = false;
				uint16_t mem_addr = 0;
				std::string mem_label;
				std::vector<uint8_t> mem;
				std::vector<lib64::disassembly_line> custom_disasm;
				bool use_custom_disasm = false;
				std::vector<uint8_t> stack_bytes;
				struct call_frame
				{
					uint8_t sp_offset = 0;
					uint16_t call_site = 0;
					uint16_t return_pc = 0;
					uint16_t callee = 0;
				};
				std::vector<call_frame> call_frames;
				std::vector<lib64::trace_entry> trace_entries;
				std::array<uint8_t, 1000> raw_screen{};
				std::array<uint8_t, 1000> raw_color{};

				{
					std::lock_guard lock(g_machine_mutex);
					state = g_machine.capture_debug();
					last_stop = g_last_stop;
					syms_copy = g_symbols;

					if (call->has("symbol"))
					{
						std::string err;
						mem_label = call->text("symbol");
						if (!g_symbols.resolve_address(mem_label, mem_addr, err))
							return call->finish(core::mcp::tool_result::error(err));
						want_mem = true;
					}
					else if (call->has("address"))
					{
						mem_addr = static_cast<uint16_t>(*call->number("address"));
						want_mem = true;
					}

					if (want_mem)
					{
						mem.resize(static_cast<size_t>(len));
						for (int i = 0; i < len; ++i)
							mem[static_cast<size_t>(i)] = g_machine.peek(space, static_cast<uint16_t>(mem_addr + i));
					}

					if (call->has("disasm_target") || disasm_count != lib64::disassembly_lines)
					{
						uint16_t start_pc = state.pc;
						if (call->has("disasm_target"))
						{
							std::string expr, err;
							if (!resolve_arg_address(*call, "disasm_target", g_symbols, start_pc, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
						}
						use_custom_disasm = true;
						uint16_t cursor = start_pc;
						for (int i = 0; i < disasm_count; ++i)
						{
							lib64::disassembly_line dl{};
							dl.address = cursor;
							for (int b = 0; b < 3; ++b) dl.bytes[b] = g_machine.peek(static_cast<uint16_t>(cursor + b));
							dl.length = static_cast<uint8_t>(
								lib64::disassemble(cursor, dl.bytes, dl.text, sizeof(dl.text)));
							custom_disasm.push_back(dl);
							cursor = static_cast<uint16_t>(cursor + dl.length);
						}
					}

					if (want_stack)
					{
						const int used = 0xFF - state.sp;
						stack_bytes.reserve(static_cast<size_t>(used));
						for (int off = state.sp + 1; off <= 0xFF; ++off)
						{
							stack_bytes.push_back(
								g_machine.peek(lib64::memory_space::ram, static_cast<uint16_t>(0x0100 + off)));
						}
						for (size_t i = 0; i + 1 < stack_bytes.size(); ++i)
						{
							const uint16_t pushed = static_cast<uint16_t>(stack_bytes[i] | (stack_bytes[i + 1] << 8));
							if (pushed >= 2 && g_machine.peek(static_cast<uint16_t>(pushed - 2)) == 0x20)
							{
								const uint16_t callee = static_cast<uint16_t>(
									g_machine.peek(static_cast<uint16_t>(pushed - 1)) | (g_machine.peek(pushed) << 8));
								call_frames.push_back({static_cast<uint8_t>(state.sp + 1 + i),
								                       static_cast<uint16_t>(pushed - 2),
								                       static_cast<uint16_t>(pushed + 1), callee});
							}
						}
					}

					if (want_trace) trace_entries = g_machine.trace();

					if (want_screen_dump)
					{
						for (uint16_t i = 0; i < 1000; ++i)
						{
							raw_screen[i] = g_machine.peek(lib64::memory_space::ram,
							                               static_cast<uint16_t>(state.screen_base + i));
							raw_color[i] = g_machine.peek(lib64::memory_space::color, i);
						}
					}
				}

				const auto pc_sym = syms_copy.format_symbol(state.pc);
				const auto pc_loc = syms_copy.locate(state.pc);

				core::json::writer json;
				json.object();
				json.key("cpu")
					.object()
					.integer("pc", state.pc)
					.text("pc_hex", std::format("${:04X}", state.pc))
					.integer("a", state.a)
					.integer("x", state.x)
					.integer("y", state.y)
					.integer("sp", state.sp)
					.integer("status", state.status)
					.text("flags", format_flags(state.status))
					.integer("cycles", state.cycles)
					.integer("instructions", state.instructions)
					.boolean("irq_pending", state.irq_pending)
					.boolean("nmi_pending", state.nmi_pending)
					.boolean("halted", state.halted);
				if (!pc_sym.empty()) json.text("symbol", pc_sym);
				if (pc_loc)
				{
					if (!pc_loc->file.empty()) json.text("file", pc_loc->file);
					json.integer("line", pc_loc->line);
					if (!pc_loc->text.empty()) json.text("source_line", pc_loc->text);
				}
				json.end_object();

				json.key("banking")
					.object()
					.integer("port", state.port)
					.boolean("basic", state.basic_on)
					.boolean("kernal", state.kernal_on)
					.boolean("io", state.io_on)
					.boolean("char", state.char_on)
					.boolean("cartridge", state.cart_inserted)
					.end_object();

				const auto write_vec = [&](const char* k, const uint16_t vec)
				{
					const auto sym = syms_copy.format_symbol(vec);
					json.key(k).object().integer("address", vec).text("hex", std::format("${:04X}", vec));
					if (!sym.empty()) json.text("symbol", sym);
					json.end_object();
				};
				json.key("vectors").object();
				write_vec("irq", state.irq_vector);
				write_vec("nmi", state.nmi_vector);
				write_vec("hw_irq", state.hw_irq_vector);
				write_vec("hw_nmi", state.hw_nmi_vector);
				json.end_object();

				json.key("vic")
					.object()
					.text("mode", state.mode)
					.integer("raster", state.raster)
					.integer("raster_compare", state.raster_compare)
					.integer("ctrl1", state.ctrl1)
					.integer("ctrl2", state.ctrl2)
					.integer("mem_ptr", state.mem_ptr)
					.integer("xscroll", state.ctrl2 & 0x07)
					.integer("yscroll", state.ctrl1 & 0x07)
					.integer("border", state.border)
					.integer("background", state.background)
					.integer("vic_bank", state.vic_bank)
					.integer("screen_base", state.screen_base)
					.integer("char_base", state.char_base)
					.integer("bitmap_base", state.bitmap_base)
					.integer("sprite_enable", state.sprite_enable)
					.integer("sprite_sprite_hit", state.sprite_sprite_hit)
					.integer("sprite_bg_hit", state.sprite_bg_hit)
					.integer("vic_irq_enable", state.vic_irq_enable)
					.integer("vic_irq_status", state.vic_irq_status)
					.key("bg_colors")
					.array()
					.integer(state.bg_colors[0])
					.integer(state.bg_colors[1])
					.integer(state.bg_colors[2])
					.end_array()
					.key("sprite_mc")
					.array()
					.integer(state.sprite_mc[0])
					.integer(state.sprite_mc[1])
					.end_array()
					.key("sprites")
					.array();
				for (int i = 0; i < 8; ++i)
				{
					const auto& sp = state.sprites[i];
					json.object()
						.integer("index", i)
						.boolean("enabled", sp.enabled)
						.integer("x", sp.x)
						.integer("y", sp.y)
						.integer("pointer", sp.pointer)
						.integer("data_address", static_cast<uint16_t>(state.vic_bank + sp.pointer * 64))
						.integer("color", sp.color)
						.boolean("multicolor", sp.multicolor)
						.boolean("expand_x", sp.expand_x)
						.boolean("expand_y", sp.expand_y)
						.boolean("behind_bg", sp.behind_bg)
						.end_object();
				}
				json.end_array().end_object();

				json.key("cia").object();
				for (int c = 0; c < 2; ++c)
				{
					json.key(c == 0 ? "cia1" : "cia2")
						.object()
						.integer("timer_a", state.timer[c * 2])
						.boolean("timer_a_running", state.timer_running[c * 2])
						.integer("timer_b", state.timer[c * 2 + 1])
						.boolean("timer_b_running", state.timer_running[c * 2 + 1])
						.integer("icr", state.cia_icr[c])
						.integer("mask", state.cia_mask[c])
						.end_object();
				}
				json.end_object();

				json.key("disassembly").array();
				const int line_count = use_custom_disasm ? static_cast<int>(custom_disasm.size())
				                                         : state.disassembly_count;
				std::string disasm_text;
				for (int i = 0; i < line_count; ++i)
				{
					const auto& line = use_custom_disasm ? custom_disasm[static_cast<size_t>(i)] : state.disassembly[i];
					const bool is_cur = line.address == state.pc;
					const auto lbl = syms_copy.exact_symbol(line.address);
					const auto op_sym = extract_operand_symbol(line, syms_copy);
					const auto loc = syms_copy.locate(line.address);
					std::string raw_hex;
					for (int b = 0; b < line.length; ++b)
					{
						if (b > 0) raw_hex += ' ';
						raw_hex += std::format("{:02X}", line.bytes[b]);
					}
					json.object()
						.integer("address", line.address)
						.text("hex", std::format("${:04X}", line.address))
						.text("bytes", raw_hex)
						.text("text", line.text)
						.boolean("current", is_cur);
					if (!lbl.empty()) json.text("label", lbl);
					if (!op_sym.empty()) json.text("operand_symbol", op_sym);
					if (loc)
					{
						if (!loc->file.empty()) json.text("file", loc->file);
						json.integer("line", loc->line);
						if (!loc->text.empty()) json.text("source_line", loc->text);
					}
					json.end_object();

					disasm_text += std::format("\n{}{:04X}  {:8}  {:14}", is_cur ? ">" : " ", line.address, raw_hex,
					                           line.text);
					if (!lbl.empty()) disasm_text += "  [" + lbl + ":]";
					if (!op_sym.empty()) disasm_text += "  ; " + op_sym;
					if (loc) disasm_text += std::format("  ({}:{})", loc->file, loc->line);
				}
				json.end_array();

				std::string text = std::format(
					"PC ${:04X}{}  A ${:02X} X ${:02X} Y ${:02X} SP ${:02X} SR ${:02X} ({})  VIC {} raster {}/{}  "
					"SPR ${:02X}",
					state.pc, pc_sym.empty() ? "" : " (" + pc_sym + ")", state.a, state.x, state.y, state.sp,
					state.status, format_flags(state.status), state.mode, state.raster, state.raster_compare,
					state.sprite_enable);
				if (state.halted) text += "  [HALTED/JAM]";
				if (last_stop.stopped())
				{
					json.key("last_stop");
					text += "\n" + write_stop_event(json, last_stop, syms_copy);
				}
				text += disasm_text;

				if (want_mem)
				{
					std::string hex;
					std::string ascii;
					for (size_t i = 0; i < mem.size(); ++i)
					{
						if (i > 0) hex += ' ';
						hex += std::format("{:02X}", mem[i]);
						ascii += (mem[i] >= 32 && mem[i] < 127) ? static_cast<char>(mem[i]) : '.';
					}
					json.key("memory")
						.object()
						.text("space", memory_space_name(space))
						.integer("address", mem_addr)
						.text("hex_address", std::format("${:04X}", mem_addr))
						.integer("length", len)
						.text("hex", hex)
						.text("ascii", ascii);
					if (!mem_label.empty()) json.text("symbol", mem_label);
					json.end_object();
					text += std::format("\nMemory [{}] ${:04X} ({} bytes): {}", memory_space_name(space), mem_addr, len,
					                    hex);
				}

				if (want_stack)
				{
					std::string shex;
					for (size_t i = 0; i < stack_bytes.size(); ++i)
					{
						if (i > 0) shex += ' ';
						shex += std::format("{:02X}", stack_bytes[i]);
					}
					json.key("stack")
						.object()
						.integer("sp", state.sp)
						.integer("used", static_cast<int64_t>(stack_bytes.size()))
						.text("hex", shex)
						.key("frames")
						.array();
					for (const auto& cf : call_frames)
					{
						const auto site_sym = syms_copy.format_symbol(cf.call_site);
						const auto callee_sym = syms_copy.format_symbol(cf.callee);
						const auto loc = syms_copy.locate(cf.call_site);
						json.object()
							.integer("stack_offset", cf.sp_offset)
							.integer("call_site", cf.call_site)
							.integer("return_pc", cf.return_pc)
							.integer("callee", cf.callee);
						if (!site_sym.empty()) json.text("call_site_symbol", site_sym);
						if (!callee_sym.empty()) json.text("callee_symbol", callee_sym);
						if (loc)
						{
							if (!loc->file.empty()) json.text("file", loc->file);
							json.integer("line", loc->line);
						}
						json.end_object();
					}
					json.end_array().end_object();
					text += std::format("\nStack ({} bytes used, {} candidate JSR frames): {}", stack_bytes.size(),
					                    call_frames.size(), shex);
				}

				if (want_trace)
				{
					const size_t start_idx = trace_entries.size() > static_cast<size_t>(trace_limit)
					                             ? trace_entries.size() - static_cast<size_t>(trace_limit)
					                             : 0;
					json.key("trace").array();
					text += std::format("\nTrace ({} of {} entries):", trace_entries.size() - start_idx,
					                    trace_entries.size());
					for (size_t i = start_idx; i < trace_entries.size(); ++i)
					{
						const auto& te = trace_entries[i];
						char dis[24] = {};
						(void)lib64::disassemble(te.pc, te.bytes, dis, sizeof(dis));
						const auto sym = syms_copy.format_symbol(te.pc);
						const auto loc = syms_copy.locate(te.pc);
						json.object()
							.integer("pc", te.pc)
							.text("pc_hex", std::format("${:04X}", te.pc))
							.text("text", dis)
							.integer("a", te.a)
							.integer("x", te.x)
							.integer("y", te.y)
							.integer("sp", te.sp)
							.integer("status", te.status)
							.integer("raster", te.raster)
							.integer("cycles", te.cycles);
						if (!sym.empty()) json.text("symbol", sym);
						if (loc)
						{
							if (!loc->file.empty()) json.text("file", loc->file);
							json.integer("line", loc->line);
						}
						json.end_object();
						text += std::format("\n  ${:04X} {:14} A={:02X} X={:02X} Y={:02X} SP={:02X} r={:3}{}", te.pc,
						                    dis, te.a, te.x, te.y, te.sp, te.raster, sym.empty() ? "" : " ; " + sym);
					}
					json.end_array();
				}

				if (want_screen_dump)
				{
					json.key("screen_dump").object().integer("screen_base", state.screen_base).key("codes").array();
					for (int r = 0; r < 25; ++r)
					{
						std::string row_hex;
						row_hex.reserve(80);
						for (int c = 0; c < 40; ++c)
							row_hex += std::format("{:02X}",
							                       raw_screen[static_cast<size_t>(r) * 40 + static_cast<size_t>(c)]);
						json.text(row_hex);
					}
					json.end_array().key("colors").array();
					for (int r = 0; r < 25; ++r)
					{
						std::string row_col;
						row_col.reserve(40);
						for (int c = 0; c < 40; ++c)
							row_col += std::format("{:X}",
							                       raw_color[static_cast<size_t>(r) * 40 + static_cast<size_t>(c)] &
							                           0x0F);
						json.text(row_col);
					}
					json.end_array().end_object();
				}

				json.end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(dbg), ui::agent_tier::read, true);
		}
	}

	void add_c64_memory_tool(ui::agent_host& host)
	{
		// 10. c64_memory: poke memory/chips, set CPU registers, or snapshot/diff memory ranges.
		{
			core::mcp::tool mem_tool;
			mem_tool.name = "c64_memory";
			mem_tool.title = "Write C64 memory or registers, and diff memory regions";
			mem_tool.description =
				"Mutates emulated memory (ram/cpu/color/vic/cia1/cia2/sid by address or symbol) and/or 6510 CPU "
				"registers (pc/a/x/y/sp/status) to set up test states or unit-test routines. Also supports "
				"diff_action='snapshot'|'diff'|'clear' to capture and compare byte-level changes across a memory "
				"range (e.g. zero page $00-$FF).";
			mem_tool.input_schema =
				R"json({"type":"object","properties":{"writes":{"type":"array","description":"Byte sequences to write","items":{"type":"object","properties":{"target":{"type":["integer","string"]},"bytes":{"type":"array","items":{"type":"integer","minimum":0,"maximum":255},"minItems":1},"space":{"type":"string","enum":["ram","cpu","color","vic","cia1","cia2","sid"]}},"required":["target","bytes"],"additionalProperties":false}},"registers":{"type":"object","description":"Optional CPU registers to set","properties":{"pc":{"type":["integer","string"]},"a":{"type":"integer","minimum":0,"maximum":255},"x":{"type":"integer","minimum":0,"maximum":255},"y":{"type":"integer","minimum":0,"maximum":255},"sp":{"type":"integer","minimum":0,"maximum":255},"status":{"type":"integer","minimum":0,"maximum":255}},"additionalProperties":false},"diff_action":{"type":"string","enum":["snapshot","diff","clear"],"description":"Capture or compare a named byte snapshot of a memory region"},"diff_name":{"type":"string","description":"Name for the memory diff snapshot (default 'default')"},"diff_target":{"type":["integer","string"],"description":"Start address or symbol for diff snapshot (default '$0000')"},"diff_length":{"type":"integer","minimum":1,"maximum":65536,"description":"Bytes to capture for diff snapshot (default 256)"},"diff_space":{"type":"string","enum":["cpu","ram","color","vic","cia1","cia2","sid"],"description":"Memory space for diff snapshot (default 'ram')"}},"additionalProperties":false})json";
			mem_tool.handler = [](const core::mcp::call_ptr& call)
			{
				const auto& args = call->arguments();
				int bytes_written = 0;
				bool regs_updated = false;
				lib64::cpu_registers regs{};

				const auto diff_action = call->text("diff_action");
				const auto diff_name = call->text("diff_name", "default");
				struct byte_diff
				{
					uint16_t addr = 0;
					uint8_t old_v = 0;
					uint8_t new_v = 0;
				};
				std::vector<byte_diff> diffs;
				int total_diffs = 0;
				int snap_len = 0;
				uint16_t snap_start = 0;
				lib64::memory_space snap_space = lib64::memory_space::ram;
				debug_symbols syms_copy;

				{
					std::lock_guard lock(g_machine_mutex);
					syms_copy = g_symbols;

					if (args.HasMember("writes") && args["writes"].IsArray())
					{
						for (const auto& w : args["writes"].GetArray())
						{
							uint16_t addr = 0;
							std::string expr, err;
							if (!resolve_json_address(w["target"], g_symbols, addr, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
							lib64::memory_space space = lib64::memory_space::ram;
							if (w.HasMember("space") && w["space"].IsString())
							{
								const std::string_view sname(w["space"].GetString(), w["space"].GetStringLength());
								if (!parse_memory_space(sname, space))
									return call->finish(core::mcp::tool_result::error("Unknown memory space."));
							}
							const auto arr = w["bytes"].GetArray();
							for (rapidjson::SizeType i = 0; i < arr.Size(); ++i)
							{
								g_machine.poke(space, static_cast<uint16_t>(addr + i),
								               static_cast<uint8_t>(arr[i].GetInt() & 0xFF));
								++bytes_written;
							}
						}
					}

					if (args.HasMember("registers") && args["registers"].IsObject())
					{
						const auto& r = args["registers"];
						regs = g_machine.registers();
						if (r.HasMember("pc"))
						{
							std::string expr, err;
							if (!resolve_json_address(r["pc"], g_symbols, regs.pc, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
						}
						if (r.HasMember("a")) regs.a = static_cast<uint8_t>(r["a"].GetInt() & 0xFF);
						if (r.HasMember("x")) regs.x = static_cast<uint8_t>(r["x"].GetInt() & 0xFF);
						if (r.HasMember("y")) regs.y = static_cast<uint8_t>(r["y"].GetInt() & 0xFF);
						if (r.HasMember("sp")) regs.sp = static_cast<uint8_t>(r["sp"].GetInt() & 0xFF);
						if (r.HasMember("status")) regs.status = static_cast<uint8_t>(r["status"].GetInt() & 0xFF);
						g_machine.set_registers(regs);
						regs_updated = true;
					}
					else
					{
						regs = g_machine.registers();
					}

					if (diff_action == "snapshot")
					{
						if (!parse_memory_space(call->text("diff_space", "ram"), snap_space))
							return call->finish(core::mcp::tool_result::error("Unknown diff_space."));
						snap_start = 0;
						if (call->has("diff_target"))
						{
							std::string expr, err;
							if (!resolve_arg_address(*call, "diff_target", g_symbols, snap_start, expr, err))
								return call->finish(core::mcp::tool_result::error(err));
						}
						snap_len = static_cast<int>(call->number("diff_length").value_or(256));
						mem_snapshot ms{snap_space, snap_start, std::vector<uint8_t>(static_cast<size_t>(snap_len))};
						for (int i = 0; i < snap_len; ++i)
							ms.bytes[static_cast<size_t>(i)] = g_machine.peek(snap_space,
							                                                  static_cast<uint16_t>(snap_start + i));
						g_mem_snapshots[diff_name] = std::move(ms);
					}
					else if (diff_action == "diff")
					{
						const auto it = g_mem_snapshots.find(diff_name);
						if (it == g_mem_snapshots.end())
						{
							return call->finish(
								core::mcp::tool_result::error("No memory snapshot named '" + diff_name + "'."));
						}
						const auto& ms = it->second;
						snap_space = ms.space;
						snap_start = ms.start;
						snap_len = static_cast<int>(ms.bytes.size());
						for (size_t i = 0; i < ms.bytes.size(); ++i)
						{
							const auto addr = static_cast<uint16_t>(ms.start + i);
							const uint8_t now = g_machine.peek(ms.space, addr);
							if (now != ms.bytes[i])
							{
								++total_diffs;
								if (diffs.size() < 256) diffs.push_back({addr, ms.bytes[i], now});
							}
						}
					}
					else if (diff_action == "clear")
					{
						g_mem_snapshots.erase(diff_name);
					}

					if (bytes_written > 0 || regs_updated) capture_frame_locked();
				}
				if (bytes_written > 0 || regs_updated)
				{
					present_frame();
					redraw_panel();
				}

				core::json::writer json;
				json.object().integer("bytes_written", bytes_written).boolean("registers_updated", regs_updated);
				json.key("registers")
					.object()
					.integer("pc", regs.pc)
					.integer("a", regs.a)
					.integer("x", regs.x)
					.integer("y", regs.y)
					.integer("sp", regs.sp)
					.integer("status", regs.status)
					.text("flags", format_flags(regs.status))
					.end_object();

				std::string text;
				if (bytes_written > 0) text += std::format("Wrote {} byte(s). ", bytes_written);
				if (regs_updated)
					text += std::format("Regs: PC ${:04X} A ${:02X} X ${:02X} Y ${:02X} SP ${:02X} {}. ", regs.pc,
					                    regs.a, regs.x, regs.y, regs.sp, format_flags(regs.status));

				if (diff_action == "snapshot")
				{
					json.text("diff_action", "snapshot")
						.text("diff_name", diff_name)
						.text("space", memory_space_name(snap_space))
						.integer("start", snap_start)
						.integer("length", snap_len);
					text += std::format("Saved memory snapshot '{}' ({} bytes at ${:04X} [{}]).", diff_name, snap_len,
					                    snap_start, memory_space_name(snap_space));
				}
				else if (diff_action == "diff")
				{
					json.text("diff_action", "diff")
						.text("diff_name", diff_name)
						.integer("changed_count", total_diffs)
						.key("changes")
						.array();
					text += std::format("Diff '{}' ({} byte(s) changed):", diff_name, total_diffs);
					for (const auto& d : diffs)
					{
						const auto sym = syms_copy.format_symbol(d.addr, 0x20);
						json.object()
							.integer("address", d.addr)
							.text("hex", std::format("${:04X}", d.addr))
							.integer("old", d.old_v)
							.integer("new", d.new_v);
						if (!sym.empty()) json.text("symbol", sym);
						json.end_object();
						text += std::format("\n  ${:04X}{}: ${:02X} -> ${:02X}", d.addr,
						                    sym.empty() ? "" : " (" + sym + ")", d.old_v, d.new_v);
					}
					json.end_array();
				}
				else if (diff_action == "clear")
				{
					json.text("diff_action", "clear").text("diff_name", diff_name);
					text += "Cleared memory snapshot '" + diff_name + "'.";
				}
				if (text.empty()) text = "No memory changes requested.";
				json.end_object();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(mem_tool), ui::agent_tier::write, true);
		}
	}

	void add_c64_trap_tool(ui::agent_host& host)
	{
		// 11. c64_trap: symbolic breakpoints, read/write/change watchpoints, BRK/JAM traps, and trace flight recorder.
		{
			core::mcp::tool trap;
			trap.name = "c64_trap";
			trap.title = "Manage C64 breakpoints, watchpoints, BRK/JAM traps and trace";
			trap.description =
				"Adds, lists, removes or clears execution breakpoints and memory watchpoints (read, write, change, "
				"rw, read_change with optional byte value filter), and configures break_on_brk, break_on_jam, and the "
				"instruction trace flight recorder. Symbolic targets (e.g. 'IRQ_HUD', 'lives', 'F_X+1') automatically "
				"rebind to their new addresses when an assembly file is reloaded.";
			trap.input_schema =
				R"json({"type":"object","properties":{"action":{"type":"string","enum":["list","add_breakpoint","add_watchpoint","remove","clear","configure"],"description":"Operation to perform"},"target":{"type":["integer","string"],"description":"Address or symbol expression for add_breakpoint or start of add_watchpoint"},"end":{"type":["integer","string"],"description":"Optional inclusive end address/symbol for add_watchpoint"},"length":{"type":"integer","minimum":1,"maximum":65536,"description":"Optional byte length for add_watchpoint (default 1)"},"kind":{"type":"string","enum":["write","read","change","rw","read_change"],"description":"Memory access kind for add_watchpoint (default 'write')"},"value":{"type":"integer","minimum":0,"maximum":255,"description":"Optional byte value filter for add_watchpoint"},"ignore_count":{"type":"integer","minimum":0,"maximum":1000000,"description":"Skip first N hits before breaking (add_breakpoint)"},"temporary":{"type":"boolean","description":"Auto-remove breakpoint once hit (add_breakpoint)"},"id":{"type":"integer","minimum":1,"description":"Breakpoint or watchpoint id for action='remove'"},"clear_kind":{"type":"string","enum":["all","breakpoints","watchpoints","trace"],"description":"What action='clear' removes (default 'all')"},"break_on_brk":{"type":"boolean","description":"Break before executing BRK ($00) (action='configure')"},"break_on_jam":{"type":"boolean","description":"Break on illegal JAM opcode (action='configure')"},"trace_enabled":{"type":"boolean","description":"Enable/disable instruction flight-recorder ring buffer (action='configure')"},"trace_size":{"type":"integer","minimum":16,"maximum":16384,"description":"Trace ring buffer capacity (action='configure', default 256)"}},"required":["action"],"additionalProperties":false})json";
			trap.handler = [](const core::mcp::call_ptr& call)
			{
				const auto action = call->text("action");
				int created_id = 0;
				std::string note;

				std::vector<lib64::breakpoint> bps;
				std::vector<lib64::watchpoint> wps;
				std::vector<symbolic_bp> sym_bps;
				std::vector<symbolic_wp> sym_wps;
				debug_symbols syms_copy;
				bool brk_on = false, jam_on = true, tr_on = false;
				size_t tr_count = 0;

				{
					std::lock_guard lock(g_machine_mutex);
					if (action == "add_breakpoint")
					{
						uint16_t addr = 0;
						std::string expr, err;
						if (!resolve_arg_address(*call, "target", g_symbols, addr, expr, err))
							return call->finish(core::mcp::tool_result::error(err));
						const bool temp = call->flag("temporary", false);
						const int ignore = static_cast<int>(call->number("ignore_count").value_or(0));
						created_id = g_machine.add_breakpoint(addr, temp, ignore);
						g_symbolic_bps.push_back({created_id, expr, temp, ignore});
						note = std::format("Added breakpoint #{} at ${:04X} ({})", created_id, addr, expr);
					}
					else if (action == "add_watchpoint")
					{
						uint16_t start = 0, end = 0;
						std::string start_expr, end_expr, err;
						if (!resolve_arg_address(*call, "target", g_symbols, start, start_expr, err))
							return call->finish(core::mcp::tool_result::error(err));
						const int length = static_cast<int>(call->number("length").value_or(1));
						if (call->has("end"))
						{
							if (!resolve_arg_address(*call, "end", g_symbols, end, end_expr, err))
								return call->finish(core::mcp::tool_result::error(err));
						}
						else
						{
							end = static_cast<uint16_t>(std::min<uint32_t>(0xFFFFu, start + std::max(1, length) - 1));
						}
						const auto kind_str = call->text("kind", "write");
						uint8_t kind = lib64::watch_kind::write;
						if (kind_str == "read") kind = lib64::watch_kind::read;
						else if (kind_str == "change") kind = lib64::watch_kind::change;
						else if (kind_str == "rw") kind = lib64::watch_kind::read | lib64::watch_kind::write;
						else if (kind_str == "read_change") kind = lib64::watch_kind::read | lib64::watch_kind::change;

						std::optional<uint8_t> match_val;
						if (call->has("value")) match_val = static_cast<uint8_t>(*call->number("value"));

						created_id = g_machine.add_watchpoint(start, end, kind, match_val);
						g_symbolic_wps.push_back(
							{created_id, start_expr, end_expr, call->has("end") ? 0 : length, kind, match_val});
						note = std::format("Added {} watchpoint #{} on ${:04X}-${:04X} ({})", watch_kind_text(kind),
						                   created_id, start, end, start_expr);
					}
					else if (action == "remove")
					{
						if (!call->has("id"))
							return call->finish(core::mcp::tool_result::error("action='remove' requires 'id'."));
						const int id = static_cast<int>(*call->number("id"));
						const bool removed_bp = g_machine.remove_breakpoint(id);
						const bool removed_wp = g_machine.remove_watchpoint(id);
						std::erase_if(g_symbolic_bps, [id](const symbolic_bp& b) { return b.id == id; });
						std::erase_if(g_symbolic_wps, [id](const symbolic_wp& w) { return w.id == id; });
						if (!removed_bp && !removed_wp)
							return call->finish(core::mcp::tool_result::error(
								std::format("No breakpoint or watchpoint with id {}.", id)));
						note = std::format("Removed trap #{}.", id);
					}
					else if (action == "clear")
					{
						const auto ck = call->text("clear_kind", "all");
						if (ck == "all" || ck == "breakpoints")
						{
							g_machine.clear_breakpoints();
							g_symbolic_bps.clear();
						}
						if (ck == "all" || ck == "watchpoints")
						{
							g_machine.clear_watchpoints();
							g_symbolic_wps.clear();
						}
						if (ck == "all" || ck == "trace") g_machine.clear_trace();
						note = "Cleared " + ck + ".";
					}
					else if (action == "configure")
					{
						if (call->has("break_on_brk")) g_machine.set_break_on_brk(call->flag("break_on_brk", false));
						if (call->has("break_on_jam")) g_machine.set_break_on_jam(call->flag("break_on_jam", true));
						if (call->has("trace_enabled") || call->has("trace_size"))
						{
							const bool en = call->has("trace_enabled") ? call->flag("trace_enabled", false)
							                                           : g_machine.trace_enabled();
							const size_t cap = static_cast<size_t>(call->number("trace_size").value_or(256));
							g_machine.set_trace_enabled(en, cap);
						}
						note = "Updated debug trap configuration.";
					}

					// Synchronise g_symbolic_bps with any temporary breakpoints already consumed.
					bps = g_machine.breakpoints();
					wps = g_machine.watchpoints();
					std::erase_if(g_symbolic_bps, [&](const symbolic_bp& sb) {
						return std::none_of(bps.begin(), bps.end(),
						                    [&](const lib64::breakpoint& b) { return b.id == sb.id; });
					});
					sym_bps = g_symbolic_bps;
					sym_wps = g_symbolic_wps;
					syms_copy = g_symbols;
					brk_on = g_machine.break_on_brk();
					jam_on = g_machine.break_on_jam();
					tr_on = g_machine.trace_enabled();
					tr_count = g_machine.trace().size();
				}

				core::json::writer json;
				json.object();
				if (created_id > 0) json.integer("id", created_id);
				json.boolean("break_on_brk", brk_on)
					.boolean("break_on_jam", jam_on)
					.boolean("trace_enabled", tr_on)
					.integer("trace_count", static_cast<int64_t>(tr_count))
					.key("breakpoints")
					.array();
				for (const auto& b : bps)
				{
					std::string expr;
					for (const auto& sb : sym_bps)
						if (sb.id == b.id) expr = sb.expr;
					const auto sym = syms_copy.format_symbol(b.address);
					json.object()
						.integer("id", b.id)
						.integer("address", b.address)
						.text("hex", std::format("${:04X}", b.address))
						.boolean("temporary", b.temporary)
						.integer("ignore_count", b.ignore_count)
						.integer("hits", b.hits);
					if (!expr.empty()) json.text("expr", expr);
					if (!sym.empty()) json.text("symbol", sym);
					json.end_object();
				}
				json.end_array().key("watchpoints").array();
				for (const auto& w : wps)
				{
					std::string expr;
					for (const auto& sw : sym_wps)
						if (sw.id == w.id) expr = sw.start_expr;
					const auto sym = syms_copy.format_symbol(w.start, 0x40);
					json.object()
						.integer("id", w.id)
						.integer("start", w.start)
						.integer("end", w.end)
						.text("kind", watch_kind_text(w.kind))
						.integer("hits", w.hits);
					if (w.match_value) json.integer("value", *w.match_value);
					if (!expr.empty()) json.text("expr", expr);
					if (!sym.empty()) json.text("symbol", sym);
					json.end_object();
				}
				json.end_array().end_object();

				std::string text = note.empty() ? "Debug traps:" : note;
				text += std::format("\nBreakpoints: {}, Watchpoints: {}, break_on_brk={}, break_on_jam={}, trace={} "
				                    "({} entries)",
				                    bps.size(), wps.size(), brk_on ? "on" : "off", jam_on ? "on" : "off",
				                    tr_on ? "on" : "off", tr_count);
				if (action != "list") redraw_panel();
				call->finish(core::mcp::structured_result(std::move(text), json.str()));
			};
			host.add(std::move(trap), ui::agent_tier::write, true);
		}
	}

	void add_c64_snapshot_tool(ui::agent_host& host)
	{
		// 12. c64_snapshot: in-memory deterministic save states for checkpointing and rewinding.
		{
			core::mcp::tool snap;
			snap.name = "c64_snapshot";
			snap.title = "Save or restore in-memory C64 state snapshots";
			snap.description =
				"Saves or restores complete emulated C64 hardware state (RAM, colour RAM, CPU, VIC-II, CIAs, SID, "
				"cartridge, disk) under a named slot without disturbing active breakpoints/watchpoints. Useful for "
				"checkpointing gameplay states, branching tests, and reproducing bugs deterministically.";
			snap.input_schema =
				R"json({"type":"object","properties":{"action":{"type":"string","enum":["save","restore","list","delete"],"description":"Snapshot action"},"name":{"type":"string","minLength":1,"description":"Snapshot slot name (required for save, restore, delete)"}},"required":["action"],"additionalProperties":false})json";
			snap.handler = [&host](const core::mcp::call_ptr& call)
			{
				const auto action = call->text("action");
				const auto name = call->text("name");
				if (action != "list" && name.empty())
					return call->finish(core::mcp::tool_result::error("'name' is required for " + action + "."));

				std::string summary;
				std::vector<std::string> names;
				bool restored = false;

				{
					std::lock_guard lock(g_machine_mutex);
					if (action == "save")
					{
						g_snapshots[name] = g_machine.save_snapshot();
						summary = "Saved snapshot '" + name + "'.";
					}
					else if (action == "restore")
					{
						const auto it = g_snapshots.find(name);
						if (it == g_snapshots.end())
							return call->finish(core::mcp::tool_result::error("No snapshot named '" + name + "'."));
						g_machine.restore_snapshot(it->second);
						g_last_stop = {};
						g_sid_playing.store(g_machine.sid_player_active());
						capture_frame_locked();
						restored = true;
						summary = "Restored snapshot '" + name + "'.";
					}
					else if (action == "delete")
					{
						if (g_snapshots.erase(name) == 0)
							return call->finish(core::mcp::tool_result::error("No snapshot named '" + name + "'."));
						summary = "Deleted snapshot '" + name + "'.";
					}
					for (const auto& [k, _] : g_snapshots) names.push_back(k);
					std::sort(names.begin(), names.end());
				}

				if (restored)
				{
					present_frame();
					redraw_panel();
					update_title();
				}

				core::json::writer json;
				json.object().text("action", action);
				if (!name.empty()) json.text("name", name);
				json.key("snapshots").array();
				for (const auto& n : names) json.text(n);
				json.end_array();
				if (summary.empty()) summary = std::format("{} snapshot(s) saved.", names.size());
				if (restored) summary += "\n" + host.app().agent_view(json, 20);
				json.end_object();
				call->finish(core::mcp::structured_result(std::move(summary), json.str()));
			};
			host.add(std::move(snap), ui::agent_tier::write, true);
		}
	}

	void add_agent_tools(ui::agent_host& host)
	{
		add_c64_open_tool(host);
		add_c64_list_tool(host);
		add_c64_input_tools(host);
		add_c64_sid_tool(host);
		add_c64_step_tool(host);
		add_c64_run_script_tool(host);
		add_c64_debug_tool(host);
		add_c64_memory_tool(host);
		add_c64_trap_tool(host);
		add_c64_snapshot_tool(host);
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
		// The content, which holds the picture, the splitter and the panel: null before init has made it and once
		// final_exit has let it go.
		screen_layout* shown_layout() const { return static_cast<screen_layout*>(content()); }

		bool is_splitter(const core::pointi loc) const
		{
			const auto* const shown = shown_layout();
			return shown && shown->splitter().is_visible() && shown->splitter().bounds.contains(loc);
		}

		bool dispatch_c64_key(const platform::key key, const platform::key_state keys)
		{
			if (key == platform::key::page_up)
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
				if (key == platform::key::up) bit = lib64::joystick_up;
				else if (key == platform::key::down) bit = lib64::joystick_down;
				else if (key == platform::key::left) bit = lib64::joystick_left;
				else if (key == platform::key::right) bit = lib64::joystick_right;
				else if (key == platform::key::space) bit = lib64::joystick_fire;

				if (bit)
				{
					g_joystick.fetch_or(bit);
					if (!g_paused.load()) g_joystick_taps.fetch_or(bit);
					if (key != platform::key::space) return true;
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
			g_debug_mode.store(g_headless ? debug_mode::simple : g_settings.mode);
			g_show_overlays.store(g_settings.overlays);

			// The shell scales these from 100%. The least client holds the picture at its own pixels at any scale,
			// and the panel is measured in pixels, so both are given back at 100%.
			g_dpi = std::max(96, platform::primary_screen_dpi());
			const auto unscaled = [](const int pixels)
			{
				return (pixels * 96 + g_dpi - 1) / g_dpi;
			};
			const auto mode = g_debug_mode.load();
			const int raw_panel = mode == debug_mode::advanced ? default_adv_panel_width() + splitter_width()
			                      : mode == debug_mode::simple ? default_panel_width() + splitter_width()
			                                                   : 0;
			const int panel = raw_panel > 0 ? unscaled(raw_panel) : 0;
			auto& options = initial_options();
			options.client_size = {kFramebufferW * 2 + panel + 96, kFramebufferH * 2 + 80 + kMenuReserve};
			options.minimum_client = {unscaled(kFramebufferW + splitter_width()),
			                          unscaled(kFramebufferH) + kMenuReserve};
			return true;
		}

		std::vector<ui::command_ptr> make_menus() override { return build_menu(); }

		core::mcp::server_info agent_info() override
		{
			return {
				.name = "lib64",
				.version = "0.1.0",
				.instructions =
					"lib64 is a PAL Commodore 64 emulator and 6502 assembly development/debugging workbench "
					"(6510 CPU, VIC-II, SID 6581/8580, dual CIAs, disk device 8, cartridge slot, built-in "
					"two-pass 6502 assembler and BASIC V2 tokenizer). Start with ui_state to read media state "
					"and the 40x25 text screen (or screenshot for graphics/sprites). Use c64_open to load/assemble "
					".asm/.s/.bas/.prg/.p00/.t64/.crt/.sid/.d64/.d71/.d81/.bin files or inline source (with "
					"start='run'|'pause'|'assemble_only', reload=true to rebind symbolic traps, sid_model='6581'|"
					"'8580', symbols_path, and optional export_prg). Use c64_list to browse disk/tape directories, "
					"SID headers or loaded symbols. Use c64_trap for symbolic breakpoints, read/write/change "
					"watchpoints, BRK/JAM traps and the instruction flight recorder; c64_step for frames, "
					"instructions, step_over, step_out, raster line or until; c64_run_script for fast deterministic "
					"input/poke/probe scripts and per-symbol cycle profiling; c64_debug for registers, vectors, "
					"all 8 VIC-II sprites, symbol-annotated disassembly with source lines, stack, trace, screen "
					"dump and multi-space memory peeks; c64_memory for pokes, register edits and memory diffs; "
					"c64_snapshot for instant save/restore states; plus c64_type, c64_wait, c64_joystick and "
					"c64_sid."};
		}

		std::vector<std::pair<std::string, std::string>> agent_help() override
		{
			return {
				{"overview",
			     "Controlling and debugging the Commodore 64 in lib64:\n"
			     "- ui_state returns the loaded media, disk/cartridge flags, SID model, loaded symbol count, "
			     "pause/trap state and (in text modes) the 40x25 text screen.\n"
			     "- c64_open loads or assembles .asm/.s/.bas/.prg/.p00/.t64/.crt/.sid/.d64/.d71/.d81/.bin files or "
			     "inline source text; reload=true re-reads and rebinds symbolic breakpoints/watchpoints.\n"
			     "- c64_list inspects .d64/.d71/.d81/.t64 directories, .sid headers, or queries/resolves loaded symbols.\n"
			     "- c64_trap sets symbolic breakpoints, read/write/change watchpoints (with value filters), BRK/JAM "
			     "traps and the instruction trace ring buffer.\n"
			     "- c64_step pauses and executes exact PAL frames, CPU instructions, step_over (JSR), step_out "
			     "(RTS/RTI), run to VIC-II raster line, cycles, or until an address/symbol.\n"
			     "- c64_run_script runs up to 30,000 PAL frames synchronously with scheduled joystick/key inputs, "
			     "one-shot/repeating pokes, memory probes and a per-symbol cycle + IRQ + main-loop span profiler.\n"
			     "- c64_debug inspects 6510 registers/flags, banking, IRQ/NMI vectors, full VIC-II + 8 sprites, "
			     "symbol/source-annotated disassembly, stack call sites, trace, raw screen+colour dump and "
			     "multi-space memory peek (cpu/ram/color/vic/cia1/cia2/sid).\n"
			     "- c64_memory pokes bytes into any memory space, edits CPU registers, and snapshots/diffs ranges.\n"
			     "- c64_snapshot saves and restores full in-memory C64 states without disturbing traps.\n"
			     "- c64_type, c64_wait, c64_joystick and c64_sid handle interactive BASIC, waits, joysticks and SID."},
				{"assembly",
			     "Developing and debugging 6502 assembly games:\n"
			     "1. Call c64_open with path='...\\game.asm' (use start='pause' to break at entry, sid_model='8580' "
			     "when needed, or start='assemble_only' to check syntax without resetting).\n"
			     "2. Use c64_list to browse/resolve symbols and c64_trap to set breakpoints ('CHECK_HIT') or "
			     "watchpoints ('lives', kind='change') and enable trace_enabled=true.\n"
			     "3. Drive gameplay deterministically with c64_run_script (inputs, pokes, probes, profile=true with "
			     "span_start/span_end) or step with c64_step (frames/instructions/step_over/step_out/raster/until).\n"
			     "4. Save checkpoints with c64_snapshot, inspect sprites/screen/stack/trace with c64_debug, edit the "
			     ".asm file and call c64_open(reload=true) to re-assemble and rebind traps automatically."},
				{"keyboard",
			     "Use c64_type for BASIC and KERNAL screen-editor input (ASCII mapped to PETSCII). For programs that "
			     "scan the keyboard matrix directly, ui_input sends keys by position (Esc=RUN/STOP, PageUp=RESTORE, "
			     "Tab=Commodore key, Home=CLR/HOME, F1..F8). Use c64_joystick or c64_run_script for joystick ports."},
			};
		}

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
			size_t symbol_count = 0;
			lib64::debug_event stop{};
			int song = 0, songs = 0;
			const char* sid_name = "6581";
			{
				std::lock_guard lock(g_machine_mutex);
				symbol_count = g_symbols.all.size();
				stop = g_last_stop;
				sid_name = g_sid_model == lib64::sid_model::mos8580 ? "8580" : "6581";
				if (g_sid_playing.load())
				{
					song = g_machine.sid_song();
					songs = g_machine.sid_song_count();
				}
			}

			json.text("media", g_media).text("kind", media_kind_name(g_media_kind));
			json.boolean("disk", g_disk_inserted).boolean("cartridge", g_cart_inserted).text("arrow_keys", arrows);
			json.boolean("paused", g_paused.load())
				.text("debug_mode", debug_mode_name(g_debug_mode.load()))
				.boolean("debug_panel", debug_visible())
				.boolean("overlays", g_show_overlays.load());
			json.boolean("audio", g_audio_ok.load()).integer("frame", g_emu_frames.load());
			json.text("sid_model", sid_name).integer("symbols", static_cast<int64_t>(symbol_count));

			std::string text = g_media.empty() ? "No media" : g_media + " (" + media_kind_name(g_media_kind) + ")";
			if (g_sid_playing.load())
			{
				json.integer("song", song).integer("songs", songs);
				text += ", sub-tune " + std::to_string(song) + " of " + std::to_string(songs);
			}
			text += std::string(", arrow keys as ") + arrows;
			if (g_paused.load()) text += ", paused";
			if (stop.stopped())
			{
				json.text("last_stop_reason", stop_reason_name(stop.reason)).integer("last_stop_pc", stop.pc);
				text += std::format(" ({} at ${:04X})", stop_reason_name(stop.reason), stop.pc);
			}

			if (const auto screen = screen_lines(); !screen.empty())
			{
				json.text("screen", screen);
				if (listed > 0) text += ". The screen:\n" + screen;
			}
			return text;
		}

		ui::element_ptr make_content() override
		{
			auto screen = std::make_unique<ui::surface_element>(ui::surface_element::style{.whole_multiples = true});
			const ui::surface_element* screen_raw = screen.get();
			auto overlay = std::make_unique<ui::canvas_element>([screen_raw](render::draw_context& dc, core::recti)
			{
				const auto pic = screen_raw->picture_bounds();
				if (!pic.is_empty()) draw_picture_overlay(dc, pic);
			});
			auto splitter = std::make_unique<ui::canvas_element>([](render::draw_context& dc, const core::recti bounds)
			{ dc.draw_rect(bounds, vic_color(11)); });
			auto panel = std::make_unique<ui::surface_element>(ui::surface_element::style{.background = vic_color(6)});
			auto advanced = std::make_unique<advanced_debug_panel>();
			auto content = std::make_unique<screen_layout>(std::move(screen), std::move(overlay), std::move(splitter),
			                                               std::move(panel), std::move(advanced));
			g_content = content->id();
			return content;
		}

		bool start(std::string_view) override
		{
			g_window = window().id();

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

		bool key(const platform::key key, const platform::key_state keys) override
		{
			// Alt combinations belong to the native window/menu handling, not the C64 matrix.
			if (keys.alt) return false;
			return dispatch_c64_key(key, keys);
		}

		bool key_up(const platform::key key, const platform::key_state keys) override
		{
			const auto taken = shell::key_up(key, keys);
			if (key == platform::key::page_up) g_restore_sent.store(false);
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
			g_panel_picture.reset();
			g_window = 0;
			g_content = 0;
		}

		bool on_event(const ui::frame_event& event) override
		{
			return ui::dispatch_or(
				event, [this](const ui::frame_event& e) { return shell::on_event(e); },
				[this](const ui::destroy_event& e)
			{
				shell::on_event(e);
				g_shutting_down.store(true);
				stop_emulation_worker();
				stop_audio();
				g_running.store(false);
			},
				[this](const ui::focus_changed_event& e)
			{
				shell::on_event(e);
				if (!e.has_focus)
				{
					g_dragging = false;
					release_all_keys();
				}
			},
				// Drag the splitter when over it; otherwise forward pointer events to shell so Advanced debugger
				// controls (toolbar buttons, tabs, code/hex scrollbars) work interactively.
				[this](const ui::pointer_move_event& e)
			{
				if (g_dragging && !e.captured) g_dragging = false;
				if (g_dragging)
				{
					const int w = content_bounds().right - e.loc.x - splitter_width();
					if (g_debug_mode.load() == debug_mode::advanced)
					{
						g_adv_panel_w = w;
						g_adv_user_sized = true;
					}
					else g_panel_w = w;
					const int clamped = panel_width(g_client.cx);
					if (g_debug_mode.load() == debug_mode::advanced) g_adv_panel_w = clamped;
					else g_panel_w = clamped;
					frame().layout();
					frame().invalidate();
					frame().set_cursor(platform::cursor::left_right);
					return;
				}
				if (is_splitter(e.loc))
				{
					frame().set_cursor(platform::cursor::left_right);
					return;
				}
				shell::on_event(e);
			},
				[this](const ui::pointer_down_event& e)
			{
				if (e.button == platform::pointer_button::left && is_splitter(e.loc))
				{
					g_dragging = true;
					frame().set_cursor(platform::cursor::left_right);
					return;
				}
				shell::on_event(e);
			},
				[this](const ui::pointer_up_event& e)
			{
				if (g_dragging && e.button == platform::pointer_button::left)
				{
					g_dragging = false;
					frame().set_cursor(is_splitter(e.loc) ? platform::cursor::left_right : platform::cursor::normal);
					return;
				}
				shell::on_event(e);
			}, [this](const ui::pointer_leave_event& e)
			{
				g_dragging = false;
				frame().set_cursor(platform::cursor::normal);
				shell::on_event(e);
			});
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
		// Generous, as a machine busy with other builds and tests can starve the worker: a check that waits in vain
		// fails all the same, and one that is answered returns as soon as it is.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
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
			frame().redraw_now();
			sleep_ms(1);
		}

		const auto& shown = *shown_layout();
		const auto& screen = shown.screen();
		check(g_client.cx > 0 && g_client.cy > 0, "offscreen window reports a client area");
		check(!g_settings_available, "headless test leaves user settings untouched");
		const auto scale = std::max(96, platform::primary_screen_dpi()) / 96.0;
		const int menu_height = content_bounds().top - core::round(content()->padding.cy * frame().scale_factor());
		check(core::round(options().minimum_client.cx * scale) >= kFramebufferW + splitter_width() &&
		          core::round(options().minimum_client.cy * scale) >= kFramebufferH + menu_height,
		      "window minimum preserves framebuffer, splitter and menu bar");
		const auto picture = screen.picture_bounds();
		const int multiple = picture.width() / kFramebufferW;
		check(multiple >= 1 && picture.width() == kFramebufferW * multiple &&
		          picture.height() == kFramebufferH * multiple,
		      "picture is scaled by a whole multiple");
		check(screen.bounds.intersection(picture) == picture, "picture is letterboxed inside its element");
		check(screen.picture() && screen.picture()->dimensions() == core::sizei{kFramebufferW, kFramebufferH} &&
		          g_panel_picture && g_panel_picture->dimensions() == shown.panel().bounds.extent(),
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
		check(drawn(screen.picture()) && drawn(g_panel_picture), "framebuffer and debug panel reach their pictures");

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
			platform::test::temp_files temps;
			const auto p00 = temps.next_path(".p00");
			std::vector<uint8_t> bytes(26, 0);
			std::memcpy(bytes.data(), "C64File", 7);
			bytes.insert(bytes.end(), {0x00, 0xC0, 0xA9, 0x2A, 0x85, 0x02, 0x60});
			if (const auto file = platform::open_file(p00, platform::file_open_mode::create))
				file->write(bytes.data(), bytes.size());
			const auto why = load_file(p00);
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
			const auto screen_texture = std::find_if(draw.textures.begin(), draw.textures.end(),
			                                         [&screen](const auto& texture)
			{ return texture.texture && texture.texture->surface == screen.picture(); });
			check(screen_texture != draw.textures.end() && screen_texture->bounds == screen.picture_bounds(),
			      "repaint draws the screen through render::draw_context");
			check(screen_texture != draw.textures.end() &&
			          screen_texture->texture->format() == core::pixel_format::bgrx8 &&
			          screen.picture()->format() == core::pixel_format::bgrx8,
			      "screen texture uses opaque RGB pixels");
		}
		// The window's own renderer makes the textures again.
		system_event(platform::os_event_type::graphics_device_lost);

		g_end_session_saved = false;
		system_event(platform::os_event_type::session_ending);
		check(g_end_session_saved, "end-session callback saves window settings");

		set_arrow_mode(arrow_mode::cursor);
		check(key_down(platform::key::a, {}), "keyboard app accepts a C64 matrix key");
		wait_for_next_frame();
		check(check_screen_key(1, 2, true), "keyboard app queues a C64 matrix press");
		key_up(platform::key::a, {});
		wait_for_next_frame();
		check(check_screen_key(1, 2, false), "key release lets go of the C64 matrix key");

		check(key_down(platform::key::f1, {}), "F1 reaches the C64 key map");
		wait_for_next_frame();
		check(check_screen_key(0, 4, true), "F1 presses the C64 F1 matrix key");
		key_up(platform::key::f1, {});
		wait_for_next_frame();
		check(check_screen_key(0, 4, false), "key release lets go of the C64 F1 key");

		key_down(platform::key::a, {});
		{
			const ui::menu_scope open;
			idle();
		}
		wait_for_next_frame();
		check(g_held_keys.empty() && check_screen_key(1, 2, false), "an open menu lets go of the C64's keys");
		key_up(platform::key::a, {});

		g_paused.store(true);
		check(key_down(platform::key::page_up, {}), "Page Up reaches the app key handler");
		{
			std::lock_guard lock(g_machine_mutex);
			g_machine.flush_keys();
			check(g_machine.capture_debug().nmi_pending, "Page Up pulses RESTORE through the app");
		}
		key_up(platform::key::page_up, {});
		check(!g_restore_sent.load(), "Page Up's release readies RESTORE again");
		g_paused.store(false);

		key_down(platform::key::f9, {});
		key_down(platform::key::f9, {.repeat = true});
		const bool paused_once = g_paused.load();
		key_up(platform::key::f9, {});
		key_down(platform::key::f9, {});
		key_up(platform::key::f9, {});
		check(paused_once && !g_paused.load(), "a held F9 pauses once, and its next press resumes");

		set_arrow_mode(arrow_mode::joystick1);
		check(key_down(platform::key::up, {}), "joystick direction reaches the app");
		wait_for_next_frame();
		{
			std::lock_guard lock(g_machine_mutex);
			check((g_machine.joystick(1) & lib64::joystick_up) != 0, "joystick mode preserves a short directional tap");
		}
		key_up(platform::key::up, {});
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

		if (const auto& splitter = shown.splitter(); splitter.is_visible())
		{
			// Each drag lays the panel out again, so each press finds the splitter where it now is.
			const auto press = [&splitter]
			{
				return core::pointi{splitter.bounds.left + 1, splitter.bounds.top + 4};
			};
			const int old_panel = g_panel_w;
			send_event(ui::pointer_down_event{{.loc = press(), .keys = {}}});
			auto move = core::pointi{std::max(0, splitter.bounds.left - 16), splitter.bounds.top + 4};
			send_event(ui::pointer_move_event{{.loc = move, .keys = {}, .captured = true}});
			send_event(ui::pointer_up_event{{.loc = move, .keys = {}}});
			check(g_panel_w != old_panel, "debug splitter resizes through ui mouse input");

			// Every button reaches the window's pointer handlers; the left one alone drags the splitter.
			send_event(ui::pointer_down_event{{.loc = press(), .button = platform::pointer_button::right, .keys = {}}});
			check(!g_dragging, "a right press on the splitter does not drag it");

			const int captured_panel = g_panel_w;
			send_event(ui::pointer_down_event{{.loc = press(), .keys = {}}});
			move.x = std::max(0, splitter.bounds.left - 32);
			send_event(ui::pointer_move_event{{.loc = move, .keys = {}}});
			check(g_panel_w == captured_panel, "capture loss clears splitter dragging");

			// Narrower than its default, the panel's lines shrink to fit it.
			send_event(ui::pointer_down_event{{.loc = press(), .keys = {}}});
			move = core::pointi{splitter.bounds.left + default_panel_width() / 2, splitter.bounds.top + 4};
			send_event(ui::pointer_move_event{{.loc = move, .keys = {}, .captured = true}});
			send_event(ui::pointer_up_event{{.loc = move, .keys = {}}});
			check(g_panel_w < default_panel_width(), "the splitter narrows the debug panel below its default");
		}

		// Three debug modes: Play (no panel), Simple (retro panel), Advanced (native tabbed workbench + overlays).
		set_debug_mode(debug_mode::play);
		frame().redraw_now();
		check(!shown.splitter().is_visible() && !shown.panel().is_visible() && !shown.advanced().is_visible(),
		      "Play mode hides splitter and both debugger panels");

		set_debug_mode(debug_mode::advanced);
		frame().redraw_now();
		check(shown.splitter().is_visible() && !shown.panel().is_visible() && shown.advanced().is_visible() &&
		          shown.overlay().is_visible(),
		      "Advanced mode shows native workbench and picture overlays");

		cycle_debug_mode();
		check(g_debug_mode.load() == debug_mode::play, "cycle_debug_mode wraps Advanced -> Play");
		cycle_debug_mode();
		check(g_debug_mode.load() == debug_mode::simple, "cycle_debug_mode advances Play -> Simple");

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
			window().close();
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
	lib64_app app;
	return platform::run(app, argc, argv);
}
