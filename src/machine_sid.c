/* lib64 by Zac Walker
 *
 * SID tunes: a PSID or RSID tune's header read without playing it, the player a machine installs to play one - its
 * driver in the C64's memory and its front end on the C64's screen - and the machine's sound.
 */

#include "machine_state.h"

#include "lib64/keyboard.h"
#include "lib64/machine.h"
#include "lib64/sid.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	/* The player driver's memory: the NMI and IRQ handlers, then the main driver, all below the text screen. */
	C64_SID_NMI_HANDLER = 0x0334,
	C64_SID_IRQ_HANDLER = 0x0340, /* simple handler (regs saved by kernal) */
	C64_SID_IRQ_FULL = 0x0360,    /* full handler (saves its own regs) */
	C64_SID_DRIVER = 0x0390,      /* main driver */
	C64_SID_UI_BLOCK = 0xA0,      /* reversed space: a solid block */
	C64_SID_UI_TROUGH = 0x40,     /* horizontal line: the empty meter */
	C64_SID_V1_HEADER_SIZE = 0x76,
	C64_SID_HEADER_SIZE = 0x7C
};

/* One of a header's text fields as the player reads it: trimmed, NUL-terminated and zero after, len bytes of text. */
typedef struct sid_text
{
	char text[C64_SID_TUNE_TEXT_CAP];
	size_t len;
} sid_text;

/* A tune's header as the player reads it. */
typedef struct sid_info
{
	bool rsid;
	uint32_t version;
	sid_text title;
	sid_text author;
	sid_text released;
	uint32_t songs;
	uint32_t start_song;
	bool chip_8580;
	bool ntsc;
	uint16_t load_address;
	uint16_t init_address;
	uint16_t play_address;
	dd_view_u8 program;
	uint32_t speed;
} sid_info;

static uint16_t sid_be16(dd_view_u8 file, size_t at)
{
	return (uint16_t)((uint32_t)c64_view_u8_at(file, at) << 8 | c64_view_u8_at(file, at + 1));
}

static uint32_t sid_be32(dd_view_u8 file, size_t at)
{
	return (uint32_t)sid_be16(file, at) << 16 | sid_be16(file, at + 2);
}

/* The $0001 memory configuration a routine at addr needs, so the right ROMs and I/O are banked in when it runs. */
static uint8_t sid_io_map(uint16_t addr, bool is_rsid)
{
	if (is_rsid || addr == 0 || addr < 0xA000)
	{
		return 0x37;
	}
	if (addr < 0xD000)
	{
		return 0x36;
	}
	return addr >= 0xE000 ? 0x35 : 0x34;
}

/* One of the header's 32-byte text fields: up to its NUL, anything unprintable as a space, the padding trimmed. */
static sid_text sid_header_text(dd_view_u8 field)
{
	sid_text t;
	memset(&t, 0, sizeof t);
	for (size_t i = 0; i < field.len && i < sizeof t.text - 1 && c64_view_u8_at(field, i) != 0; ++i)
	{
		const uint8_t c = c64_view_u8_at(field, i);
		t.text[t.len++] = c >= 0x20 && c < 0x7F ? (char)c : ' ';
	}
	while (t.len > 0 && t.text[t.len - 1] == ' ')
	{
		t.text[--t.len] = '\0';
	}
	return t;
}

