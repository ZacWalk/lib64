/* lib64 by Zac Walker
 *
 * C64 cartridges (cartridge.h): a CRT image's CHIP packets parsed in place, the banks each hardware type maps, and the
 * bank switching its I/O window drives.
 */

#include "cartridge.h"

#include "machine_state.h"

#include <string.h>

enum
{
	CRT_HEADER_MIN = 0x40,
	CHIP_HEADER = 16
};

static uint16_t be16(dd_view_u8 image, size_t at)
{
	return (uint16_t)((uint32_t)c64_view_u8_at(image, at) << 8 | c64_view_u8_at(image, at + 1));
}

static uint32_t be32(dd_view_u8 image, size_t at)
{
	return (uint32_t)be16(image, at) << 16 | be16(image, at + 2);
}

static dd_view_u8 chip_bytes(const c64_machine_state* s, const c64_cart_chip* chip)
{
	return c64_view_u8_sub(c64_medium_bytes(s, C64_MEDIUM_CART), chip->data.off, chip->data.len);
}

void c64_cart_clear(c64_cartridge* c)
{
	memset(c, 0, sizeof *c);
	c->exrom = 1;
	c->game = 1;
	c->header_exrom = 1;
	c->header_game = 1;
	c->roml_index = -1;
	c->romh_index = -1;
}

bool c64_cart_fits(const c64_cartridge* c, uint64_t image_len)
{
	if (c->chip_count > (uint32_t)C64_CART_MAX_CHIPS || c->roml_index < -1 || c->romh_index < -1 ||
	    c->roml_index >= (int32_t)c->chip_count || c->romh_index >= (int32_t)c->chip_count || c->name_len > 32 ||
	    (uint32_t)c->exrom > 1 || (uint32_t)c->game > 1 || (uint32_t)c->header_exrom > 1 ||
	    (uint32_t)c->header_game > 1)
	{
		return false;
	}
	for (uint32_t i = 0; i < c->chip_count; ++i)
	{
		const c64_cart_chip* chip = &c->chips[i];
		if (chip->data.len != chip->size || (uint64_t)chip->data.off + chip->data.len > image_len)
		{
			return false;
		}
	}
	return true;
}

static void update_bank_mapping(c64_cartridge* c)
{
	c->roml_index = -1;
	c->romh_index = -1;

	for (int32_t i = 0; i < (int32_t)c->chip_count; i++)
	{
		const c64_cart_chip* bank = &c->chips[i];

		/* Zaxxon's 4K ROML never switches; reading it picks the ROMH bank. */
		if (c->hw_type == C64_CART_ZAXXON && bank->load_address == 0x8000)
		{
			c->roml_index = i;
			continue;
		}
		if ((int32_t)bank->bank_number != c->current_bank)
		{
			continue;
		}

		if (bank->load_address == 0x8000)
		{
			c->roml_index = i;
			/* A 16KB bank supplies ROMH as well (data at offset $2000). */
			if (bank->size == 16384)
			{
				c->romh_index = i;
			}
		}
		else if (bank->load_address == 0xA000)
		{
			c->romh_index = i;
		}
		else if (bank->load_address == 0xE000 || bank->load_address == 0xF000)
		{
			c->romh_index = i;
		}
	}
}

static void get_mem_config(const c64_cartridge* c, int32_t* roml_addr, int32_t* romh_addr)
{
	/* clang-format off */
	if (c->exrom == 0 && c->game == 1) { *roml_addr = 0x8000; *romh_addr = -1; }        /* 8K */
	else if (c->exrom == 0 && c->game == 0) { *roml_addr = 0x8000; *romh_addr = 0xA000; } /* 16K */
	else if (c->exrom == 1 && c->game == 0) { *roml_addr = 0x8000; *romh_addr = 0xE000; } /* Ultimax */
	else { *roml_addr = -1; *romh_addr = -1; }                                            /* off */
	/* clang-format on */
}

/* A byte of the ROMH chip mapped now, at an offset into its 8K window. */
static bool romh_byte(const c64_machine_state* s, const c64_cartridge* c, int32_t offset, uint8_t* out)
{
	if (c->romh_index < 0)
	{
		return false;
	}
	const c64_cart_chip* b = &c->chips[c->romh_index];
	if (b->size == 0)
	{
		return false;
	}
	/* The top half of a 16K chip, or a smaller chip repeated through the window: a 4K Ultimax ROM at $F000 is also at
	   $E000, which is how it supplies its reset vector. */
	if (b->load_address == 0x8000 && b->size == 16384)
	{
		offset += 0x2000;
	}
	else
	{
		offset %= (int32_t)b->size;
	}
	*out = c64_view_u8_at(chip_bytes(s, b), (size_t)offset);
	return true;
}

