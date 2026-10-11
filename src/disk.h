#ifndef C64_DISK_H
#define C64_DISK_H

/* lib64 by Zac Walker
 *
 * A disk image's tracks and sectors, which disk.c reads and disk_image.c writes, and the containers disk_image.c tells
 * apart by their contents. Internal.
 */

#include "c64_base.h"
#include "lib64/media.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	C64_MAX_TRACKS = 80,
	C64_DIR_TRACK_D64 = 18,
	C64_DIR_TRACK_D81 = 40,
	C64_SECTOR_SIZE = 256,
	C64_SECTOR_DATA = 254 /* a sector's bytes after its link to the next */
};

typedef struct c64_disk_geometry
{
	bool known;
	c64_disk_format format;
	uint32_t tracks;
	size_t data_size;
	uint16_t sectors_before[C64_MAX_TRACKS + 1]; /* sectors preceding each track, so an offset is a table lookup */
} c64_disk_geometry;

/* The format from the size alone, so only an exactly sized image is read. */
bool c64_detect_geometry(size_t size, c64_disk_geometry* g);
/* 0 for a track the disk does not have. */
uint32_t c64_sectors_on_track(const c64_disk_geometry* g, uint32_t track);
bool c64_sector_offset(const c64_disk_geometry* g, uint32_t track, uint32_t sector, size_t* result);

bool c64_is_g64(dd_view_u8 file);
bool c64_is_lynx(dd_view_u8 file);
/* Whether file is one part of a four-part Zipcode set, read to its end: its two-byte load address is too little to go
   by. */
bool c64_is_zipcode_part(dd_view_u8 file);

#ifdef __cplusplus
}
#endif

#endif