/* Accepts exactly the files the player plays. */
static dd_status read_sid_image(dd_view_u8 file, sid_info* out)
{
	const uint32_t psid = 0x50534944; /* "PSID" */
	const uint32_t rsid = 0x52534944; /* "RSID" */
	uint32_t magic;
	uint16_t data_offset;
	uint16_t load_address;
	uint16_t init_address;
	uint16_t songs;
	uint16_t start_song;
	uint16_t flags;
	uint16_t actual_load;
	size_t header_size;
	dd_view_u8 program;

	memset(out, 0, sizeof *out);
	if (file.len == 0)
	{
		return DD_TRUNCATED;
	}
	magic = file.len >= 4 ? sid_be32(file, 0) : 0;
	if (magic != psid && magic != rsid)
	{
		return DD_UNSUPPORTED;
	}
	if (file.len < 6)
	{
		return DD_TRUNCATED;
	}

	out->rsid = magic == rsid;
	out->version = sid_be16(file, 4);
	if (out->version < (out->rsid ? 2u : 1u) || out->version > 4)
	{
		return DD_UNSUPPORTED;
	}
	header_size = out->version == 1 ? (size_t)C64_SID_V1_HEADER_SIZE : (size_t)C64_SID_HEADER_SIZE;
	if (file.len < header_size)
	{
		return DD_TRUNCATED;
	}
	data_offset = sid_be16(file, 6);
	if (data_offset < header_size)
	{
		return DD_MALFORMED;
	}
	if (data_offset >= file.len)
	{
		return DD_TRUNCATED;
	}

	load_address = sid_be16(file, 8);
	init_address = sid_be16(file, 10);
	songs = sid_be16(file, 14);
	start_song = sid_be16(file, 16);
	flags = out->version >= 2 ? sid_be16(file, 118) : 0;

	program = c64_view_u8_from(file, data_offset);
	actual_load = load_address;
	if (load_address == 0)
	{
		if (program.len <= 2)
		{
			return DD_TRUNCATED;
		}
		actual_load = (uint16_t)(c64_view_u8_at(program, 0) | (uint32_t)c64_view_u8_at(program, 1) << 8);
		program = c64_view_u8_from(program, 2);
	}
	if (init_address == 0)
	{
		init_address = actual_load;
	}
	if (program.len > (size_t)C64_RAM_SIZE - actual_load)
	{
		return DD_MALFORMED;
	}

	/* The header is untrusted: the tune count is clamped to what the driver's LDA #song can encode. */
	out->songs = songs > 0 ? (songs < 256 ? songs : 256) : 1;
	out->start_song = start_song != 0 ? start_song : 1;
	if (out->start_song > out->songs)
	{
		out->start_song = out->songs;
	}
	out->chip_8580 = ((flags >> 4) & 0x03) == 2;
	out->ntsc = ((flags >> 2) & 0x03) == 2;
	out->load_address = actual_load;
	out->init_address = init_address;
	out->play_address = sid_be16(file, 12);
	out->title = sid_header_text(c64_view_u8_sub(file, 0x16, 32));
	out->author = sid_header_text(c64_view_u8_sub(file, 0x36, 32));
	out->released = sid_header_text(c64_view_u8_sub(file, 0x56, 32));
	out->program = program;
	out->speed = sid_be32(file, 18);
	return DD_OK;
}

/* A 1 KB page in VIC bank 0 for the player's text screen that the tune image does not sit in. $0400 is the usual answer;
   a tune loading there pushes the screen out of its way. */
static uint16_t sid_player_screen_base(uint16_t load, size_t len)
{
	static const uint16_t candidates[] = {0x0400, 0x0800, 0x0C00, 0x3C00, 0x3800};
	const uint32_t end = load + (uint32_t)len;
	for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; ++i)
	{
		const uint16_t base = candidates[i];
		if (end <= base || load >= base + 0x0400u)
		{
			return base;
		}
	}
	return 0x0400;
}

/* Text mode, screen at the player's page, characters from the ROM at $1000, black border and background. Re-asserted
   every frame, so the display survives a tune that programs VIC registers of its own. */
static void sid_player_setup_video(c64_machine_state* s)
{
	s->vic.regs[0x11] = 0x1B;
	s->vic.regs[0x16] = 0x08;
	s->vic.regs[0x18] = (uint8_t)(((uint32_t)(s->sid_player.screen_base >> 10) << 4) | 0x04);
	s->vic.regs[0x20] = 0;
	s->vic.regs[0x21] = 0;
	s->cia2.regs[0] = 0x03; /* VIC bank 0 */
	s->cia2.regs[2] = 0x3F;
}

static uint8_t sid_screen_code(char c)
{
	const uint8_t u = (uint8_t)c;
	if (u >= 'a' && u <= 'z')
	{
		return (uint8_t)(u - 'a' + 1);
	}
	if (u >= 'A' && u <= 'Z')
	{
		return (uint8_t)(u - 'A' + 1);
	}
	if (u >= 0x20 && u <= 0x3F)
	{
		return u; /* space through '?' share their codes */
	}
	if (u == '[')
	{
		return 27;
	}
	return u == ']' ? 29 : 32;
}

/* Screen codes and colour nybbles written straight into the memory the VIC reads, clipped to the 40x25 display. */
typedef struct sid_screen
{
	uint8_t* ram;
	uint8_t* colour;
	uint16_t base;
} sid_screen;

