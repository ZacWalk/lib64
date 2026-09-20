/* lib64 by Zac Walker
 *
 * VIC-II raster renderer. Renders one raster line at a time into a 384x272 packed-RGB frame buffer, supporting every
 * C64 graphics mode plus the eight hardware sprites. Draws the line from the state tick_vic has brought the chip to -
 * the character row its bad lines fetched, the pixel row RC counts and the sprites their DMA is fetching - and its
 * registers as they stand halfway across the line, so raster-split effects work when the CPU changes registers
 * mid-frame.
 */

#include "machine_state.h"
#include "vic.h"

#include <string.h>

// clang-format off
const uint32_t c64_palette[16] = {
	0x000000, 0xFFFFFF, 0x68372B, 0x70A4B2,
	0x6F3D86, 0x588D43, 0x352879, 0xB8C76F,
	0x6F4F25, 0x433900, 0x9A6759, 0x444444,
	0x6C6C6C, 0x9AD284, 0x6C5EB5, 0x959595,
};
// clang-format on

enum
{
	C64_VIC_SCREEN_W = 320,
	C64_VIC_SCREEN_H = 200,
	C64_VIC_BORDER_X = (C64_VIC_FB_WIDTH - C64_VIC_SCREEN_W) / 2,  /* 32 */
	C64_VIC_BORDER_Y = (C64_VIC_FB_HEIGHT - C64_VIC_SCREEN_H) / 2, /* 36 */

	/* The PAL X counter runs to $1F7; a sprite placed past the right edge, from $1F8 back by its widest, shows at the
	   left instead, and $1F8 and above never match at all. */
	C64_VIC_SPRITE_X_WRAP = 0x1F8,
};

/* The 16K the VIC-II sees, as the chip sees it: RAM, but for the character ROM at $1000-$1FFF of banks 0 and 2 and, in
   Ultimax mode, the cartridge's ROMH at $3000-$3FFF of every bank in its place. */
typedef struct vic_memory
{
	const c64_machine_state* s;
	int32_t bank;
	bool ultimax;
} vic_memory;

static uint8_t vic_memory_read(const vic_memory* m, int32_t address)
{
	const int32_t a = address & 0x3FFF;
	if (m->ultimax)
	{
		uint8_t out = 0;
		if (c64_cart_vic_read(m->s, (uint16_t)a, &out))
		{
			return out;
		}
	}
	else if ((m->bank & 1) == 0 && (a & 0x3000) == 0x1000)
	{
		return c64_state_roms(m->s)->characters.p[a & 0x0FFF];
	}
	return m->s->RAM[(m->bank << 14) | a];
}

static vic_memory memory_of(const c64_machine_state* s)
{
	/* VIC bank from CIA2 port A bits 0-1, inverted. Lines set to input float high, which is why a machine that has not
	   programmed the DDR yet (a bare reset) sees bank 0. */
	const int32_t port_a = (s->cia2.regs[0] & s->cia2.regs[2]) | (0xFF & ~s->cia2.regs[2]);
	const bool ultimax = s->cart.enabled && s->cart.exrom == 1 && s->cart.game == 0;
	const vic_memory mem = {s, (~port_a) & 0x03, ultimax};
	return mem;
}

/* The video matrix, within the bank. */
static int32_t screen_of(const uint8_t* regs)
{
	return ((regs[0x18] >> 4) & 0x0F) * 0x0400;
}

/* The c-data of a line in idle state: no cells fetched, so every bit is 0. */
static const uint8_t idle_cells[40] = {0};

typedef struct line_context
{
	vic_memory mem;
	const uint8_t* regs;
	uint32_t* line;         /* this raster line of the frame buffer */
	uint8_t* fgmask;        /* 1 where the graphics are foreground, for sprite collisions */
	const uint8_t* codes;   /* each cell's screen code, or a bitmap cell's two colours */
	const uint8_t* colours; /* each cell's colour RAM nybble */
	uint8_t graphics[40];   /* each cell's pixels, as its g-access reads them */
	int32_t scroll_x;
} line_context;