dd_status c64_cart_load(c64_machine_state* s, dd_view_u8 image)
{
	static const uint8_t signature[16] = {'C', '6', '4', ' ', 'C', 'A', 'R', 'T',
	                                      'R', 'I', 'D', 'G', 'E', ' ', ' ', ' '};
	static const uint8_t chip_signature[4] = {'C', 'H', 'I', 'P'};
	const size_t length = image.len;
	c64_cartridge parsed;
	uint32_t header_length;
	size_t offset;

	if (length == 0)
	{
		return DD_TRUNCATED;
	}
	if (length < sizeof signature || memcmp(image.p, signature, sizeof signature) != 0)
	{
		return DD_UNSUPPORTED;
	}
	if (length < (size_t)CRT_HEADER_MIN)
	{
		return DD_TRUNCATED;
	}

	header_length = be32(image, 0x10);
	/* Many images state $20 for a header that is, like any other, $40 long. */
	if (header_length == 0x20)
	{
		header_length = (uint32_t)CRT_HEADER_MIN;
	}
	if (header_length < (uint32_t)CRT_HEADER_MIN)
	{
		return DD_MALFORMED;
	}
	if (header_length > length)
	{
		return DD_TRUNCATED;
	}

	/* Parse into a fresh cartridge and adopt it only once it is valid: a malformed image must leave the inserted
	   cartridge, and the program running from it, untouched. */
	c64_cart_clear(&parsed);
	parsed.hw_type = be16(image, 0x16);
	/* Each line is high (1) or pulled low (0). Any nonzero byte reads as high, as VICE takes it, so that the memory map
	   and the cartridge's own mapping agree on what the line is. */
	parsed.exrom = c64_view_u8_at(image, 0x18) != 0 ? 1 : 0;
	parsed.game = c64_view_u8_at(image, 0x19) != 0 ? 1 : 0;
	parsed.header_exrom = parsed.exrom;
	parsed.header_game = parsed.game;

	for (size_t i = 0; i < 32; i++)
	{
		const uint8_t ch = c64_view_u8_at(image, 0x20 + i);
		if (ch == 0)
		{
			break;
		}
		parsed.name[parsed.name_len++] = ch;
	}

	/* The chips, each with its data's offset in the image, which the machine holds and the chips refer into. */
	offset = header_length; /* <= length, and every accepted packet keeps it so */
	while (length - offset >= (size_t)CHIP_HEADER && parsed.chip_count < (uint32_t)C64_CART_MAX_CHIPS)
	{
		uint32_t packet_length;
		uint16_t bank_number;
		uint16_t load_address;
		uint16_t rom_size;
		uint32_t data_off = 0;
		size_t available; /* the bytes after the packet's header */
		c64_cart_chip* chip;

		if (memcmp(c64_view_u8_sub(image, offset, sizeof chip_signature).p, chip_signature, sizeof chip_signature) != 0)
		{
			break;
		}
		packet_length = be32(image, offset + 4);
		bank_number = be16(image, offset + 10);
		load_address = be16(image, offset + 12);
		rom_size = be16(image, offset + 14);

		if (rom_size == 0 || rom_size > 0x4000 || !dd_size_to_u32(offset + (size_t)CHIP_HEADER, &data_off))
		{
			break;
		}
		/* A last packet whose lengths disagree with the file: an 8K chip said to be 16K or in a 16K packet, or a chip
		   whose packet length is short of the ROM that follows. The bytes there are say what the chip is. */
		available = length - offset - (size_t)CHIP_HEADER;
		if (available == 0x2000 && packet_length == (uint32_t)CHIP_HEADER + 0x4000)
		{
			rom_size = 0x2000;
			packet_length = (uint32_t)CHIP_HEADER + 0x2000;
		}
		else if (available == rom_size)
		{
			packet_length = (uint32_t)CHIP_HEADER + rom_size;
		}
		/* Compare by subtraction: passing both tests gives 16 + rom_size <= packet_length <= length - offset, so the
		   payload is in bounds and offset always advances by at least 17. */
		if (packet_length < (uint32_t)CHIP_HEADER + rom_size || packet_length > length - offset)
		{
			break;
		}

		chip = &parsed.chips[parsed.chip_count++];
		chip->bank_number = bank_number;
		chip->load_address = load_address;
		chip->size = rom_size;
		chip->data.off = data_off;
		chip->data.len = rom_size;

		offset += packet_length;
	}

	/* No CHIP packet whole: a header and nothing to run, or a first packet cut short. */
	if (parsed.chip_count == 0)
	{
		return DD_TRUNCATED;
	}

	parsed.enabled = true;
	parsed.current_bank = 0;
	update_bank_mapping(&parsed);

	c64_media_hold(s, C64_MEDIUM_CART, image);
	s->cart = parsed;
	return DD_OK;
}