static void screen_put(const sid_screen* w, uint32_t x, uint32_t y, uint8_t code, uint8_t colour_index)
{
	if (x >= 40 || y >= 25)
	{
		return;
	}
	const uint32_t i = y * 40 + x;
	w->ram[w->base + i] = code;
	w->colour[i] = colour_index;
}

static void screen_text(const sid_screen* w, uint32_t x, uint32_t y, const char* s, uint8_t colour_index)
{
	for (uint32_t i = 0; s[i] != '\0'; ++i)
	{
		screen_put(w, x + i, y, sid_screen_code(s[i]), colour_index);
	}
}

static void sid_player_paint(c64_machine_state* s)
{
	c64_sid_player* p = &s->sid_player;
	const sid_screen w = {s->RAM, s->color_ram, p->screen_base};
	char field[16];
	int64_t elapsed;
	uint32_t shown;
	uint32_t volume;

	/* The player puts its screen where all of it is in RAM, and a restored snapshot is held to the same. */
	C64_CHECK((uint32_t)p->screen_base + 1000u <= (uint32_t)C64_RAM_SIZE);
	sid_player_setup_video(s);
	for (uint32_t i = 0; i < 1000; ++i)
	{
		s->RAM[p->screen_base + i] = 32;
		s->color_ram[i] = 14;
	}

	screen_text(&w, 7, 1, "*** LIB64 SID PLAYER ***", 7);

	screen_text(&w, 2, 3, "NAME", 12);
	screen_text(&w, 11, 3, p->title, 1);
	screen_text(&w, 2, 4, "AUTHOR", 12);
	screen_text(&w, 11, 4, p->author, 1);
	screen_text(&w, 2, 5, "RELEASED", 12);
	screen_text(&w, 11, 5, p->released, 1);

	elapsed = (s->clock_ticks - p->start_ticks) / (int64_t)p->clock_hz;
	screen_text(&w, 2, 7, "CHIP", 12);
	screen_text(&w, 11, 7, p->chip_8580 ? "8580" : "6581", 3);
	screen_text(&w, 20, 7, "TIMING", 12);
	screen_text(&w, 29, 7, p->timed_by_cia ? "CIA" : "VBLANK", 3);
	screen_text(&w, 2, 8, "TIME", 12);
	(void)snprintf(field, sizeof field, "%02" PRId64 ":%02" PRId64, (elapsed / 60) % 100, elapsed % 60);
	screen_text(&w, 11, 8, field, 3);

	/* Sub-tunes. Nine fit the number keys, which is more than almost every tune uses; any beyond are shown as a count. */
	screen_text(&w, 2, 10, "TRACK", 12);
	shown = p->songs < 9 ? p->songs : 9;
	for (uint32_t i = 0; i < shown; ++i)
	{
		const bool selected = i + 1 == p->song;
		const uint8_t reverse = selected ? 0x80 : 0;
		const uint8_t colour = (uint8_t)(selected ? 1 : 12);
		const uint32_t x = 10 + i * 3;
		screen_put(&w, x, 10, (uint8_t)(32 | reverse), colour);
		screen_put(&w, x + 1, 10, (uint8_t)((0x31 + i) | reverse), colour);
		screen_put(&w, x + 2, 10, (uint8_t)(32 | reverse), colour);
	}
	if (p->songs > shown)
	{
		(void)snprintf(field, sizeof field, "+%" PRIu32, p->songs - shown);
		screen_text(&w, 10 + shown * 3, 10, field, 11);
	}

	/* Live voice meters. The registers are write-only, so the envelope level comes from the chip itself: it is what
	   makes a voice audible. */
	for (uint32_t v = 0; v < 3; ++v)
	{
		const uint32_t y = 12 + v;
		const uint8_t env = c64_sid_chip_envelope_level(&s->sid, v);
		const uint8_t ctrl = s->sid_regs[v * 7 + 4];
		const uint32_t filled = (uint32_t)env * 16 / 256;
		uint32_t peak_cell;
		const char* wave;

		p->peak[v] = (uint8_t)(env > p->peak[v] ? env : (p->peak[v] > 6 ? p->peak[v] - 6 : 0));
		peak_cell = (uint32_t)p->peak[v] * 16 / 256;

		(void)snprintf(field, sizeof field, "V%" PRIu32, v + 1);
		screen_text(&w, 2, y, field, 12);
		screen_put(&w, 5, y, sid_screen_code('['), 11);
		for (uint32_t i = 0; i < 16; ++i)
		{
			const uint8_t colour = (uint8_t)(i < 9 ? 5 : i < 13 ? 7 : 2);
			if (i < filled)
			{
				screen_put(&w, 6 + i, y, C64_SID_UI_BLOCK, colour);
			}
			else if (i == peak_cell)
			{
				screen_put(&w, 6 + i, y, C64_SID_UI_BLOCK, 1);
			}
			else
			{
				screen_put(&w, 6 + i, y, C64_SID_UI_TROUGH, 11);
			}
		}
		screen_put(&w, 22, y, sid_screen_code(']'), 11);

		wave = (ctrl & 0x80) != 0   ? "NOISE"
		       : (ctrl & 0x40) != 0 ? "PULSE"
		       : (ctrl & 0x20) != 0 ? "SAW"
		       : (ctrl & 0x10) != 0 ? "TRI"
		                            : "OFF";
		screen_text(&w, 24, y, wave, (uint8_t)((ctrl & 0x01) != 0 ? 7 : 11));
		(void)snprintf(field, sizeof field, "%04" PRIX16,
		               (uint16_t)(s->sid_regs[v * 7] | (uint32_t)s->sid_regs[v * 7 + 1] << 8));
		screen_text(&w, 31, y, field, 11);
	}

	screen_text(&w, 2, 16, "VOLUME", 12);
	volume = s->sid_regs[0x18] & 0x0Fu;
	for (uint32_t i = 0; i < 15; ++i)
	{
		screen_put(&w, 11 + i, 16, (uint8_t)(i < volume ? C64_SID_UI_BLOCK : C64_SID_UI_TROUGH),
		           (uint8_t)(i < volume ? 3 : 11));
	}

	screen_text(&w, 2, 22, "1-9", 7);
	screen_text(&w, 6, 22, "SELECT TRACK", 12);
	screen_text(&w, 2, 23, "X", 7);
	screen_text(&w, 6, 23, "STOP AND RETURN TO BASIC", 12);
}

