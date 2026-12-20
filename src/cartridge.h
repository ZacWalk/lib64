#ifndef C64_SRC_CARTRIDGE_H
#define C64_SRC_CARTRIDGE_H

/* lib64 by Zac Walker
 *
 * C64 cartridge (.CRT) model: hardware types and bank-switching state. A cartridge's chip bytes lie in its CRT image,
 * which the machine holds as its C64_MEDIUM_CART; the chips refer to them by refs within the image, so the cartridge is
 * plain data.
 */

#include "c64_base.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct c64_machine_state c64_machine_state;

/* C64 cartridge hardware types (the subset with bank-switching support), as the .CRT format's 16-bit hardware type
   numbers them. */
enum
{
	C64_CART_NORMAL = 0,
	C64_CART_ACTION_REPLAY = 1,
	C64_CART_FINAL_CARTRIDGE_III = 3,
	C64_CART_SIMONS_BASIC = 4,
	C64_CART_OCEAN_TYPE_1 = 5,
	C64_CART_FUN_PLAY = 7,
	C64_CART_SUPER_GAMES = 8,
	C64_CART_ATOMIC_POWER = 9,
	C64_CART_EPYX_FASTLOAD = 10,
	C64_CART_WESTERMANN = 11,
	C64_CART_FINAL_CARTRIDGE_I = 13,
	C64_CART_C64_GAME_SYSTEM = 15,
	C64_CART_WARPSPEED = 16,
	C64_CART_DINAMIC = 17,
	C64_CART_ZAXXON = 18,
	C64_CART_MAGIC_DESK = 19,
	C64_CART_COMAL_80 = 21,
	C64_CART_ROSS = 23,
	C64_CART_EASYFLASH = 32,
	C64_CART_RGCD = 57
};

enum
{
	/* The most CHIP packets a cartridge keeps: a packet past this ends the parse. */
	C64_CART_MAX_CHIPS = 512
};

/* A single ROM/RAM chip bank parsed from a CHIP packet in a .CRT file. data is within the CRT image: the chip's bytes are
   data.len bytes from data.off in it. */
typedef struct c64_cart_chip
{
	uint16_t bank_number;
	uint16_t load_address;
	uint32_t size;
	dd_ref data;
} c64_cart_chip;

/* The cartridge: the parsed banks, the banks now mapped, the lines the cartridge drives and the EasyFlash state. */
typedef struct c64_cartridge
{
	bool enabled;
	uint8_t pad0[3];
	int32_t exrom; /* /EXROM line, active low (0 = asserted) */
	int32_t game;  /* /GAME line, active low (0 = asserted) */
	int32_t hw_type;
	int32_t header_exrom;
	int32_t header_game;
	uint32_t chip_count;
	c64_cart_chip chips[C64_CART_MAX_CHIPS];
	int32_t current_bank;
	int32_t roml_index;
	int32_t romh_index;
	uint8_t easyflash_ram[256];
	uint8_t easyflash_control;
	uint8_t name_len;
	uint8_t name[32]; /* the name in the header, up to its NUL */
} c64_cartridge;

/* Empties a cartridge: no chips, no banks mapped, both lines released. */
void c64_cart_clear(c64_cartridge* c);

static inline bool c64_cart_has_roml(const c64_cartridge* c)
{
	return c->roml_index >= 0;
}

static inline bool c64_cart_has_romh(const c64_cartridge* c)
{
	return c->romh_index >= 0;
}

/* Parses a .CRT image into the state's cartridge and holds the image as the machine's C64_MEDIUM_CART. DD_UNSUPPORTED
   without the signature, DD_TRUNCATED when cut short of its header or holding no CHIP packet, DD_MALFORMED when the
   header's length is out of range. The whole image is checked before anything changes, so a failure leaves the cartridge
   as it was. */
dd_status c64_cart_load(c64_machine_state* s, dd_view_u8 image);
/* Puts the loaded cartridge back to its start: bank 0, the header's lines, EasyFlash RAM cleared. */
void c64_cart_reset(c64_machine_state* s);
/* Takes the cartridge out: no banks, no image, both lines released. */
void c64_cart_eject(c64_machine_state* s);
/* Whether a cartridge's state refers only inside an image of image_len bytes, as a restored snapshot must. */
bool c64_cart_fits(const c64_cartridge* c, uint64_t image_len);

/* ROML ($8000-$9FFF) / ROMH ($A000-$BFFF or $E000-$FFFF) fetch. True and out set when the cartridge serves the address. A
   chip smaller than its window repeats through it. */
bool c64_cart_read(const c64_machine_state* s, uint16_t addr, uint8_t* out);
/* A CPU read of ROML, which on some hardware also switches banks. */
void c64_cart_touch_roml(c64_machine_state* s, uint16_t addr);
/* What the VIC-II fetches at $3000-$3FFF of its bank in Ultimax mode: the top 4K of ROMH. False outside Ultimax mode. */
bool c64_cart_vic_read(const c64_machine_state* s, uint16_t vic_address, uint8_t* out);
/* I/O window ($DE00-$DFFF) accesses. Some cartridges bank-switch on read. */
bool c64_cart_read_io(c64_machine_state* s, uint16_t addr, uint8_t* out);
void c64_cart_write_io(c64_machine_state* s, uint16_t addr, uint8_t value);

#ifdef __cplusplus
}
#endif

#endif
