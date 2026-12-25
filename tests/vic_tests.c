/* lib64 by Zac Walker
 *
 * The VIC-II: its raster and interrupts, each graphics mode and the sprites drawn into a picture, collisions, register
 * read-back, the cycles bad lines and sprite DMA take from the CPU, and the timing of writes within a line. Most cases
 * drive the chip directly, the CPU still.
 */

#include "c64_test.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	BX = C64_TEST_BORDER_X,
	BY = C64_TEST_BORDER_Y,
	TOP = C64_FIRST_VISIBLE_RASTER
};

static uint8_t* io(c64_machine* m, uint16_t address)
{
	return c64_test_io(m, address);
}

/* A text screen at $0400 with its characters in RAM at $2000, so a case controls the glyphs: DEN and RSEL, YSCROLL 3, a
   light blue border and a blue background, bank 0. */
static void setup_text(c64_machine* m)
{
	*io(m, 0xD011) = 0x1B;
	*io(m, 0xD016) = 0x08;
	*io(m, 0xD018) = 0x18;
	*io(m, 0xD020) = 14;
	*io(m, 0xD021) = 6;
	*io(m, 0xDD00) = 0x03;
}

static void clear_vic(c64_machine* m)
{
	memset(&m->st.vic, 0, sizeof m->st.vic);
}

static bool pixel_is(const c64_test_picture* p, int32_t x, int32_t y, uint32_t colour)
{
	return c64_test_pixel(p, x, y) == c64_palette[colour];
}