/* The player's only controls: 1-9 pick a sub-tune and X stops it. */
static const c64_key sid_song_keys[9] = {C64_KEY_DIGIT_1, C64_KEY_DIGIT_2, C64_KEY_DIGIT_3,
                                         C64_KEY_DIGIT_4, C64_KEY_DIGIT_5, C64_KEY_DIGIT_6,
                                         C64_KEY_DIGIT_7, C64_KEY_DIGIT_8, C64_KEY_DIGIT_9};

/* A key that went down since the last step: its matrix bit is clear now and was set then. */
static bool sid_key_pressed_now(const c64_machine_state* s, c64_key k)
{
	const c64_key_chord chord = c64_key_positions(k);
	const c64_key_position at = chord.positions[0];
	const uint8_t mask = (uint8_t)(1u << at.col); /* matrix bits are active low */
	return (s->key_matrix[at.row] & mask) == 0 && (s->sid_player.prev_keys[at.row] & mask) != 0;
}

void c64_sid_player_step(c64_machine* m)
{
	c64_machine_state* s = &m->st;
	c64_sid_player* p = &s->sid_player;
	uint32_t select = 0;
	bool stop;

	for (uint32_t i = 0; i < 9 && i < p->songs; ++i)
	{
		if (sid_key_pressed_now(s, sid_song_keys[i]))
		{
			select = i + 1;
		}
	}
	stop = sid_key_pressed_now(s, C64_KEY_X);
	memcpy(p->prev_keys, s->key_matrix, sizeof p->prev_keys);

	if (stop)
	{
		c64_machine_stop_sid(m);
	}
	else if (select != 0 && select != p->song)
	{
		/* select is one of the tune's sub-tunes, so the restart cannot fail */
		(void)c64_machine_sid_select_song(m, select);
	}
	else
	{
		sid_player_paint(s);
	}
}

/* The bytes of a piece of the driver, written into RAM at *at, which moves on past them. */
static void put_bytes(c64_machine_state* s, uint16_t* at, dd_view_u8 bytes)
{
	for (size_t i = 0; i < bytes.len; ++i)
	{
		s->RAM[*at] = bytes.p[i];
		*at = (uint16_t)(*at + 1);
	}
}

