#ifndef C64_SRC_VIC_H
#define C64_SRC_VIC_H

typedef struct c64_machine_state c64_machine_state;

/* lib64 by Zac Walker
 *
 * VIC-II raster renderer interface: the frame buffer's dimensions and the register addresses the renderer reads, and
 * the two entry points tick_vic calls. Internal: lib64's sources and its test suite include it; a host never does.
 */

#include "lib64/video.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* Frame buffer dimensions (visible picture including border): a full C64 display fits as 320x200 screen plus
	   border. */
	C64_VIC_FB_WIDTH = C64_FRAME_WIDTH,
	C64_VIC_FB_HEIGHT = C64_FRAME_HEIGHT,
	/* VIC-II raster line shown at the top of the visible frame buffer. Screen content starts at raster 51; we show 36
	   border lines above it. */
	C64_VIC_FIRST_VISIBLE_RASTER = C64_FIRST_VISIBLE_RASTER,
	/* VIC-II register addresses. */
	C64_VIC_CTRL1 = 0xD011,  /* ECM/BMM/DEN/RSEL/YSCROLL + raster bit 8 */
	C64_VIC_CTRL2 = 0xD016,  /* MCM/CSEL/XSCROLL */
	C64_VIC_MEMORY = 0xD018, /* video matrix + char/bitmap base */
};

/* Render one VIC-II raster line (0-311) into the machine's picture, as the chip's state stands halfway across it (tick_vic
   calls it there): the character row the bad lines fetched, which a bad line fetches here, the pixel row RC counts,
   idle state's byte at $3FFF, and the sprites shown on the line. */
void c64_vic_render_scanline(c64_machine_state* s, int32_t raster_line);

/* A sprite's p- and s-accesses, in its own cycles (tick_vic calls it there): its pointer, from the video matrix as it
   stands then, and the row at MC, which the next line shows. */
void c64_vic_fetch_sprite(c64_machine_state* s, uint32_t sprite);

#ifdef __cplusplus
}
#endif

#endif
