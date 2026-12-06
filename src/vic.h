#pragma once

#include <cstdint>

#include "lib64/video.h"

// lib64 by Zac Walker
//
// VIC-II raster renderer interface: frame buffer dimensions and register
// addresses used by the per-scanline renderer in vic.cpp.

namespace lib64
{
	struct machine_state;

	// Frame buffer dimensions (visible picture including border): a full C64
	// display fits as 320x200 screen plus border.
	constexpr int VIC_FB_WIDTH = frame_width;
	constexpr int VIC_FB_HEIGHT = frame_height;

	// VIC-II raster line shown at the top of the visible frame buffer. Screen
	// content starts at raster 51; we show 36 border lines above it.
	constexpr int VIC_FIRST_VISIBLE_RASTER = first_visible_raster;

	// VIC-II register addresses.
	constexpr uint16_t VIC_CTRL1 = 0xD011;  // ECM/BMM/DEN/RSEL/YSCROLL + raster bit 8
	constexpr uint16_t VIC_CTRL2 = 0xD016;  // MCM/CSEL/XSCROLL
	constexpr uint16_t VIC_MEMORY = 0xD018; // video matrix + char/bitmap base

	// Render one VIC-II raster line (0-311) into s->framebuffer, as the chip's
	// state stands halfway across it (tick_vic calls it there): the character row
	// the bad lines fetched, which a bad line fetches here, the pixel row RC
	// counts, idle state's byte at $3FFF, and the sprites shown on the line.
	void vic_render_scanline(machine_state* s, int raster_line);

	// A sprite's p- and s-accesses, in its own cycles (tick_vic calls it there):
	// its pointer, from the video matrix as it stands then, and the row at MC,
	// which the next line shows.
	void vic_fetch_sprite(machine_state* s, int sprite);
}
