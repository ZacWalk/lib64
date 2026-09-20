#ifndef C64_SRC_ROM_IMAGES_H
#define C64_SRC_ROM_IMAGES_H

/* lib64 by Zac Walker
 *
 * The ROM images src/rom-*.c hold as byte arrays, for roms.c (lib64::roms). Internal; frozen: their bytes never change.
 */

#include <stdint.h>

extern const uint8_t c64_rom_kernal[8192];
extern const uint8_t c64_rom_basic[8192];
extern const uint8_t c64_rom_chars[4096];

#endif