/* The handler's call of the play routine: banking for it in, a zero in A, the call, and the banking put back. */
static void put_play_call(c64_machine_state* s, uint16_t* at, uint8_t play_io, uint16_t play_address)
{
	const uint8_t call[] = {
		0xA5,
		0x01,
		0x48, /* LDA $01; PHA */
		0xA9,
		play_io,
		0x85,
		0x01, /* LDA #play_io; STA $01 */
		0xA9,
		0x00, /* LDA #$00 */
		0x20,
		(uint8_t)(play_address & 0xFF),
		(uint8_t)(play_address >> 8), /* JSR play */
		0x68,
		0x85,
		0x01, /* PLA; STA $01 */
	};
	put_bytes(s, at, dd_view_of(call, sizeof call));
}

/* The end of a handler: the raster and CIA interrupts acknowledged, the registers the KERNAL saved pulled, and RTI. */
static void put_handler_exit(c64_machine_state* s, uint16_t* at)
{
	static const uint8_t exit_bytes[] = {
		0xA9, 0xFF, 0x8D, 0x19, 0xD0,      /* LDA #$FF; STA $D019 */
		0xAD, 0x0D, 0xDC,                  /* LDA $DC0D */
		0x68, 0xA8, 0x68, 0xAA, 0x68, 0x40 /* PLA;TAY;PLA;TAX;PLA;RTI */
	};
	put_bytes(s, at, dd_view_of(exit_bytes, sizeof exit_bytes));
}

/* Plays the tune in file, which may be the tune the machine holds: the reset drops the machine's hold on it, and the
   file is read before anything is written. */