void c64_cart_reset(c64_machine_state* s)
{
	c64_cartridge* c = &s->cart;
	c->current_bank = 0;
	c->enabled = c->chip_count != 0;
	c->exrom = c->header_exrom;
	c->game = c->header_game;

	if (c->hw_type == C64_CART_EASYFLASH)
	{
		c->easyflash_control = 0;
		memset(c->easyflash_ram, 0, sizeof c->easyflash_ram);
	}

	update_bank_mapping(c);
}

void c64_cart_eject(c64_machine_state* s)
{
	c64_cartridge* c = &s->cart;
	c->name_len = 0;
	c->hw_type = C64_CART_NORMAL;
	c->chip_count = 0;
	c->current_bank = 0;
	c->roml_index = -1;
	c->romh_index = -1;
	c->enabled = false;
	c->exrom = 1;
	c->game = 1;
	memset(c->easyflash_ram, 0, sizeof c->easyflash_ram);
	c->easyflash_control = 0;
	c64_media_drop(s, C64_MEDIUM_CART);
}

bool c64_cart_read(const c64_machine_state* s, uint16_t addr, uint8_t* out)
{
	const c64_cartridge* c = &s->cart;
	if (!c->enabled)
	{
		return false;
	}

	int32_t roml_addr = -1, romh_addr = -1;
	get_mem_config(c, &roml_addr, &romh_addr);

	if (c->roml_index >= 0 && addr >= 0x8000 && addr <= 0x9FFF)
	{
		const c64_cart_chip* b = &c->chips[c->roml_index];
		if (b->size == 0)
		{
			return false;
		}
		*out = c64_view_u8_at(chip_bytes(s, b), (size_t)((uint32_t)(addr - 0x8000) % b->size));
		return true;
	}

	if (romh_addr == 0xA000 && addr >= 0xA000 && addr <= 0xBFFF)
	{
		return romh_byte(s, c, addr - 0xA000, out);
	}
	if (romh_addr == 0xE000 && addr >= 0xE000)
	{
		return romh_byte(s, c, addr - 0xE000, out);
	}
	return false;
}

void c64_cart_touch_roml(c64_machine_state* s, uint16_t addr)
{
	c64_cartridge* c = &s->cart;
	if (!c->enabled || c->hw_type != C64_CART_ZAXXON)
	{
		return;
	}
	const int32_t bank = addr >= 0x9000 ? 1 : 0;
	if (bank == c->current_bank)
	{
		return;
	}
	c->current_bank = bank;
	update_bank_mapping(c);
}

bool c64_cart_vic_read(const c64_machine_state* s, uint16_t vic_address, uint8_t* out)
{
	const c64_cartridge* c = &s->cart;
	if (!c->enabled || c->exrom != 1 || c->game != 0 || (vic_address & 0x3000) != 0x3000)
	{
		return false;
	}
	return romh_byte(s, c, 0x1000 + (vic_address & 0x0FFF), out);
}

bool c64_cart_read_io(c64_machine_state* s, uint16_t addr, uint8_t* out)
{
	c64_cartridge* c = &s->cart;
	if (!c->enabled)
	{
		return false;
	}

	switch (c->hw_type)
	{
	case C64_CART_C64_GAME_SYSTEM:
	case C64_CART_DINAMIC:
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->current_bank = addr & 0x3F;
			update_bank_mapping(c);
		}
		*out = 0;
		return true;

	case C64_CART_SIMONS_BASIC:
		/* Reading IO1 turns ROMH off, leaving BASIC visible at $A000. */
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->game = 1;
		}
		break;

	case C64_CART_WESTERMANN:
		/* Reading IO2 drops the cartridge from 16K to 8K mode. */
		if (addr >= 0xDF00)
		{
			c->game = 1;
		}
		break;

	case C64_CART_WARPSPEED:
		if (addr >= 0xDE00 && addr <= 0xDFFF && c->roml_index >= 0)
		{
			const c64_cart_chip* b = &c->chips[c->roml_index];
			const int32_t off = 0x1E00 + (addr & 0x1FF);
			if (off < (int32_t)b->size)
			{
				*out = c64_view_u8_at(chip_bytes(s, b), (size_t)off);
				return true;
			}
		}
		break;

	case C64_CART_ROSS:
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->current_bank = 1;
			update_bank_mapping(c);
		}
		else if (addr >= 0xDF00 && addr <= 0xDFFF)
		{
			c->enabled = false;
		}
		*out = 0;
		return true;

	case C64_CART_EASYFLASH:
		if (addr >= 0xDF00 && addr <= 0xDFFF)
		{
			*out = c->easyflash_ram[addr & 0xFF];
			return true;
		}
		break;

	default: break;
	}

	return false;
}