static line_context make_context(const c64_machine_state* s, uint32_t* line, uint8_t* fgmask)
{
	const c64_vic* v = &s->vic;
	const uint8_t* regs = v->regs;

	line_context c = {
		.mem = memory_of(s),
		.regs = regs,
		.line = line,
		.fgmask = fgmask,
		.scroll_x = regs[0x16] & 0x07,
	};

	/* The g-accesses: in display state the character generator at each cell's code, or the bitmap at the cell VC
	   counts, in the pixel row RC counts; in idle state the last byte of the bank. ECM holds address lines 9 and 10
	   low. */
	const bool ecm = (regs[C64_VIC_CTRL1 & 0x3F] & 0x40) != 0;
	const bool bmm = (regs[C64_VIC_CTRL1 & 0x3F] & 0x20) != 0;
	const int32_t mask = ecm ? 0x39FF : 0x3FFF;
	if (!v->display)
	{
		c.codes = idle_cells;
		c.colours = idle_cells;
		memset(c.graphics, vic_memory_read(&c.mem, mask), sizeof(c.graphics));
		return c;
	}

	c.codes = v->matrix;
	c.colours = v->matrix_colour;
	if (bmm)
	{
		const int32_t bitmap = (regs[0x18] & 0x08) != 0 ? 0x2000 : 0x0000;
		for (int col = 0; col < 40; col++)
		{
			c.graphics[col] = vic_memory_read(&c.mem, (bitmap + ((v->vc + col) & 0x3FF) * 8 + v->rc) & mask);
		}
	}
	else
	{
		const int32_t chars = ((regs[0x18] >> 1) & 0x07) * 0x0800;
		for (int col = 0; col < 40; col++)
		{
			c.graphics[col] = vic_memory_read(&c.mem, (chars + v->matrix[col] * 8 + v->rc) & mask);
		}
	}
	return c;
}

static void plot(const line_context* c, int32_t x, uint32_t colour, bool foreground)
{
	if (x < 0 || x >= C64_VIC_FB_WIDTH)
	{
		return;
	}
	c->line[x] = colour;
	if (foreground)
	{
		c->fgmask[x] = 1;
	}
}

static void render_standard_character(const line_context* c)
{
	for (int col = 0; col < 40; col++)
	{
		const uint32_t colour = c64_palette[c->colours[col] & 0x0F];
		const uint8_t bits = c->graphics[col];
		const int32_t x0 = C64_VIC_BORDER_X + col * 8 + c->scroll_x;
		for (int px = 0; px < 8; px++)
		{
			if ((bits & (0x80 >> px)) != 0)
			{
				plot(c, x0 + px, colour, true);
			}
		}
	}
}

static void render_multicolor_character(const line_context* c)
{
	const uint32_t bg[3] = {
		c64_palette[c->regs[0x21] & 0x0F],
		c64_palette[c->regs[0x22] & 0x0F],
		c64_palette[c->regs[0x23] & 0x0F],
	};

	for (int col = 0; col < 40; col++)
	{
		const uint8_t colour_ram = c->colours[col];
		const uint8_t bits = c->graphics[col];
		const int32_t x0 = C64_VIC_BORDER_X + col * 8 + c->scroll_x;

		if ((colour_ram & 0x08) == 0)
		{
			/* Colour RAM bit 3 clear: this cell is a hires character. */
			const uint32_t colour = c64_palette[colour_ram & 0x07];
			for (int px = 0; px < 8; px++)
			{
				if ((bits & (0x80 >> px)) != 0)
				{
					plot(c, x0 + px, colour, true);
				}
			}
			continue;
		}

		for (int pair = 0; pair < 4; pair++)
		{
			const int32_t value = (bits >> (6 - pair * 2)) & 0x03;
			const uint32_t colour = value == 3 ? c64_palette[colour_ram & 0x07] : bg[value];
			/* Pairs 10 and 11 are foreground for collisions; 00 and 01 are not. */
			plot(c, x0 + pair * 2, colour, value >= 2);
			plot(c, x0 + pair * 2 + 1, colour, value >= 2);
		}
	}
}

