// lib64 by Zac Walker
//
// The host library's suite (lib64/host/): a machine run on a thread of its
// own as a host runs it, the keys a host keeps for itself, and a tune rendered
// as a host's player reads it.

#include "lib64/host/session.h"
#include "lib64/host/sid_render.h"
#include "lib64/machine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
	struct test_runner
	{
		int failures = 0;
		int checks = 0;

		void check(const bool result, const std::string_view name)
		{
			++checks;
			std::cout << (result ? "PASS " : "FAIL ") << name << '\n';
			if (!result) ++failures;
		}
	};

	core::file_path fixture(const std::string_view name)
	{
		const auto path = (std::filesystem::path(__FILE__).parent_path() / name).u8string();
		return core::file_path(std::string_view(reinterpret_cast<const char*>(path.data()), path.size()));
	}

	// Waits for a condition the machine's thread brings about, for at most a generous while.
	template <typename Condition> bool eventually(const Condition& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline) return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return true;
	}

	// A session started as a host starts one runs the program on its own thread, publishing each picture and saying
	// so as it does, and stops when asked; a host that makes the thread itself is asked for one named "emulator".
	void test_session_thread(test_runner& tests)
	{
		{
			lib64::host::session machine(fixture("example.prg"), {});
			std::atomic<int> told = 0;
			machine.start({}, [&told] { ++told; });

			tests.check(eventually([&] { return machine.running(); }), "a session's machine runs on its own thread");
			tests.check(eventually([&] { return told.load() > 0; }), "it says when it publishes a picture");

			std::uint64_t number = 0;
			const auto picture = machine.frame(number);
			tests.check(picture != nullptr && number > 0 &&
			                picture->dimensions() ==
			                    core::sizei(lib64::host::session::picture_width, lib64::host::session::picture_height),
			            "the picture is the whole screen and its border");

			machine.stop();
			tests.check(eventually([&] { return machine.state() == lib64::host::session::status::stopped; }),
			            "stopping it ends the machine");
		}

		lib64::host::session machine(fixture("example.prg"), {});
		std::vector<std::string> asked;
		machine.start({}, {},
		              [&asked](const std::string_view name, const std::function<void(platform::worker_thread&)>&)
		{
			asked.emplace_back(name);
			return platform::worker_thread_ptr{};
		});
		tests.check(asked.size() == 1 && asked.front() == "emulator", "a host's own thread is asked for by name");
		tests.check(machine.state() == lib64::host::session::status::starting, "and nothing runs without it");

		lib64::host::session missing(fixture("no-such-file.prg"), {});
		lib64::machine untouched;
		tests.check(!missing.boot(untouched), "a file that cannot be read does not boot");
	}

	// Escape is the host's, to leave the machine, so RUN/STOP is on Pause and F9, and Page Up is RESTORE, which is no
	// key of the matrix.
	void test_host_keys(test_runner& tests)
	{
		tests.check(!lib64::host::c64_key(platform::key::escape).has_value(), "Escape is the host's");
		tests.check(lib64::host::c64_key(platform::key::pause) == lib64::key::run_stop &&
		                lib64::host::c64_key(platform::key::f9) == lib64::key::run_stop,
		            "Pause and F9 are RUN/STOP");

		lib64::host::session machine(fixture("example.prg"), {});
		lib64::machine m;
		tests.check(machine.boot(m), "the program boots");

		lib64::host::keyboard keys;
		std::vector<std::int16_t> pcm(lib64::host::session::max_frame_samples);
		tests.check(keys.press(machine, platform::key::pause, false), "RUN/STOP is taken");
		machine.frame(m, pcm.data(), false);
		tests.check(m.key_held(7, 7), "and held where the C64 has it");

		keys.release_all(machine);
		tests.check(keys.press(machine, platform::key::page_up, false), "RESTORE is taken");
		machine.frame(m, pcm.data(), false);
		auto held = false;
		for (int row = 0; row < 8; ++row)
			for (int col = 0; col < 8; ++col) held = held || m.key_held(row, col);
		tests.check(!held, "and holds no key of the matrix");
		tests.check(!keys.press(machine, platform::key::escape, false), "Escape is left to the host");
	}

	// A tune rendered as a player reads it: its header's texts and details, its samples - the same however often they
	// are read - and each frame's registers kept beside them; it ends where it is told, and a tune heard to repeat is
	// heard through once and faded.
	void test_sid_render(test_runner& tests)
	{
		using namespace lib64::host;

		const auto render = std::make_shared<sid_tune_render>(fixture("cybernoid.sid"), 0, 4.0);
		tests.check(render->load(), "a tune loads");
		const auto details = render->details();
		tests.check(!details.title.empty() && !details.author.empty(), "its header names it and its author");
		tests.check(details.songs >= 1 && details.song >= 1 && details.song <= details.songs,
		            "it plays one of its tunes");
		tests.check(details.clock_hz == (details.ntsc ? lib64::ntsc_clock_hz : lib64::pal_clock_hz),
		            "at the clock it asks for");
		tests.check(render->sample_count() == 4ull * sid_sample_rate, "it is as long as it is declared");

		std::vector<std::int16_t> first(sid_sample_rate);
		tests.check(render->read(0, first.data(), first.size()) == first.size(), "a second of it renders");
		auto sounds = false;
		for (const auto s : first) sounds = sounds || s != 0;
		tests.check(sounds, "and it sounds");

		std::vector<std::int16_t> again(1000);
		tests.check(render->read(20000, again.data(), again.size()) == again.size() &&
		                std::equal(again.begin(), again.end(), first.begin() + 20000),
		            "going back reads what was rendered");

		sid_frame_state frame;
		tests.check(render->frame_at(0.5, frame), "the chip's state is kept for each frame");
		tests.check(!render->frame_at(3.0, frame), "but not for one not yet rendered");

		render->set_length({sid_tune_length::ending::falls_silent, 0.5});
		tests.check(render->end_found() && std::abs(render->end_seconds() - 0.5) < 0.001, "a scan ends the tune");
		std::vector<std::int16_t> after(100);
		render->read(static_cast<std::uint64_t>(0.6 * sid_sample_rate), after.data(), after.size());
		auto silent = true;
		for (const auto s : after) silent = silent && s == 0;
		tests.check(silent, "and it is silent after its end");

		tests.check(sid_heard_seconds({sid_tune_length::ending::repeats, 60.0}) == 60.0 + sid_fade_seconds,
		            "a tune that repeats is heard through once and faded");
		tests.check(sid_heard_seconds({}) == sid_tune_seconds, "and one the scan cannot tell for the usual span");

		tests.check(!sid_tune_render(fixture("no-such-file.sid"), 0).load(), "a missing file is no tune");
		tests.check(!sid_tune_render(fixture("example.prg"), 0).load(), "nor is a program");
	}

	// A header's texts are ISO-8859-1, which a composer's name needs for its accents.
	void test_sid_texts(test_runner& tests)
	{
		std::vector<std::uint8_t> header(0x7C, 0);
		const std::string_view title = "Tune";
		std::ranges::copy(title, header.begin() + 0x16);
		header[0x36] = 'J';
		header[0x37] = 0xF8; // ø
		header[0x38] = 'r';
		const auto texts = lib64::host::read_sid_header_texts({header.data(), header.size()});
		tests.check(texts.title == "Tune", "the title");
		tests.check(texts.author == "J\xC3\xB8r", "an accented author in UTF-8");
		tests.check(lib64::host::sid_note_name(0x1D45, lib64::pal_clock_hz) == "A4", "a voice's note");
		tests.check(lib64::host::sid_waveform_name(0x41) == "PULSE", "and its waveform");
		tests.check(lib64::host::sid_chip_name(true) == "MOS 8580", "the chip");
	}
}

int main()
{
	platform::set_ui_thread();
	core::set_app_name("lib64-host-tests");
	const platform::thread_init thread;

	test_runner tests;
	test_session_thread(tests);
	test_host_keys(tests);
	test_sid_render(tests);
	test_sid_texts(tests);

	std::cout << tests.checks - tests.failures << " of " << tests.checks << " checks passed\n";
	return tests.failures == 0 ? 0 : 1;
}