static dd_status load_tune(c64_machine* m, dd_view_u8 file, uint32_t song, const c64_sid_model* model_override)
{
	sid_info info;
	c64_machine_state* s = &m->st;
	c64_sid_player* p = &s->sid_player;
	dd_status parsed;
	c64_sid_model model;
	uint32_t clock_hz;
	uint32_t song_number;
	uint8_t song0;
	bool use_cia;
	bool ntsc_vblank;
	uint16_t timer;
	uint8_t init_io;
	uint8_t play_io;

	parsed = read_sid_image(file, &info);
	if (parsed != DD_OK)
	{
		return parsed;
	}

	clock_hz = info.ntsc ? (uint32_t)C64_NTSC_CLOCK_HZ : (uint32_t)C64_PAL_CLOCK_HZ;

	/* 1-based song selection; fall back to the file's default. */
	song_number = song > 0 ? song : info.start_song;
	if (song_number > info.songs)
	{
		song_number = info.songs;
	}
	if (song_number < 1)
	{
		song_number = 1;
	}
	song0 = (uint8_t)(song_number - 1);

	/* Fresh machine, then load the tune image and the player driver. */
	model = model_override != NULL ? *model_override : info.chip_8580 ? C64_SID_MOS8580 : C64_SID_MOS6581;
	c64_state_reset(s);
	s->RAM[0] = 0x2F; /* as the KERNAL's IOINIT, which the driver runs without, sets the processor port's direction */
	c64_sid_chip_set_chip_model(&s->sid, model);
	/* An NTSC tune's frequencies were written for the NTSC clock: run the chip at it, so the pitch is right, and the play
	   routine at NTSC rates below. */
	c64_sid_chip_set_sampling_parameters(&s->sid, (double)clock_hz, s->sid.sampling_frequency);

	if (info.program.len != 0)
	{
		memcpy(s->RAM + info.load_address, info.program.p, info.program.len);
	}

	use_cia = ((info.speed >> (song0 < 32 ? song0 : 31)) & 1u) != 0;
	/* The KERNAL's 60 Hz timer for a CIA-timed tune. The emulated VIC is PAL, so an NTSC tune timed by the vertical blank
	   gets a CIA timer at the NTSC frame rate instead (263 lines of 65 cycles) rather than PAL's 50 Hz raster IRQ. */
	ntsc_vblank = info.ntsc && !use_cia;
	timer = (uint16_t)(ntsc_vblank ? 263 * 65 : info.ntsc ? 0x4295 : 0x4025);
	init_io = sid_io_map(info.init_address, info.rsid);
	play_io = sid_io_map(info.play_address, info.rsid);

	{
		/* NMI handler: RTI. */
		uint16_t at = C64_SID_NMI_HANDLER;
		static const uint8_t rti[] = {0x40};
		put_bytes(s, &at, dd_view_of(rti, sizeof rti));
	}

	/* Simple IRQ handler (entered via the kernal, which already saved A/X/Y). */
	{
		uint16_t at = C64_SID_IRQ_HANDLER;
		if (info.play_address != 0)
		{
			put_play_call(s, &at, play_io, info.play_address);
		}
		put_handler_exit(s, &at);
	}

	/* Full IRQ handler (saves its own registers; used via the hardware vector). */
	{
		uint16_t at = C64_SID_IRQ_FULL;
		static const uint8_t save_regs[] = {0x48, 0x8A, 0x48, 0x98, 0x48}; /* PHA;TXA;PHA;TYA;PHA */
		put_bytes(s, &at, dd_view_of(save_regs, sizeof save_regs));
		if (info.play_address != 0)
		{
			put_play_call(s, &at, play_io, info.play_address);
		}
		put_handler_exit(s, &at);
	}

	/* Main driver at $0390. */
	{
		uint16_t at = C64_SID_DRIVER;
		static const uint8_t prologue[] = {
			0x78,                                           /* SEI */
			0xA9, 0x00, 0x8D, 0x1A, 0xD0,                   /* LDA #0; STA $D01A */
			0xAD, 0x19, 0xD0, 0x8D, 0x19, 0xD0,             /* LDA $D019; STA $D019 */
			0xA9, 0x7F, 0x8D, 0x0D, 0xDC, 0x8D, 0x0D, 0xDD, /* LDA #$7F; STA $DC0D, $DD0D */
			0xAD, 0x0D, 0xDC, 0xAD, 0x0D, 0xDD,             /* LDA $DC0D; LDA $DD0D */
			0xA9, 0x0F, 0x8D, 0x18, 0xD4,                   /* LDA #$0F; STA $D418 */
		};
		const uint8_t setup[] = {
			0xA9,
			(uint8_t)(timer & 0xFF),
			0x8D,
			0x04,
			0xDC, /* CIA1 timer A latch */
			0xA9,
			(uint8_t)(timer >> 8),
			0x8D,
			0x05,
			0xDC,
			0xA9,
			init_io,
			0x85,
			0x01, /* LDA #init_io; STA $01 */
			0xA9,
			song0,
			0x20,
			(uint8_t)(info.init_address & 0xFF),
			(uint8_t)(info.init_address >> 8), /* JSR init */
			0xA9,
			0x37,
			0x85,
			0x01, /* LDA #$37; STA $01 */
		};
		static const uint8_t cia_irq[] = {
			0xA9, 0x81, 0x8D, 0x0D, 0xDC, /* enable CIA1 timer A IRQ */
			0xA9, 0x01, 0x8D, 0x0E, 0xDC, /* start CIA1 timer A */
		};
		static const uint8_t raster_irq[] = {
			0xA9, 0x1B, 0x8D, 0x11, 0xD0, /* VIC raster IRQ setup */
			0xA9, 0x00, 0x8D, 0x12, 0xD0, 0xA9, 0x01, 0x8D, 0x1A, 0xD0,
		};
		static const uint8_t timer_only[] = {0xA9, 0x01, 0x8D, 0x0E, 0xDC}; /* just start CIA1 timer A */
		static const uint8_t cli[] = {0x58};                                /* CLI */
		uint8_t jmp_idle[3];
		uint16_t idle;

		put_bytes(s, &at, dd_view_of(prologue, sizeof prologue));
		put_bytes(s, &at, dd_view_of(setup, sizeof setup));
		if (info.play_address != 0 && (use_cia || ntsc_vblank))
		{
			put_bytes(s, &at, dd_view_of(cia_irq, sizeof cia_irq));
		}
		else if (info.play_address != 0)
		{
			put_bytes(s, &at, dd_view_of(raster_irq, sizeof raster_irq));
		}
		else
		{
			put_bytes(s, &at, dd_view_of(timer_only, sizeof timer_only));
		}
		put_bytes(s, &at, dd_view_of(cli, sizeof cli));
		idle = at;
		jmp_idle[0] = 0x4C; /* JMP * (idle loop) */
		jmp_idle[1] = (uint8_t)(idle & 0xFF);
		jmp_idle[2] = (uint8_t)(idle >> 8);
		put_bytes(s, &at, dd_view_of(jmp_idle, sizeof jmp_idle));
	}

	/* Hardware vectors ($FFFA-$FFFF) and software vectors ($0314-$0319). */
	{
		uint16_t at = 0xFFFA;
		static const uint8_t hw[] = {C64_SID_NMI_HANDLER & 0xFF, C64_SID_NMI_HANDLER >> 8, C64_SID_DRIVER & 0xFF,
		                             C64_SID_DRIVER >> 8,        C64_SID_IRQ_FULL & 0xFF,  C64_SID_IRQ_FULL >> 8};
		static const uint8_t sw[] = {C64_SID_IRQ_HANDLER & 0xFF, C64_SID_IRQ_HANDLER >> 8,   C64_SID_IRQ_HANDLER & 0xFF,
		                             C64_SID_IRQ_HANDLER >> 8,   C64_SID_NMI_HANDLER & 0xFF, C64_SID_NMI_HANDLER >> 8};
		put_bytes(s, &at, dd_view_of(hw, sizeof hw));
		at = 0x0314;
		put_bytes(s, &at, dd_view_of(sw, sizeof sw));
	}

	/* Memory configuration and CPU state to enter the driver. */
	s->RAM[0x0001] = 0x35;
	c64_state_update_memory_map(s);
	s->cpu.pc = C64_SID_DRIVER;
	s->cpu.a = song0;
	s->cpu.x = 0;
	s->cpu.y = 0;
	s->cpu.sp = 0xFF;
	s->cpu.status = C64_FLAG_CONSTANT | C64_FLAG_INTERRUPT;

	/* The machine holds the tune, so another sub-tune can be started; the front end takes the header's metadata and puts
	   the screen where the tune does not lie. */
	c64_media_hold(s, C64_MEDIUM_TUNE, file);

	p->active = true;
	memcpy(p->title, info.title.text, sizeof p->title);
	memcpy(p->author, info.author.text, sizeof p->author);
	memcpy(p->released, info.released.text, sizeof p->released);
	p->chip_8580 = model == C64_SID_MOS8580;
	p->timed_by_cia = use_cia;
	p->songs = info.songs;
	p->song = song_number;
	p->start_ticks = s->clock_ticks;
	p->clock_hz = clock_hz;
	p->screen_base = sid_player_screen_base(info.load_address, info.program.len);
	sid_player_setup_video(s);
	sid_player_paint(s);

	c64_machine_set_audio_enabled(m, true);
	return DD_OK;
}