static void test_raster_interrupt(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	clear_vic(m);
	s->vic.raster_compare = 100;
	s->vic.irq_enable = 0x01;
	s->irq_pending = false;
	for (int i = 0; i < 400; ++i)
	{
		(void)c64_state_tick_vic(s, 63); /* one raster line a call */
	}
	(void)dd_test_expect(t, (s->vic.irq_status & 0x01) != 0, "VIC: raster compare sets the IRQ flag", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, (s->vic.irq_status & 0x80) != 0, "VIC: enabled raster IRQ asserts (bit 7)", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, s->irq_pending, "VIC: raster IRQ raises the CPU IRQ line", __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD019, 0x01);
	(void)dd_test_expect(t, (s->vic.irq_status & 0x81) == 0, "VIC: writing $D019 acknowledges the raster IRQ", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_character_mode(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	m->st.RAM[0x0400] = 1;                /* character 1 at (0,0) */
	m->st.RAM[0x2000 + 1 * 8 + 0] = 0x80; /* its glyph's row 0: the leftmost pixel */
	*io(m, 0xD800) = 1;                   /* white */
	c64_test_draw_through(m, 51);         /* raster 51: the top pixel row of character row 0 */
	(void)dd_test_expect(t, pixel_is(&pic, BX + 0, BY, 1), "VIC: character foreground pixel", __FILE__, __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 1, BY, 6), "VIC: character background pixel", __FILE__, __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, 0, BY, 14), "VIC: border pixel outside the screen", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_multicolor_character_mode(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD016) |= 0x10; /* MCM */
	*io(m, 0xD022) = 8;     /* background 1 orange */
	*io(m, 0xD023) = 5;     /* background 2 green */
	m->st.RAM[0x0400] = 1;
	*io(m, 0xD800) = 0x08 | 3;            /* the multicolour flag and foreground cyan */
	m->st.RAM[0x2000 + 1 * 8 + 0] = 0x1B; /* bit pairs 00 01 10 11 */
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 0, BY, 6), "VIC: multicolor pair 00 = background 0", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 2, BY, 8), "VIC: multicolor pair 01 = background 1", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 4, BY, 5), "VIC: multicolor pair 10 = background 2", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 6, BY, 3), "VIC: multicolor pair 11 = foreground", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_bitmap_mode(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD011) |= 0x20;       /* BMM */
	m->st.RAM[0x0400] = 0x1C;     /* the cell's colours: white on grey */
	m->st.RAM[0x2000 + 0] = 0x80; /* bitmap row 0: the leftmost bit */
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 0, BY, 1), "VIC: bitmap foreground pixel", __FILE__, __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 1, BY, 12), "VIC: bitmap background pixel", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_sprite_drawn(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	const int32_t y = 60 - 50 + BY;
	const int32_t sx = 100 - 24 + BX;
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x01;    /* sprite 0 */
	*io(m, 0xD000) = 100;     /* X */
	*io(m, 0xD001) = 60;      /* Y */
	m->st.RAM[0x07F8] = 0x20; /* its data at $0800 */
	m->st.RAM[0x0800] = 0x80; /* its top-left pixel */
	*io(m, 0xD027) = 2;       /* red */
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, pixel_is(&pic, sx, y, 2), "VIC: sprite pixel rendered at expected position", __FILE__,
	                     __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_sprite_sprite_collision(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x03; /* sprites 0 and 1, at one place */
	*io(m, 0xD000) = 100;
	*io(m, 0xD001) = 60;
	*io(m, 0xD002) = 100;
	*io(m, 0xD003) = 60;
	m->st.RAM[0x07F8] = 0x20;
	m->st.RAM[0x07F9] = 0x20;
	m->st.RAM[0x0800] = 0x80;
	*io(m, 0xD01E) = 0;
	m->st.vic.irq_enable = 0x02; /* the sprite-sprite collision interrupt */
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, (*io(m, 0xD01E) & 0x03) == 0x03, "VIC: sprite-sprite collision flags both sprites",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, (m->st.vic.irq_status & 0x02) != 0, "VIC: sprite-sprite collision latches $D019 bit 1",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, (m->st.vic.irq_status & 0x80) != 0 && m->st.irq_pending,
	                     "VIC: an enabled collision interrupt reaches the CPU", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_den_off(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	m->st.RAM[0x0400] = 1;
	m->st.RAM[0x2000 + 1 * 8 + 0] = 0x80;
	*io(m, 0xD800) = 1;
	*io(m, 0xD011) &= 0xEF; /* DEN off */
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 0, BY, 14) && pixel_is(&pic, BX + 1, BY, 14),
	                     "VIC: DEN off blanks the display window to border colour", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_bank_from_cia2(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xDD00) = 0x00; /* the latch says bank 3, but every line is an input */
	*io(m, 0xDD02) = 0x00;
	m->st.RAM[0x0400] = 1;
	m->st.RAM[0x2000 + 1 * 8 + 0] = 0x80;
	*io(m, 0xD800) = 1;
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 0, BY, 1),
	                     "VIC: undriven CIA2 port A lines float high, selecting bank 0", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_sprite_background_collision(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	for (int i = 0; i < 8; ++i)
	{
		m->st.RAM[0x2000 + 1 * 8 + i] = 0xFF; /* a solid glyph */
	}
	for (int c = 0; c < 40; ++c)
	{
		m->st.RAM[0x0400 + 40 + c] = 1; /* filling character row 1 */
	}
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD000) = 100;
	*io(m, 0xD001) = 60;
	m->st.RAM[0x07F8] = 0x20;
	m->st.RAM[0x0800] = 0x80;
	*io(m, 0xD01F) = 0;
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, (*io(m, 0xD01F) & 0x01) != 0, "VIC: sprite collides with foreground graphics", __FILE__,
	                     __LINE__);
	c64_test_free_drawing(t, m, &pic);

	m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m); /* a blank screen, character 0's empty glyph: background only */
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD000) = 100;
	*io(m, 0xD001) = 60;
	m->st.RAM[0x07F8] = 0x20;
	m->st.RAM[0x0800] = 0x80;
	*io(m, 0xD01F) = 0;
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, (*io(m, 0xD01F) & 0x01) == 0, "VIC: no sprite-background collision over blank screen",
	                     __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