void c64_cart_write_io(c64_machine_state* s, uint16_t addr, uint8_t value)
{
	c64_cartridge* c = &s->cart;
	if (!c->enabled)
	{
		return;
	}

	switch (c->hw_type)
	{
	case C64_CART_OCEAN_TYPE_1:
		if (addr == 0xDE00)
		{
			c->current_bank = value & 0x3F;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_FUN_PLAY:
		if (addr == 0xDE00)
		{
			if (value == 0x86)
			{
				c->enabled = false;
			}
			else
			{
				c->current_bank = ((value >> 3) & 0x07) | ((value & 0x01) << 3);
				update_bank_mapping(c);
			}
		}
		break;

	case C64_CART_SUPER_GAMES:
		if (addr == 0xDF00)
		{
			c->current_bank = value & 0x03;
			if ((value & 0x0C) == 0x0C)
			{
				c->enabled = false;
			}
			update_bank_mapping(c);
		}
		break;

	case C64_CART_C64_GAME_SYSTEM:
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->current_bank = addr & 0x3F;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_DINAMIC:
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->current_bank = addr & 0x0F;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_MAGIC_DESK:
		if (addr == 0xDE00)
		{
			if ((value & 0x80) != 0)
			{
				c->enabled = false;
			}
			else
			{
				c->current_bank = value & 0x3F;
				update_bank_mapping(c);
			}
		}
		break;

	case C64_CART_FINAL_CARTRIDGE_III:
		if (addr == 0xDFFF)
		{
			c->current_bank = value & 0x03;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_ACTION_REPLAY:
	case C64_CART_ATOMIC_POWER:
		if (addr == 0xDE00)
		{
			c->current_bank = value & 0x03;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_SIMONS_BASIC:
		/* Writing IO1 turns ROMH on at $A000: 16K mode. */
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->game = 0;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_COMAL_80:
		if (addr == 0xDE00)
		{
			c->current_bank = value & 0x03;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_WARPSPEED:
		if (addr >= 0xDF00 && addr <= 0xDFFF)
		{
			c->enabled = false;
		}
		else if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->enabled = true;
		}
		break;

	case C64_CART_ROSS:
		if (addr >= 0xDF00 && addr <= 0xDFFF)
		{
			c->enabled = false;
		}
		else if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			c->current_bank = 1;
			update_bank_mapping(c);
		}
		break;

	case C64_CART_EASYFLASH:
		if (addr == 0xDE00)
		{
			c->current_bank = value & 0x3F;
			update_bank_mapping(c);
		}
		else if (addr == 0xDE02)
		{
			/* Bit 1 pulls /EXROM low. /GAME follows bit 0 when bit 2 is set and otherwise the boot jumper, which holds
			   it low: so a reset leaves the cartridge in Ultimax mode, booting from ROMH. */
			c->easyflash_control = value;
			c->exrom = (value & 0x02) != 0 ? 0 : 1;
			c->game = (value & 0x04) != 0 ? ((value & 0x01) != 0 ? 0 : 1) : 0;
			update_bank_mapping(c);
		}
		else if (addr >= 0xDF00 && addr <= 0xDFFF)
		{
			c->easyflash_ram[addr & 0xFF] = value;
		}
		break;

	case C64_CART_RGCD:
		/* Bits 0-2 pick an 8K bank; bit 3 switches the cartridge off until reset. */
		if (addr >= 0xDE00 && addr <= 0xDEFF)
		{
			if ((value & 0x08) != 0)
			{
				c->enabled = false;
			}
			else
			{
				c->current_bank = value & 0x07;
				update_bank_mapping(c);
			}
		}
		break;

	default: break;
	}
}
