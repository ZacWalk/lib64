#ifndef LIB64_VIDEO_H
#define LIB64_VIDEO_H

/* lib64 by Zac Walker
 *
 * The picture lib64 draws and the colours it draws with. A frame and a drawn listing are DD_PIXEL_BGRX8 pixels,
 * 0x00RRGGBB in a uint32_t: in memory, on the little-endian machines lib64 builds for, blue, green, red and an unused
 * byte. The character generator a listing is drawn with is the characters ROM of a c64_roms (machine.h); its 512 glyphs
 * are eight rows each, a byte to a row with its most significant bit leftmost, screen codes 0-255 the upper-case and
 * graphics set the C64 starts in and 256-511 the lower- and upper-case set, the second half of each set the first
 * reversed.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* The VIC-II's visible picture, border included: the 320x200 screen with 32 pixels of border either side and 36
	   above and below. */
	C64_FRAME_WIDTH = 384,
	C64_FRAME_HEIGHT = 272,
	/* The PAL raster line shown at the picture's top row: the screen starts at 51, with 36 border lines above it. */
	C64_FIRST_VISIBLE_RASTER = 15,
	C64_PALETTE_SIZE = 16
};

/* The C64's sixteen colours, as VICE's default palette has them, 0x00RRGGBB. */
extern const uint32_t c64_palette[C64_PALETTE_SIZE];

#ifdef __cplusplus
}
#endif

#endif