/* After VICE's VIC-II register tests: unused bits read as 1, mirroring, the collision registers. */
static void test_register_read_back(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	clear_vic(m);
	c64_state_write_vic(s, 0xD016, 0x00);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD016) & 0xC0) == 0xC0, "VIC: $D016 unused bits 6-7 read as 1",
	                     __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD018, 0x00);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD018) & 0x01) == 0x01, "VIC: $D018 unused bit 0 reads as 1",
	                     __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD01A, 0x00);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD01A) & 0xF0) == 0xF0, "VIC: $D01A unused bits 4-7 read as 1",
	                     __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD020, 0x00);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD020) & 0xF0) == 0xF0, "VIC: $D020 colour high nibble reads as 1",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_state_read_vic(s, 0xD02F) == 0xFF, "VIC: non-existent $D02F reads as $FF", __FILE__,
	                     __LINE__);

	/* The chip mirrors its 64-byte register block through $D3FF. */
	c64_state_write_vic(s, 0xD021, 0x0A);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD061) & 0x0F) == 0x0A,
	                     "VIC: register block mirrors at $D040+ ($D061 == $D021)", __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD861, 0x0C); /* a mirror write lands in $D021 */
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD021) & 0x0F) == 0x0C,
	                     "VIC: mirror writes reach the real register", __FILE__, __LINE__);

	/* The collision registers are read-only and clear themselves on a read. */
	*io(m, 0xD01E) = 0x05;
	(void)dd_test_expect(t, c64_state_read_vic(s, 0xD01E) == 0x05, "VIC: $D01E returns the collision mask", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, c64_state_read_vic(s, 0xD01E) == 0x00, "VIC: $D01E clears itself after a read", __FILE__,
	                     __LINE__);
	*io(m, 0xD01F) = 0x03;
	c64_state_write_vic(s, 0xD01F, 0xFF); /* ignored */
	(void)dd_test_expect(t, c64_state_read_vic(s, 0xD01F) == 0x03, "VIC: $D01F is read-only", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_raster_read_back(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	clear_vic(m);
	c64_state_write_vic(s, 0xD011, 0x00);
	for (int i = 0; i < 260; ++i)
	{
		(void)c64_state_tick_vic(s, 63); /* to raster line 260 */
	}
	(void)dd_test_expect(t, c64_state_read_vic(s, 0xD012) == (260 & 0xFF),
	                     "VIC: $D012 returns the raster line low byte", __FILE__, __LINE__);
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD011) & 0x80) == 0x80,
	                     "VIC: $D011 bit 7 returns the raster line MSB", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_irq_latch(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	uint8_t status;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	clear_vic(m);
	s->vic.raster_compare = 50;
	c64_state_write_vic(s, 0xD01A, 0x01); /* the raster interrupt */
	for (int i = 0; i < 60; ++i)
	{
		(void)c64_state_tick_vic(s, 63);
	}
	status = c64_state_read_vic(s, 0xD019);
	(void)dd_test_expect(t, (status & 0x01) == 0x01, "VIC: $D019 bit 0 latches the raster IRQ", __FILE__, __LINE__);
	(void)dd_test_expect(t, (status & 0x80) == 0x80, "VIC: $D019 bit 7 summarises an enabled IRQ", __FILE__, __LINE__);
	(void)dd_test_expect(t, (status & 0x70) == 0x70, "VIC: $D019 unused bits 4-6 read as 1", __FILE__, __LINE__);
	c64_state_write_vic(s, 0xD019, 0x01); /* acknowledged */
	(void)dd_test_expect(t, (c64_state_read_vic(s, 0xD019) & 0x81) == 0x00,
	                     "VIC: writing $D019 acknowledges the latch and clears bit 7", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_38_columns(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD016) = 0x00; /* 38 columns */
	m->st.RAM[0x0400] = 1;
	m->st.RAM[0x2000 + 1 * 8 + 0] = 0xFF;
	*io(m, 0xD800) = 1;
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 6, BY, 14) && pixel_is(&pic, BX + 7, BY, 1),
	                     "VIC: 38 columns draws the border over the first seven pixels", __FILE__, __LINE__);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 310, BY, 6) && pixel_is(&pic, BX + 311, BY, 14),
	                     "VIC: 38 columns draws the border over the last nine pixels", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_24_rows(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD011) = 0x13; /* 24 rows */
	c64_test_draw_through(m, 55);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 10, BY, 14) && pixel_is(&pic, BX + 10, BY + 4, 6),
	                     "VIC: 24 rows draws the top four lines of the window as border", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_side_border_covers_sprite(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	const int32_t y = 60 - 50 + BY;
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD000) = 10; /* X 10: under the left border */
	*io(m, 0xD001) = 60;
	m->st.RAM[0x07F8] = 0x20;
	m->st.RAM[0x0800] = 0xFF;
	m->st.RAM[0x0801] = 0xFF;
	*io(m, 0xD027) = 2;
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, pixel_is(&pic, 10 - 24 + BX + 2, y, 14) && pixel_is(&pic, BX + 1, y, 2),
	                     "VIC: the side border hides the part of a sprite under it", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_sprite_wraps(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD000) = 0xF0;
	*io(m, 0xD010) = 0x01; /* X $1F0 */
	*io(m, 0xD001) = 60;
	m->st.RAM[0x07F8] = 0x20;
	m->st.RAM[0x0800] = 0x80;
	*io(m, 0xD027) = 2;
	*io(m, 0xD016) = 0x08;
	/* The border draws over the sprite, so the collision buffer tells it from the border. */
	c64_test_draw_through(m, 61);
	(void)dd_test_expect(t, m->st.sprite_collision[0] == 0, "VIC: a sprite at X $1F0 is drawn at the left edge",
	                     __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_invalid_mode(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD011) = 0x5B; /* ECM */
	*io(m, 0xD016) = 0x18; /* and MCM: invalid */
	c64_test_draw_through(m, 51);
	(void)dd_test_expect(t, pixel_is(&pic, BX + 100, BY, 0) && pixel_is(&pic, 4, BY, 14),
	                     "VIC: an invalid mode draws the window black", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_sprite_from_character_rom(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	const int32_t y = 60 - 50 + BY;
	const int32_t sx = 100 - 24 + BX;
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD000) = 100;
	*io(m, 0xD001) = 60;
	m->st.RAM[0x07F8] = 0x40; /* $1000 */
	*io(m, 0xD027) = 2;
	c64_test_draw_through(m, 61);
	/* The ROM's first byte is the top of '@': %00111100. */
	(void)dd_test_expect(t, !pixel_is(&pic, sx + 1, y, 2) && pixel_is(&pic, sx + 2, y, 2),
	                     "VIC: a sprite fetched from $1000 in bank 0 reads the character ROM", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

/* The CPU's cycles in a frame of INX and JMP, with the display and the sprites as given; -1 when no machine. */
static int64_t cpu_cycles_in_frame(dd_test* t, uint8_t d011, uint8_t sprites)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	int64_t before;
	int64_t cycles;
	if (m == NULL)
	{
		return -1;
	}
	s = &m->st;
	s->raw_ram = true;
	s->RAM[0x0200] = 0xE8; /* INX */
	s->RAM[0x0201] = 0x4C; /* JMP $0200 */
	s->RAM[0x0202] = 0x00;
	s->RAM[0x0203] = 0x02;
	s->cpu.pc = 0x0200;
	*io(m, 0xD011) = d011;
	*io(m, 0xD015) = sprites;
	for (uint16_t i = 0; i < 8; ++i)
	{
		*io(m, (uint16_t)(0xD001 + i * 2)) = 100;
	}
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME * 2); /* a frame to latch DEN on raster $30 */
	before = s->instruction_count;
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	cycles = (s->instruction_count - before) * 5 / 2; /* INX and JMP: 5 cycles a pair */
	c64_test_free(t, m);
	return cycles;
}

static void test_bad_lines_and_sprites_steal_cycles(dd_test* t)
{
	const int64_t blank = cpu_cycles_in_frame(t, 0x0B, 0);
	const int64_t text = cpu_cycles_in_frame(t, 0x1B, 0);
	const int64_t sprites = cpu_cycles_in_frame(t, 0x0B, 0xFF);
	char note[160];
	(void)snprintf(note, sizeof note, "CPU cycles a frame: blank %" PRId64 ", text %" PRId64 ", 8 sprites %" PRId64,
	               blank, text, sprites);
	dd_test_note(t, note);
	(void)dd_test_expect(t, blank - text > 950 && blank - text < 1050,
	                     "VIC: 25 bad lines take about 1000 cycles a frame", __FILE__, __LINE__);
	/* Sprites 0-2 are fetched at the end of a line and 3-7 at the start of the next, back to back, so BA falls once,
	   three cycles before sprite 0's. */
	(void)dd_test_expect(t, blank - sprites > 21 * 18 && blank - sprites < 21 * 20,
	                     "VIC: eight sprites take 19 cycles a line", __FILE__, __LINE__);
}

static void move_sprites(c64_machine* m, uint8_t y)
{
	for (uint16_t i = 0; i < 8; ++i)
	{
		*io(m, (uint16_t)(0xD001 + i * 2)) = y;
	}
}

static int32_t run_lines(c64_machine* m, int32_t count)
{
	int32_t stolen = 0;
	for (int32_t i = 0; i < count; ++i)
	{
		stolen += c64_state_tick_vic(&m->st, 63);
	}
	return stolen;
}

static void test_sprite_dma_starts_on_its_line(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	int32_t passed;
	int32_t coming;
	int32_t expanded;
	if (m == NULL)
	{
		return;
	}
	*io(m, 0xD015) = 0xFF;
	move_sprites(m, 250);
	(void)run_lines(m, 120);
	move_sprites(m, 110); /* up, to a line already passed, as Commando's multiplexer does */
	passed = run_lines(m, 20);
	move_sprites(m, 150); /* and down, to one still to come */
	coming = run_lines(m, 40);
	*io(m, 0xD017) = 0xFF; /* expanded: each row fetched for two lines */
	move_sprites(m, 200);
	expanded = run_lines(m, 80);
	(void)dd_test_expect(t, passed == 0,
	                     "VIC: sprites moved to a line already passed take no cycles until the next frame", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, coming == 21 * 19 && expanded == 42 * 19,
	                     "VIC: a sprite's DMA runs from the line its Y names for 21 lines, or 42 expanded", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static bool lit(const c64_test_picture* pic, int32_t line, int32_t dx)
{
	return pixel_is(pic, 100 - 24 + BX + dx, line - TOP, 2);
}

static void test_y_expanded_sprite(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD015) = 0x01;
	*io(m, 0xD017) = 0x01;
	*io(m, 0xD000) = 100;
	*io(m, 0xD001) = 60;
	*io(m, 0xD027) = 2;
	m->st.RAM[0x07F8] = 0x20;
	for (int row = 0; row < 21; ++row)
	{
		m->st.RAM[0x0800 + row * 3] = row == 1 ? 0x40 : 0x80;
	}
	c64_test_draw_through(m, 105);
	(void)dd_test_expect(t,
	                     lit(&pic, 61, 0) && lit(&pic, 62, 0) && lit(&pic, 63, 1) && lit(&pic, 64, 1) &&
	                         lit(&pic, 65, 0) && lit(&pic, 102, 0) && !lit(&pic, 103, 0),
	                     "VIC: a Y-expanded sprite shows each of its 21 rows on two lines", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

/* The colour of the row the panel's first bad line, 219, fetches under a playfield of the YSCROLL given; -1 when none
   matches or there is no machine. */
static int32_t row_on_219(dd_test* t, uint8_t yscroll)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	uint32_t pixel;
	int32_t found = -1;
	if (m == NULL)
	{
		return -1;
	}
	setup_text(m);
	*io(m, 0xD011) = (uint8_t)(0x18 | yscroll);
	for (int i = 0; i < 8; ++i)
	{
		m->st.RAM[0x2000 + 8 + i] = 0xFF;
	}
	for (uint16_t cell = 0; cell < 1000; ++cell)
	{
		m->st.RAM[0x0400 + cell] = 1;
		*io(m, (uint16_t)(0xD800 + cell)) = (uint8_t)((cell / 40) & 0x0F);
	}
	c64_test_draw_through(m, 211);
	*io(m, 0xD011) = 0x1B;
	while (m->st.vic.raster_line <= 219)
	{
		(void)c64_state_tick_vic(&m->st, 63);
	}
	pixel = c64_test_pixel(&pic, BX + 8, 219 - TOP);
	for (int32_t colour = 0; colour < 16 && found < 0; ++colour)
	{
		if (pixel == c64_palette[colour])
		{
			found = colour;
		}
	}
	c64_test_free_drawing(t, m, &pic);
	return found;
}

/* River Raid's playfield has YSCROLL k and its panel, from raster 212, 3. The panel's first bad line, 219, fetches the
   row after the playfield's last: row 21 after 21 bad lines from raster 48, row 20 after 20 from 55. */
static void test_rows_follow_bad_lines(dd_test* t)
{
	(void)dd_test_expect(t, row_on_219(t, 0) == (21 & 0x0F) && row_on_219(t, 7) == (20 & 0x0F),
	                     "VIC: a YSCROLL change mid-frame leaves the rows below where the bad lines put them", __FILE__,
	                     __LINE__);
}

static void test_idle_state(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	*io(m, 0xD011) = 0x1F; /* YSCROLL 7: the first bad line is 55, so 51-54 idle */
	m->st.RAM[0x3FFF] = 0x80;
	c64_test_draw_through(m, 52);
	(void)dd_test_expect(t, pixel_is(&pic, BX, 52 - TOP, 0) && pixel_is(&pic, BX + 1, 52 - TOP, 6),
	                     "VIC: a line in idle state draws the byte at $3FFF in black", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static void test_row_draws_fetched_cells(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	m->st.RAM[0x0400] = 1;
	for (int i = 0; i < 8; ++i)
	{
		m->st.RAM[0x2000 + 8 + i] = 0xFF;
	}
	*io(m, 0xD800) = 1;
	c64_test_draw_through(m, 52);
	m->st.RAM[0x0400] = 0; /* changed after raster 51 fetched it */
	(void)c64_state_tick_vic(&m->st, 63);
	(void)dd_test_expect(t, pixel_is(&pic, BX, 53 - TOP, 1),
	                     "VIC: a row draws the cells its bad line fetched until the next one", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

typedef struct line_pair
{
	uint32_t first;
	uint32_t second;
	bool made;
} line_pair;

/* The background on rasters 100 and 101 after STA $D021 lands nops NOPs into raster 100. */
static line_pair background_on(dd_test* t, int32_t nops)
{
	static const uint8_t store[] = {0xA9, 0x02, 0x8D, 0x21, 0xD0, 0x4C}; /* LDA #2: STA $D021: JMP to itself */
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	line_pair pair = {0, 0, false};
	uint16_t at = 0x0200;
	uint16_t end;
	if (m == NULL)
	{
		return pair;
	}
	setup_text(m);
	for (int32_t i = 0; i < nops; ++i)
	{
		m->st.RAM[at++] = 0xEA;
	}
	end = (uint16_t)(0x0200 + nops + 5);
	for (size_t i = 0; i < sizeof store; ++i)
	{
		m->st.RAM[at++] = store[i];
	}
	m->st.RAM[at++] = (uint8_t)(end & 0xFF);
	m->st.RAM[at] = (uint8_t)(end >> 8);
	m->st.cpu.pc = 0x0200;
	m->st.vic.raster_line = 100;
	c64_machine_exec(m, 63 * 2);
	pair.first = c64_test_pixel(&pic, BX + 4, 100 - TOP);
	pair.second = c64_test_pixel(&pic, BX + 4, 101 - TOP);
	pair.made = true;
	c64_test_free_drawing(t, m, &pic);
	return pair;
}

/* The background set in the first half of raster 100 shows on it, and set in the second half - as River Raid's raster
   interrupts switch character sets - from raster 101. */
static void test_write_lands_mid_line(dd_test* t)
{
	const line_pair early = background_on(t, 5); /* written in cycle 15 */
	const line_pair late = background_on(t, 23); /* in cycle 51 */
	(void)dd_test_expect(t,
	                     early.made && late.made && early.first == c64_palette[2] && late.first == c64_palette[6] &&
	                         late.second == c64_palette[2],
	                     "VIC: a register written after the middle of a line shows from the next", __FILE__, __LINE__);
}

static void test_raster_compare_written_on_its_line(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	bool raised;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	c64_state_write_vic(s, 0xD012, 0xFF);
	c64_state_write_vic(s, 0xD01A, 0x01);
	for (int i = 0; i < 100; ++i)
	{
		(void)c64_state_tick_vic(s, 63);
	}
	c64_state_write_vic(s, 0xD019, 0x0F);
	c64_state_write_vic(s, 0xD012, 100);
	raised = (s->vic.irq_status & 0x81) == 0x81;
	c64_state_write_vic(s, 0xD019, 0x0F);
	c64_state_write_vic(s, 0xD012, 100);
	(void)dd_test_expect(t, raised && (s->vic.irq_status & 0x01) == 0,
	                     "VIC: writing $D012 with the current line raises the raster interrupt, once a line", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_raster_read_in_last_cycle(dd_test* t)
{
	static const uint8_t program[] = {0xAD, 0x12, 0xD0, 0x85, 0x02, 0x4C, 0x05, 0x02}; /* LDA $D012: STA $02 */
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	memcpy(s->RAM + 0x0200, program, sizeof program);
	s->cpu.pc = 0x0200;
	s->vic.raster_line = 100;
	s->vic.line_cycle = 61;
	c64_machine_exec(m, 10);
	(void)dd_test_expect(t, s->RAM[0x02] == 101, "VIC: $D012 read across the end of a line reads the next", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

/* LDA abs,X that crosses a page reads in its fifth cycle, one after LDA abs. */
static void test_raster_read_after_page_cross(dd_test* t)
{
	static const uint8_t program[] = {0xBD, 0xF2, 0xD0, 0x85, 0x02, 0x4C, 0x05, 0x02}; /* LDA $D0F2,X: STA $02 */
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	memcpy(s->RAM + 0x0200, program, sizeof program);
	s->cpu.pc = 0x0200;
	s->cpu.x = 0x20; /* $D112, a mirror of $D012 */
	s->vic.raster_line = 100;
	s->vic.line_cycle = 59;
	c64_machine_exec(m, 10);
	(void)dd_test_expect(t, s->RAM[0x02] == 101, "VIC: an indexed read that crosses a page reads a cycle later",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* The background changes as each frame begins, and the first run stops partway down a frame, as a host's boot leaves
   it. Runs of C64_PAL_CYCLES_PER_FRAME would stop there each frame, and later, the frame before showing below;
   c64_machine_exec_frame runs to raster line 0. */
static void test_exec_frame_is_one_picture(dd_test* t)
{
	static const uint8_t program[] = {
		0xAD, 0x12, 0xD0, /* LDA $D012 */
		0xD0, 0xFB,       /* BNE: wait for line 0 or 256 */
		0x2C, 0x11, 0xD0, /* BIT $D011 */
		0x30, 0xF6,       /* BMI: not 256 */
		0xEE, 0x21, 0xD0, /* INC $D021 */
		0xAD, 0x12, 0xD0, /* LDA $D012 */
		0xF0, 0xFB,       /* BEQ: wait for line 0 to pass */
		0x4C, 0x00, 0x02, /* JMP $0200 */
	};
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	bool whole = true;
	if (m == NULL)
	{
		return;
	}
	setup_text(m);
	memcpy(m->st.RAM + 0x0200, program, sizeof program);
	m->st.cpu.pc = 0x0200;
	c64_machine_exec(m, 3000000);
	for (int frame = 0; frame < 100; ++frame)
	{
		c64_machine_exec_frame(m);
		for (int32_t y = BY; y < BY + 200; ++y)
		{
			whole = whole && c64_test_pixel(&pic, BX, y) == c64_test_pixel(&pic, BX, BY);
		}
		whole = whole && m->st.vic.raster_line == 0;
	}
	(void)dd_test_expect(t, whole, "VIC: exec_frame runs to raster line 0, its picture one whole frame", __FILE__,
	                     __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static bool sprite_drawn(const c64_test_picture* pic, int32_t sprite)
{
	return pixel_is(pic, 60 + sprite * 30 - 24 + BX, 101 - TOP, 2);
}

/* River Raid moves the video matrix for its panel as a line ends. The store, which BA stops for the sprites' fetches,
   lands as the next line begins: after sprites 0 and 2 fetched their rows from the old matrix, before sprite 6 fetches
   from the new. */
static void test_sprite_pointer_cycles(dd_test* t)
{
	static const int32_t sprites[] = {0, 2, 6};
	static const uint8_t store[] = {0x24, 0x02, 0x8D, 0x18, 0xD0, 0x4C};
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	c64_machine_state* s;
	uint16_t at = 0x0200;
	uint16_t end;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	setup_text(m);
	*io(m, 0xD015) = 0x45;
	for (size_t i = 0; i < sizeof sprites / sizeof sprites[0]; ++i)
	{
		const uint16_t sprite = (uint16_t)sprites[i];
		*io(m, (uint16_t)(0xD000 + sprite * 2)) = (uint8_t)(60 + sprite * 30);
		*io(m, (uint16_t)(0xD001 + sprite * 2)) = 100;
		*io(m, (uint16_t)(0xD027 + sprite)) = 2;
		s->RAM[0x07F8 + sprite] = 0x20; /* a solid row at $0800, in the matrix at $0400 */
		s->RAM[0x0FF8 + sprite] = 0x21; /* a blank one at $0840, in the matrix at $0C00 */
	}
	memset(s->RAM + 0x0800, 0xFF, 3);
	/* LDA #$38, 24 NOPs and BIT $02 bring STA $D018 to cycle 53; then JMP to itself. */
	s->RAM[at++] = 0xA9;
	s->RAM[at++] = 0x38;
	for (int i = 0; i < 24; ++i)
	{
		s->RAM[at++] = 0xEA;
	}
	for (size_t i = 0; i < sizeof store; ++i)
	{
		s->RAM[at++] = store[i];
	}
	end = (uint16_t)(at - 1);
	s->RAM[at++] = (uint8_t)(end & 0xFF);
	s->RAM[at] = (uint8_t)(end >> 8);
	s->cpu.pc = 0x0200;
	s->vic.raster_line = 100;
	c64_machine_exec(m, 63 * 2);
	(void)dd_test_expect(t, sprite_drawn(&pic, 0) && sprite_drawn(&pic, 2) && !sprite_drawn(&pic, 6),
	                     "VIC: sprites 0-2 fetch their pointers as a line ends and 3-7 as the next begins", __FILE__,
	                     __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

static const dd_test_case cases[] = {
	{"raster_interrupt", test_raster_interrupt},
	{"character_mode", test_character_mode},
	{"multicolor_character_mode", test_multicolor_character_mode},
	{"bitmap_mode", test_bitmap_mode},
	{"sprite_drawn", test_sprite_drawn},
	{"sprite_sprite_collision", test_sprite_sprite_collision},
	{"den_off", test_den_off},
	{"bank_from_cia2", test_bank_from_cia2},
	{"sprite_background_collision", test_sprite_background_collision},
	{"register_read_back", test_register_read_back},
	{"raster_read_back", test_raster_read_back},
	{"irq_latch", test_irq_latch},
	{"38_columns", test_38_columns},
	{"24_rows", test_24_rows},
	{"side_border_covers_sprite", test_side_border_covers_sprite},
	{"sprite_wraps", test_sprite_wraps},
	{"invalid_mode", test_invalid_mode},
	{"sprite_from_character_rom", test_sprite_from_character_rom},
	{"bad_lines_and_sprites_steal_cycles", test_bad_lines_and_sprites_steal_cycles},
	{"sprite_dma_starts_on_its_line", test_sprite_dma_starts_on_its_line},
	{"y_expanded_sprite", test_y_expanded_sprite},
	{"rows_follow_bad_lines", test_rows_follow_bad_lines},
	{"idle_state", test_idle_state},
	{"row_draws_fetched_cells", test_row_draws_fetched_cells},
	{"write_lands_mid_line", test_write_lands_mid_line},
	{"raster_compare_written_on_its_line", test_raster_compare_written_on_its_line},
	{"raster_read_in_last_cycle", test_raster_read_in_last_cycle},
	{"raster_read_after_page_cross", test_raster_read_after_page_cross},
	{"exec_frame_is_one_picture", test_exec_frame_is_one_picture},
	{"sprite_pointer_cycles", test_sprite_pointer_cycles},
};

const dd_test_suite c64_vic_suite = {"vic", cases, sizeof cases / sizeof cases[0]};