static void render_standard_bitmap(const line_context* c)
{
	for (int col = 0; col < 40; col++)
	{
		const uint8_t colours = c->codes[col];
		const uint32_t fg = c64_palette[(colours >> 4) & 0x0F];
		const uint32_t bg = c64_palette[colours & 0x0F];
		const uint8_t bits = c->graphics[col];
		const int32_t x0 = C64_VIC_BORDER_X + col * 8 + c->scroll_x;
		for (int px = 0; px < 8; px++)
		{
			const bool set = (bits & (0x80 >> px)) != 0;
			plot(c, x0 + px, set ? fg : bg, set);
		}
	}
}

static void render_multicolor_bitmap(const line_context* c)
{
	const uint32_t bg0 = c64_palette[c->regs[0x21] & 0x0F];

	for (int col = 0; col < 40; col++)
	{
		const uint8_t colours = c->codes[col];
		const uint32_t pair_colours[4] = {
			bg0,
			c64_palette[(colours >> 4) & 0x0F],
			c64_palette[colours & 0x0F],
			c64_palette[c->colours[col] & 0x0F],
		};
		const uint8_t bits = c->graphics[col];
		const int32_t x0 = C64_VIC_BORDER_X + col * 8 + c->scroll_x;
		for (int pair = 0; pair < 4; pair++)
		{
			const int32_t value = (bits >> (6 - pair * 2)) & 0x03;
			plot(c, x0 + pair * 2, pair_colours[value], value >= 2);
			plot(c, x0 + pair * 2 + 1, pair_colours[value], value >= 2);
		}
	}
}

static void render_extended_background(const line_context* c)
{
	const uint32_t bg[4] = {
		c64_palette[c->regs[0x21] & 0x0F],
		c64_palette[c->regs[0x22] & 0x0F],
		c64_palette[c->regs[0x23] & 0x0F],
		c64_palette[c->regs[0x24] & 0x0F],
	};

	for (int col = 0; col < 40; col++)
	{
		const int32_t code = c->codes[col];
		const uint32_t fg = c64_palette[c->colours[col] & 0x0F];
		const uint8_t bits = c->graphics[col];
		const int32_t x0 = C64_VIC_BORDER_X + col * 8 + c->scroll_x;
		for (int px = 0; px < 8; px++)
		{
			const bool set = (bits & (0x80 >> px)) != 0;
			plot(c, x0 + px, set ? fg : bg[(code >> 6) & 0x03], set);
		}
	}
}

typedef struct sprite_paint
{
	const line_context* c;
	uint8_t* regs;
	uint8_t* collision; /* the sprite drawn at each pixel, or C64_NO_SPRITE */
	uint8_t sprite;
	uint8_t bit;
	bool behind;
} sprite_paint;

static void paint_sprite_pixel(const sprite_paint* p, int32_t px, uint32_t pixel)
{
	if (px < 0 || px >= C64_VIC_FB_WIDTH)
	{
		return;
	}
	const uint8_t other = p->collision[px];
	if (other != C64_NO_SPRITE)
	{
		p->regs[0x1E] |= (uint8_t)(p->bit | (1u << other));
	}
	p->collision[px] = p->sprite;
	if (p->c->fgmask[px] != 0)
	{
		p->regs[0x1F] |= p->bit;
	}
	if (p->behind && p->c->fgmask[px] != 0)
	{
		return;
	}
	p->c->line[px] = pixel;
}