dd_status c64_machine_load_sid(c64_machine* m, dd_view_u8 file, uint32_t song)
{
	return load_tune(m, file, song, NULL);
}

bool c64_machine_sid_player_active(const c64_machine* m)
{
	return m->st.sid_player.active;
}

uint32_t c64_machine_sid_song_count(const c64_machine* m)
{
	const c64_sid_player* p = &m->st.sid_player;
	return p->active ? p->songs : 0;
}

uint32_t c64_machine_sid_song(const c64_machine* m)
{
	const c64_sid_player* p = &m->st.sid_player;
	return p->active ? p->song : 0;
}

dd_status c64_machine_sid_select_song(c64_machine* m, uint32_t song)
{
	const c64_sid_player* p = &m->st.sid_player;
	const c64_sid_model model = c64_machine_sid_model(m);
	if (!p->active)
	{
		return DD_NOT_FOUND;
	}
	if (song < 1 || song > p->songs)
	{
		return DD_INVALID_ARGUMENT;
	}
	return load_tune(m, c64_medium_bytes(&m->st, C64_MEDIUM_TUNE), song, &model);
}

void c64_machine_stop_sid(c64_machine* m)
{
	c64_state_reset(&m->st); /* also clears the player state */
	c64_machine_set_audio_enabled(m, true);
}

/* ---- A tune's header ------------------------------------------------------------------------------------------ */

dd_status c64_read_sid_tune(dd_view_u8 file, c64_sid_tune* out)
{
	sid_info info;
	const dd_status status = read_sid_image(file, &info);

	C64_CHECK(out != NULL);
	if (status != DD_OK)
	{
		return status;
	}
	memset(out, 0, sizeof *out);
	out->songs = info.songs;
	out->start_song = info.start_song;
	out->version = info.version;
	out->load_address = info.load_address;
	out->init_address = info.init_address;
	out->play_address = info.play_address;
	out->rsid = info.rsid;
	out->chip_8580 = info.chip_8580;
	out->ntsc = info.ntsc;
	out->title_len = (uint8_t)info.title.len;
	out->author_len = (uint8_t)info.author.len;
	out->released_len = (uint8_t)info.released.len;
	memcpy(out->title, info.title.text, sizeof out->title);
	memcpy(out->author, info.author.text, sizeof out->author);
	memcpy(out->released, info.released.text, sizeof out->released);
	return DD_OK;
}

