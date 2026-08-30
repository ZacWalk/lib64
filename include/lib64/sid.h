#pragma once

// lib64 by Zac Walker
//
// SID tunes and the SID chip as a host sees them: the clocks the machine runs
// at, a PSID/RSID tune's header, and what a SID monitor shows. A tune is played
// by lib64::machine::load_sid (machine.h).

#include "lib64/result.h"

#include <cstdint>
#include <span>
#include <string>

namespace lib64
{
	// The CPU clock a PAL C64 runs at, and an NTSC one's. The machine is PAL; a
	// tune whose header asks for NTSC has its SID clocked at the NTSC rate, so it
	// keeps its pitch.
	inline constexpr std::uint32_t pal_clock_hz = 985248;
	inline constexpr std::uint32_t ntsc_clock_hz = 1022727;

	// The two SID models. They differ in their filters and their output level.
	enum class sid_model : std::uint8_t
	{
		mos6581,
		mos8580,
	};

	// A PSID or RSID tune's header, as read_sid_tune reads it: enough to list or
	// index a tune without playing it. The text fields are trimmed, with anything
	// unprintable as a space.
	struct sid_tune
	{
		bool rsid = false;
		int version = 0;
		std::string title;
		std::string author;
		std::string released;
		int songs = 1;                  // 1-256
		int start_song = 1;             // 1-based, within 1..songs
		bool chip_8580 = false;         // the model the header asks for; otherwise a 6581
		bool ntsc = false;              // the clock the header asks for; otherwise PAL
		std::uint16_t load_address = 0; // where the tune's image lands, after an address embedded in it
		std::uint16_t init_address = 0;
		std::uint16_t play_address = 0; // 0 when the tune installs its own interrupt
	};

	// Reads a tune's header. Accepts exactly the files load_sid plays: unrecognised
	// without a PSID or RSID signature, truncated when cut short of its header or
	// of the program it holds, malformed when the program would not fit in memory.
	result<sid_tune> read_sid_tune(std::span<const std::uint8_t> file);

	// What a SID monitor shows. The chip's registers are write-only, so regs holds
	// the last value the CPU wrote to each; envelope is each voice's live level,
	// which advances only while audio is generated; writes counts the CPU's writes
	// to each register over the machine's life, so the difference between two
	// snapshots is the activity between them.
	struct sid_snapshot
	{
		std::uint8_t regs[32] = {};
		std::uint8_t envelope[3] = {};
		std::uint32_t writes[32] = {};
	};
}
