#pragma once

// lib64 by Zac Walker
//
// The picture lib64 draws and the colours and characters it draws with. A frame
// and a drawn listing are rows of 32-bit pixels, 0x00RRGGBB: in memory, on the
// little-endian machines lib64 builds for, blue, green, red and an unused byte,
// which is what a B8G8R8X8 texture holds.

#include <array>
#include <cstdint>
#include <span>

namespace lib64
{
	// The VIC-II's visible picture, border included: the 320x200 screen with 32
	// pixels of border either side and 36 above and below.
	inline constexpr int frame_width = 384;
	inline constexpr int frame_height = 272;
	// First PAL raster line shown at row 0 of the framebuffer (screen starts at 51,
	// with 36 border lines above it).
	inline constexpr int first_visible_raster = 15;

	// The C64's sixteen colours, as VICE's default palette has them, 0x00RRGGBB.
	// clang-format off
	inline constexpr std::array<std::uint32_t, 16> palette = {
		0x000000, 0xFFFFFF, 0x68372B, 0x70A4B2,
		0x6F3D86, 0x588D43, 0x352879, 0xB8C76F,
		0x6F4F25, 0x433900, 0x9A6759, 0x444444,
		0x6C6C6C, 0x9AD284, 0x6C5EB5, 0x959595,
	};
	// clang-format on

	// The C64's character ROM: 512 glyphs of eight rows, a byte to a row with its
	// most significant bit leftmost. Screen codes 0-255 are the upper-case and
	// graphics set the C64 starts in, 256-511 the lower- and upper-case set; the
	// second half of each set is the first reversed. For a host that draws text
	// the way the C64 does.
	std::span<const std::uint8_t, 4096> character_rom() noexcept;
}
