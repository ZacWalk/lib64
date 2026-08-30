#pragma once

// lib64 by Zac Walker
//
// A Commodore 64 disk, tape, cartridge or program listed as the C64 lists a
// disk's directory, with the name the image gives itself, and the listing drawn
// in the C64's own characters.

#include "lib64/media.h"
#include "lib64/result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace lib64
{
	// One row of a listing: a file's size in blocks, its name in quotes and its
	// type.
	struct listing_row
	{
		// The row as plain text, a character for each screen code: PETSCII's letters,
		// shifted ones too, digits and punctuation as ASCII, and its graphics and
		// control characters as spaces, so the text lines up with what is drawn.
		std::string text;
		// The row as the C64 draws it: a screen code for each character.
		std::vector<std::uint8_t> screen_codes;
		// The file's name as the image stores it, what autostart takes to start
		// exactly this file: its PETSCII bytes up to the first $A0 or NUL, and for a
		// tape without the spaces it is padded with; empty for a PRG, which has no
		// name.
		std::vector<std::uint8_t> name;
		// The directory's type byte for a disk, tape or P00 ($82 a program, $80 a DEL
		// entry), and $99 for a cartridge.
		std::uint8_t file_type = 0;
		// Whether autostart starts what the row names: a program on a disk, any file
		// on a tape, the cartridge or the program file.
		bool runs = false;
	};

	struct media_listing
	{
		media_kind kind = media_kind::unknown;
		// One row for each file, in the order the image holds them, and at most 512
		// however long a damaged directory runs: 4,096 pixels drawn.
		std::vector<listing_row> rows;
		// The longest row's length in characters.
		std::uint32_t columns = 0;
		// The name the image gives itself, as plain text the way a row's is, without
		// the padding around it: a disk's from its header, which the C64 lists above
		// the directory; a tape's from its header; a cartridge's, which its header
		// holds as ASCII, in its own case; a P00's. Empty for a PRG, which has no
		// name, and for an image that names itself nothing.
		std::string title;

		// The size draw_listing draws it at: eight pixels square for each character.
		std::uint32_t width() const noexcept { return columns * 8; }
		std::uint32_t height() const noexcept { return static_cast<std::uint32_t>(rows.size()) * 8; }
	};

	// Lists a disk's directory, a tape's, a cartridge as one row by its name, or a
	// P00 or PRG as one program, told apart as identify tells them. Unrecognised
	// for a SID tune or anything identify does not know, truncated for a P00 or a
	// tape cut short of its header. A disk or tape whose directory holds nothing
	// lists no rows.
	result<media_listing> list_media(std::span<const std::uint8_t> file);

	// Draws a listing as the C64 shows it: each character an 8x8 glyph of the
	// C64's upper-case and graphics set (video.h), in foreground on background,
	// 0x00RRGGBB. The rows are `stride` pixels apart in `pixels`, which must hold
	// width() by height() of them; too_small when it does not, and nothing is
	// written past them.
	result<> draw_listing(const media_listing& listing, std::span<std::uint32_t> pixels, std::size_t stride,
	                      std::uint32_t foreground, std::uint32_t background) noexcept;
}