dd_string c64_sid_tune_title(const c64_sid_tune* tune)
{
	return dd_string_make((const uint8_t*)tune->title, tune->title_len);
}

dd_string c64_sid_tune_author(const c64_sid_tune* tune)
{
	return dd_string_make((const uint8_t*)tune->author, tune->author_len);
}

dd_string c64_sid_tune_released(const c64_sid_tune* tune)
{
	return dd_string_make((const uint8_t*)tune->released, tune->released_len);
}

/* ---- Sound ----------------------------------------------------------------------------------------------------- */

enum
{
	/* A span to make sound of is cut to this - after a reset, say - rather than narrowed badly. */
	AUDIO_MAX_CYCLES = 1000000
};

void c64_machine_set_audio_enabled(c64_machine* m, bool enabled)
{
	c64_machine_state* s = &m->st;
	s->audio_enabled = enabled;
	/* The span not yet heard is skipped, so the writes queued within it take effect now, before any later one. */
	c64_sid_chip_flush_writes(&s->sid);
	/* Sync the SID's audio clock to the current CPU cycle, so the first generate_audio() call only renders one frame. */
	s->sid.audio_cycle = s->clock_ticks;
}

void c64_machine_set_sid_model(c64_machine* m, c64_sid_model model)
{
	c64_sid_chip_set_chip_model(&m->st.sid, model);
	if (m->st.sid_player.active)
	{
		m->st.sid_player.chip_8580 = m->st.sid.model == C64_SID_MOS8580;
		sid_player_paint(&m->st);
	}
}

c64_sid_model c64_machine_sid_model(const c64_machine* m)
{
	return m->st.sid.model;
}

void c64_machine_set_audio_sample_rate(c64_machine* m, uint32_t hz)
{
	c64_sid_chip_set_sampling_parameters(&m->st.sid, m->st.sid.clock_frequency, (double)hz);
}

uint32_t c64_machine_audio_sample_rate(const c64_machine* m)
{
	return (uint32_t)m->st.sid.sampling_frequency;
}

/* The cycles the next generate_audio makes sound of. */
static int64_t audio_cycles(const c64_machine_state* s)
{
	const int64_t cycles = s->clock_ticks - s->sid.audio_cycle;
	if (!s->audio_enabled || cycles <= 0)
	{
		return 0;
	}
	return cycles < AUDIO_MAX_CYCLES ? cycles : AUDIO_MAX_CYCLES;
}

size_t c64_machine_audio_samples(const c64_machine* m)
{
	return c64_sid_chip_samples_for(&m->st.sid, audio_cycles(&m->st));
}

dd_status c64_machine_generate_audio(c64_machine* m, dd_slice_i16 out, size_t* written)
{
	c64_machine_state* s = &m->st;
	const int64_t cycles = audio_cycles(s);
	const int64_t start = s->sid.audio_cycle;

	C64_CHECK(written != NULL);
	*written = 0;
	if (out.len < c64_sid_chip_samples_for(&s->sid, cycles))
	{
		return DD_TOO_SMALL;
	}
	if (!s->audio_enabled)
	{
		return DD_OK;
	}
	s->sid.audio_cycle = s->clock_ticks;
	if (cycles > 0)
	{
		*written = c64_sid_chip_clock(&s->sid, (int32_t)cycles, out, start);
	}
	return DD_OK;
}

void c64_machine_capture_sid(const c64_machine* m, c64_sid_snapshot* out)
{
	const c64_machine_state* s = &m->st;
	memcpy(out->regs, s->sid_regs, sizeof out->regs);
	memcpy(out->writes, s->sid_writes, sizeof out->writes);
	for (uint32_t v = 0; v < 3; ++v)
	{
		out->envelope[v] = c64_sid_chip_envelope_level(&s->sid, v);
	}
}

void c64_machine_set_sid_voice_muted(c64_machine* m, uint32_t voice, bool muted)
{
	c64_sid_chip_set_voice_muted(&m->st.sid, voice, muted);
}

bool c64_machine_sid_voice_muted(const c64_machine* m, uint32_t voice)
{
	return c64_sid_chip_voice_muted(&m->st.sid, voice);
}
