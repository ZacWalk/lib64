/* lib64 by Zac Walker
 *
 * The ROM images lib64 ships (lib64/roms.h), as views of the byte arrays in rom-*.c.
 */

#include "lib64/roms.h"

#include "rom_images.h"

_Static_assert(sizeof c64_rom_kernal == C64_KERNAL_ROM_SIZE, "the KERNAL image is C64_KERNAL_ROM_SIZE bytes");
_Static_assert(sizeof c64_rom_basic == C64_BASIC_ROM_SIZE, "the BASIC image is C64_BASIC_ROM_SIZE bytes");
_Static_assert(sizeof c64_rom_chars == C64_CHARACTER_ROM_SIZE, "the character image is C64_CHARACTER_ROM_SIZE bytes");

c64_roms c64_roms_builtin(void)
{
	c64_roms roms;
	roms.kernal = dd_view_u8_make(c64_rom_kernal, sizeof c64_rom_kernal);
	roms.basic = dd_view_u8_make(c64_rom_basic, sizeof c64_rom_basic);
	roms.characters = dd_view_u8_make(c64_rom_chars, sizeof c64_rom_chars);
	return roms;
}