/* The sprites tick_vic turned on for this line, each from the row its DMA fetched at the end of the line before. */
static void render_sprites(c64_machine_state* s, const line_context* c)
{
	uint8_t* const regs = s->vic.regs;
	const uint8_t shown = s->vic.sprite_shown;
	if (shown == 0)
	{
		return;
	}

	uint8_t* const collision = s->sprite_collision;
	memset(collision, C64_NO_SPRITE, C64_VIC_FB_WIDTH);

	const uint8_t x_expand = regs[0x1D];
	const uint8_t multicolor = regs[0x1C];
	const uint8_t priority = regs[0x1B];
	const uint32_t mc0 = c64_palette[regs[0x25] & 0x0F];
	const uint32_t mc1 = c64_palette[regs[0x26] & 0x0F];

	/* A collision latches even when the sprite is drawn behind the graphics, so compare the registers either side of
	   the whole scanline and raise the interrupt once rather than per pixel. */
	const uint8_t sprite_sprite_before = regs[0x1E];
	const uint8_t sprite_bg_before = regs[0x1F];

	/* Render 7..0 so lower-numbered sprites end up on top. */
	for (int sprite = 7; sprite >= 0; sprite--)
	{
		const uint8_t bit = (uint8_t)(1 << sprite);
		if ((shown & bit) == 0)
		{
			continue;
		}

		int32_t vic_x = regs[0x00 + sprite * 2] | ((regs[0x10] & bit) != 0 ? 0x100 : 0);
		if (vic_x >= C64_VIC_SPRITE_X_WRAP)
		{
			continue;
		}
		if (vic_x >= C64_VIC_SPRITE_X_WRAP - 48)
		{
			vic_x -= C64_VIC_SPRITE_X_WRAP;
		}
		const int32_t sprite_x = vic_x - 24 + C64_VIC_BORDER_X;

		const uint8_t* const data = s->vic.sprite_data[sprite];
		const uint32_t colour = c64_palette[regs[0x27 + sprite] & 0x0F];
		const bool is_mc = (multicolor & bit) != 0;
		const bool behind = (priority & bit) != 0;
		const int32_t x_step = (x_expand & bit) != 0 ? 2 : 1;
		const sprite_paint paint = {
			.c = c,
			.regs = regs,
			.collision = collision,
			.sprite = (uint8_t)sprite,
			.bit = bit,
			.behind = behind,
		};

		for (int byte_col = 0; byte_col < 3; byte_col++)
		{
			const uint8_t bits = data[byte_col];
			if (is_mc)
			{
				for (int pair = 0; pair < 4; pair++)
				{
					const int32_t value = (bits >> (6 - pair * 2)) & 0x03;
					if (value == 0)
					{
						continue;
					}
					const uint32_t pixel = value == 1 ? mc0 : value == 2 ? colour : mc1;
					const int32_t base_x = sprite_x + (byte_col * 8 + pair * 2) * x_step;
					for (int32_t dx = 0; dx < 2 * x_step; dx++)
					{
						paint_sprite_pixel(&paint, base_x + dx, pixel);
					}
				}
			}
			else
			{
				for (int px = 0; px < 8; px++)
				{
					if ((bits & (0x80 >> px)) == 0)
					{
						continue;
					}
					const int32_t base_x = sprite_x + (byte_col * 8 + px) * x_step;
					for (int32_t dx = 0; dx < x_step; dx++)
					{
						paint_sprite_pixel(&paint, base_x + dx, colour);
					}
				}
			}
		}
	}

	uint8_t latched = 0;
	if (regs[0x1E] != sprite_sprite_before)
	{
		latched |= 0x02; /* $D019 sprite-sprite */
	}
	if (regs[0x1F] != sprite_bg_before)
	{
		latched |= 0x04; /* $D019 sprite-background */
	}
	if (latched != 0)
	{
		s->vic.irq_status |= latched;
		c64_state_update_vic_irq(s);
	}
}

void c64_vic_fetch_sprite(c64_machine_state* s, uint32_t sprite)
{
	c64_vic* v = &s->vic;
	const vic_memory mem = memory_of(s);
	const int32_t data = vic_memory_read(&mem, screen_of(v->regs) + 0x03F8 + (int32_t)sprite) * 64;
	for (int i = 0; i < 3; i++)
	{
		v->sprite_data[sprite][i] = vic_memory_read(&mem, data + ((v->sprite_mc[sprite] + i) & 63));
	}
}

void c64_vic_render_scanline(c64_machine_state* s, int32_t raster_line)
{
	c64_vic* v = &s->vic;
	const uint8_t* regs = v->regs;

	/* A bad line's c-accesses read the row's 40 cells, which the lines after it draw until the next bad line, in the
	   border as much as in the window. */
	if (v->bad_line)
	{
		const vic_memory mem = memory_of(s);
		const int32_t screen = screen_of(regs);
		for (int col = 0; col < 40; col++)
		{
			const int32_t cell = (v->vc + col) & 0x3FF;
			v->matrix[col] = vic_memory_read(&mem, screen + cell);
			v->matrix_colour[col] = s->color_ram[cell] & 0x0F;
		}
	}

	const int32_t canvas_y = raster_line - C64_VIC_FIRST_VISIBLE_RASTER;
	if (canvas_y < 0 || canvas_y >= C64_VIC_FB_HEIGHT)
	{
		return;
	}

	/* The picture's row: its pixels and stride were checked, aligned to 4, when it was set. */
	const dd_image_slice* picture = &c64_machine_of(s)->picture;
	uint32_t* line = (uint32_t*)(void*)(picture->pixels + (ptrdiff_t)canvas_y * picture->stride);
	const uint32_t border = c64_palette[regs[0x20] & 0x0F];

	/* The vertical window is rows 51-250, or 55-246 with RSEL clear, and DEN clear keeps the border down all frame. The
	   border covers the sprites too. */
	const int32_t screen_y = canvas_y - C64_VIC_BORDER_Y;
	const bool rsel = (regs[C64_VIC_CTRL1 & 0x3F] & 0x08) != 0;
	const bool display_enabled = (regs[C64_VIC_CTRL1 & 0x3F] & 0x10) != 0;
	const bool window_rows = rsel ? (screen_y >= 0 && screen_y < C64_VIC_SCREEN_H)
	                              : (screen_y >= 4 && screen_y < C64_VIC_SCREEN_H - 4);
	const bool in_window = display_enabled && window_rows;
	if (!in_window)
	{
		for (int x = 0; x < C64_VIC_FB_WIDTH; x++)
		{
			line[x] = border;
		}
		return;
	}

	const uint32_t background = c64_palette[regs[0x21] & 0x0F];
	for (int x = 0; x < C64_VIC_FB_WIDTH; x++)
	{
		line[x] = background;
	}
	memset(s->fg_mask, 0, C64_VIC_FB_WIDTH);

	/* Which row and which of its pixel rows the line shows is the bad lines' doing: YSCROLL 3 puts the first on raster
	   51, starting row 0 at the top of the window, and a line in idle state draws the byte at $3FFF. */
	const line_context c = make_context(s, line, s->fg_mask);
	const bool ecm = (regs[C64_VIC_CTRL1 & 0x3F] & 0x40) != 0;
	const bool bmm = (regs[C64_VIC_CTRL1 & 0x3F] & 0x20) != 0;
	const bool mcm = (regs[C64_VIC_CTRL2 & 0x3F] & 0x10) != 0;

	if (bmm && mcm)
	{
		render_multicolor_bitmap(&c);
	}
	else if (bmm)
	{
		render_standard_bitmap(&c);
	}
	else if (ecm && !mcm)
	{
		render_extended_background(&c);
	}
	else if (mcm)
	{
		render_multicolor_character(&c);
	}
	else
	{
		render_standard_character(&c);
	}

	/* ECM with BMM or MCM is invalid: the chip still fetches, so sprites still collide with the graphics, but it draws
	   them black. */
	if (ecm && (bmm || mcm))
	{
		for (int x = C64_VIC_BORDER_X; x < C64_VIC_BORDER_X + C64_VIC_SCREEN_W; x++)
		{
			line[x] = c64_palette[0];
		}
	}

	render_sprites(s, &c);

	/* The side borders, over everything. CSEL clear narrows the window to 38 columns, seven pixels in on the left and
	   nine on the right. */
	const bool csel = (regs[C64_VIC_CTRL2 & 0x3F] & 0x08) != 0;
	const int32_t left = csel ? C64_VIC_BORDER_X : C64_VIC_BORDER_X + 7;
	const int32_t right = csel ? C64_VIC_BORDER_X + C64_VIC_SCREEN_W : C64_VIC_BORDER_X + C64_VIC_SCREEN_W - 9;
	for (int32_t x = 0; x < left; x++)
	{
		line[x] = border;
	}
	for (int32_t x = right; x < C64_VIC_FB_WIDTH; x++)
	{
		line[x] = border;
	}
}
