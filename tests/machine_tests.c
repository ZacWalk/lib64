/* lib64 by Zac Walker
 *
 * The machine as a user meets it: booting to BASIC, typing at it through the keyboard buffer and the matrix, function
 * keys, RESTORE, the picture it draws, loading and checking a PRG, cartridges - their fixtures, their banking and the
 * hardware types whose bank switching is easiest to get wrong - the RAM under I/O, and an external IRQ.
 */

#include "c64_test.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	FRAME = 63 * 312
};

static uint8_t* io(c64_machine* m, uint16_t address)
{
	return c64_test_io(m, address);
}

static void run_frames(c64_machine* m, int32_t frames)
{
	for (int32_t i = 0; i < frames; ++i)
	{
		c64_machine_exec(m, FRAME);
	}
}

/* A machine booted to READY, or null with the test failed. */
static c64_machine* booted_machine(dd_test* t, const char* why)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return NULL;
	}
	if (!dd_test_expect(t, c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT), why, __FILE__,
	                    __LINE__))
	{
		c64_test_free(t, m);
		return NULL;
	}
	return m;
}

static void test_boots_to_basic(dd_test* t)
{
	c64_machine* m = booted_machine(t, "boots to READY prompt");
	if (m == NULL)
	{
		return;
	}
	/* The whole cold-start screen: the banner and the free memory, not just READY. */
	(void)dd_test_expect(t, c64_test_screen_contains(m, "COMMODORE 64 BASIC V2"), "shows BASIC startup banner",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_test_screen_contains(m, "38911 BASIC BYTES FREE"), "shows free memory message",
	                     __FILE__, __LINE__);
	/* Driving the periodic IRQ the way the GUI app does must not derail the KERNAL: a mis-vectored IRQ unbalances the
	   stack and wipes the screen down to a bare READY prompt. */
	c64_test_run_app_style_ticks(m, 200);
	(void)dd_test_expect(t,
	                     c64_test_screen_contains(m, "COMMODORE 64 BASIC V2") && c64_test_screen_contains(m, "READY."),
	                     "keeps full screen after periodic IRQs", __FILE__, __LINE__);
	c64_test_type_line(m, "PRINT 6*7");
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "42", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "executes interactive BASIC", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* Function keys put their PETSCII codes in the keyboard buffer as other keys do, and a running program GETs them. */
static void test_function_key(dd_test* t)
{
	c64_machine* m = booted_machine(t, "boots for function-key test");
	if (m == NULL)
	{
		return;
	}
	c64_test_type_line(m, "10 GET A$:IF A$=\"\" THEN 10");
	c64_test_type_line(m, "20 PRINT ASC(A$)");
	c64_test_type_line(m, "RUN");
	c64_machine_exec(m, 1000000); /* RUN, and into the GET loop */
	c64_test_add_char(m, 133);    /* F1 */
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "133", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "function key F1 reaches a running program", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A key held in CIA1's matrix is picked up by the KERNAL's scan and typed: Q, at row 7, column 6, not in the banner. */
static void test_keyboard_matrix(dd_test* t)
{
	c64_machine* m = booted_machine(t, "boots for keyboard-matrix test");
	if (m == NULL)
	{
		return;
	}
	c64_machine_set_key(m, 7, 6, true);
	for (int i = 0; i < 8; ++i)
	{
		c64_machine_exec(m, 20000); /* held across several scans */
	}
	c64_machine_set_key(m, 7, 6, false);
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "Q", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "keyboard matrix types through the kernal scan", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void tap(c64_machine* m, uint32_t row, uint32_t col)
{
	c64_machine_queue_key(m, row, col, true);
	c64_machine_queue_key(m, row, col, false);
}

/* A press and its release can both come between two exec calls; queue_key holds each change for a whole exec, so
   instant taps - a doubled letter and a shifted key among them - type intact, and nothing is left held. */
static void test_queued_taps(dd_test* t)
{
	c64_machine* m = booted_machine(t, "boots for key-tap test");
	bool released = true;
	if (m == NULL)
	{
		return;
	}
	tap(m, 5, 2);                         /* L */
	tap(m, 5, 2);                         /* L */
	tap(m, 4, 6);                         /* O */
	c64_machine_queue_key(m, 1, 7, true); /* SHIFT and 2: a quote */
	tap(m, 7, 3);
	c64_machine_queue_key(m, 1, 7, false);
	run_frames(m, 25);
	(void)dd_test_expect(t, c64_test_screen_contains(m, "LLO\""), "queued key taps shorter than a frame all type",
	                     __FILE__, __LINE__);
	for (size_t i = 0; i < sizeof m->st.key_matrix; ++i)
	{
		released = released && m->st.key_matrix[i] == 0xFF;
	}
	(void)dd_test_expect(t, released, "queued key taps leave no key held", __FILE__, __LINE__);

	c64_machine_queue_key(m, 7, 6, true); /* Q, dropped before any exec can apply it */
	c64_machine_clear_keys(m);
	run_frames(m, 25);
	(void)dd_test_expect(t, !c64_test_screen_contains(m, "Q"), "clear_keys drops queued key changes", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

/* RESTORE pulses NMI. Alone, the KERNAL's handler just returns; with RUN/STOP held it warm-starts: the screen is cleared
   and the VIC set up again, so the black border the program asked for goes back to light blue. */
static void test_restore(dd_test* t)
{
	c64_machine* m = booted_machine(t, "boots for RESTORE test");
	if (m == NULL)
	{
		return;
	}
	c64_test_type_line(m, "POKE 53280,0");
	run_frames(m, 25);

	c64_machine_press_restore(m);
	run_frames(m, 25);
	(void)dd_test_expect(t, (*io(m, 0xD020) & 0x0F) == 0 && c64_test_screen_contains(m, "POKE"),
	                     "RESTORE alone leaves the program alone", __FILE__, __LINE__);

	c64_machine_queue_key(m, 7, 7, true); /* RUN/STOP, held as RESTORE goes down */
	c64_machine_press_restore(m);
	c64_machine_queue_key(m, 7, 7, false);
	run_frames(m, 25);
	(void)dd_test_expect(t,
	                     (*io(m, 0xD020) & 0x0F) == 14 && !c64_test_screen_contains(m, "POKE") &&
	                         c64_test_screen_contains(m, "READY."),
	                     "RUN/STOP+RESTORE warm-starts BASIC", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* keyboard.h's keys are where the KERNAL's tables have them: every character key_for_character knows, pressed at its
   positions, types itself. */
static void test_key_names(dd_test* t)
{
	static const uint32_t typed[] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',    'I',    'J',    'K', 'L', 'M',
	                                 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U',    'V',    'W',    'X', 'Y', 'Z',
	                                 '0', '1', '2', '3', '4', '5', '6', '7',    '8',    '9',    '+', '-', '*',
	                                 '/', '=', '@', ':', ';', ',', '.', 0x00A3, 0x2191, 0x2190, ' '};
	/* The screen codes, @, the pound sign and the two arrows among them. */
	static const char shown[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-*/=";
	static const char shown_rest[] = ":;,.\x1c\x1e\x1f ";
	c64_machine* m = booted_machine(t, "boots for the key-name test");
	bool named = true;
	bool found_all = false;
	c64_key q = C64_KEY_INST_DEL;
	c64_key bang = C64_KEY_INST_DEL;
	if (m == NULL)
	{
		return;
	}
	for (size_t i = 0; i < sizeof typed / sizeof typed[0]; ++i)
	{
		c64_key k = C64_KEY_INST_DEL;
		const bool found = c64_key_for_character(typed[i], &k);
		named = named && found;
		if (found)
		{
			c64_test_tap_keys(m, (c64_test_keys){&k, 1});
		}
	}
	(void)dd_test_expect(t, named, "key_for_character names a key for each unshifted character", __FILE__, __LINE__);
	{
		/* What the screen must hold: the text, the screen code of @ (0), then the rest. */
		const uint8_t* screen = m->st.RAM + C64_TEXT_VIDEO_MEM_OFFSET;
		const size_t first = sizeof shown - 1;
		const size_t rest = sizeof shown_rest - 1;
		for (size_t offset = 0; offset + first + 1 + rest <= 1000 && !found_all; ++offset)
		{
			bool match = true;
			for (size_t i = 0; i < first && match; ++i)
			{
				const char c = shown[i];
				const uint8_t code = c >= 'A' && c <= 'Z' ? (uint8_t)(c - 'A' + 1) : (uint8_t)c;
				match = (screen[offset + i] & 0x7F) == code;
			}
			match = match && (screen[offset + first] & 0x7F) == 0;
			for (size_t i = 0; i < rest && match; ++i)
			{
				match = (screen[offset + first + 1 + i] & 0x7F) == (uint8_t)shown_rest[i];
			}
			found_all = match;
		}
	}
	(void)dd_test_expect(t, found_all, "every named character key types itself through the matrix", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_key_for_character('q', &q) && q == C64_KEY_Q && !c64_key_for_character('!', &bang),
	                     "a letter is its key in either case, and a shifted character has none of its own", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

/* A key the C64 types with shift held presses the left shift with its own key, and a running program GETs each key's own
   code; RUN/STOP breaks into it. */
static void test_key_codes(dd_test* t)
{
	static const c64_key keys[] = {C64_KEY_F2,           C64_KEY_F4,          C64_KEY_F6,     C64_KEY_F8,
	                               C64_KEY_CURSOR_UP,    C64_KEY_CURSOR_LEFT, C64_KEY_INSERT, C64_KEY_F1,
	                               C64_KEY_F3,           C64_KEY_F5,          C64_KEY_F7,     C64_KEY_CURSOR_DOWN,
	                               C64_KEY_CURSOR_RIGHT, C64_KEY_INST_DEL,    C64_KEY_RETURN, C64_KEY_CLR_HOME};
	static const c64_key shift_a[] = {C64_KEY_RIGHT_SHIFT, C64_KEY_A};
	static const c64_key ctrl_1[] = {C64_KEY_CTRL, C64_KEY_DIGIT_1};
	static const c64_key commodore_1[] = {C64_KEY_COMMODORE, C64_KEY_DIGIT_1};
	static const c64_key run_stop[] = {C64_KEY_RUN_STOP};
	c64_machine* m = booted_machine(t, "boots for the key-code test");
	if (m == NULL)
	{
		return;
	}
	c64_test_type_line(m, "10 GET A$:IF A$=\"\" THEN 10");
	c64_test_type_line(m, "20 PRINT ASC(A$);:GOTO 10");
	c64_test_type_line(m, "RUN");
	c64_machine_exec(m, 1000000);
	for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i)
	{
		c64_test_tap_keys(m, (c64_test_keys){&keys[i], 1});
	}
	c64_test_tap_keys(m, (c64_test_keys){shift_a, sizeof shift_a / sizeof shift_a[0]});
	c64_test_tap_keys(m, (c64_test_keys){ctrl_1, sizeof ctrl_1 / sizeof ctrl_1[0]});
	c64_test_tap_keys(m, (c64_test_keys){commodore_1, sizeof commodore_1 / sizeof commodore_1[0]});
	(void)dd_test_expect(t,
	                     c64_test_screen_contains(m, " 137  138  139  140  145  157  148  133  134  135  136  17  29  "
	                                                 "20  13  19  193  144  129 "),
	                     "each key reaches a running program as its own code", __FILE__, __LINE__);
	c64_test_tap_keys(m, (c64_test_keys){run_stop, sizeof run_stop / sizeof run_stop[0]});
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "BREAK IN", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "RUN/STOP breaks into BASIC", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* Booted with a picture, the VIC-II draws a real one: the border round the background screen, with text on it. */
static void test_picture(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	bool has_background = false;
	bool has_text = false;
	uint32_t border;
	uint32_t background;
	bool booted;
	if (m == NULL)
	{
		return;
	}
	booted = c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT);
	c64_machine_exec(m, 60000); /* a couple of frames drawn */
	(void)dd_test_expect(t, booted, "boots with video rendering enabled", __FILE__, __LINE__);
	border = c64_palette[*io(m, 0xD020) & 0x0F];
	background = c64_palette[*io(m, 0xD021) & 0x0F];
	for (int32_t y = C64_TEST_BORDER_Y; y < C64_TEST_BORDER_Y + 200; ++y)
	{
		for (int32_t x = C64_TEST_BORDER_X; x < C64_TEST_BORDER_X + 320; ++x)
		{
			if (c64_test_pixel(&pic, x, y) == background)
			{
				has_background = true;
			}
			else
			{
				has_text = true;
			}
		}
	}
	(void)dd_test_expect(t, c64_test_pixel(&pic, 0, 0) == border, "renders the border colour", __FILE__, __LINE__);
	(void)dd_test_expect(t, has_background, "renders the screen background", __FILE__, __LINE__);
	(void)dd_test_expect(t, has_text, "renders text pixels over the background", __FILE__, __LINE__);
	c64_test_free_drawing(t, m, &pic);
}

/* With no picture nothing is drawn, and a picture that does not fit is refused. */
static void test_picture_refused(dd_test* t)
{
	c64_test_picture pic;
	c64_machine* m = c64_test_drawing_machine(t, &pic);
	dd_image_slice small;
	dd_image_slice none;
	if (m == NULL)
	{
		return;
	}
	small = pic.slice;
	small.width = C64_FRAME_WIDTH - 1;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_machine_set_picture(m, small));
	small = pic.slice;
	small.format = DD_PIXEL_BGRA8;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_machine_set_picture(m, small));
	small = pic.slice;
	small.stride = 4 * C64_FRAME_WIDTH - 4;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_machine_set_picture(m, small));

	memset(&none, 0, sizeof none);
	DD_EXPECT_OK(t, c64_machine_set_picture(m, none));
	memset(pic.pixels, 0xAB, (size_t)C64_FRAME_WIDTH * C64_FRAME_HEIGHT * sizeof(uint32_t));
	c64_machine_exec(m, 3 * FRAME);
	DD_EXPECT_EQ_U64(t, 0xABABABABu, c64_test_pixel(&pic, 0, 0));
	c64_test_free_drawing(t, m, &pic);
}

/* The collision registers clear when read; a stale collision otherwise persists every frame, and games such as Pitfall
   think the player keeps colliding. */
static void test_collisions_clear_on_read(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	uint8_t ss_first;
	uint8_t ss_again;
	uint8_t sb_first;
	uint8_t sb_again;
	if (m == NULL)
	{
		return;
	}
	*io(m, 0xD01E) = 0x03;
	*io(m, 0xD01F) = 0x81;
	ss_first = c64_state_ram_read(&m->st, 0xD01E);
	ss_again = c64_state_ram_read(&m->st, 0xD01E);
	sb_first = c64_state_ram_read(&m->st, 0xD01F);
	sb_again = c64_state_ram_read(&m->st, 0xD01F);
	(void)dd_test_expect(t, ss_first == 0x03 && ss_again == 0x00, "sprite-sprite collision clears on read", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, sb_first == 0x81 && sb_again == 0x00, "sprite-background collision clears on read",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_load_prg(dd_test* t)
{
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	c64_machine* m = booted_machine(t, "boots before loading PRG");
	if (m == NULL)
	{
		return;
	}
	(void)dd_test_expect(t, c64_machine_load_prg(m, prg) == DD_OK, "loads example.prg", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "HELLO WORLD", C64_TEST_COMMAND_CYCLE_LIMIT),
	                     "runs example.prg", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* check_prg is load_prg's own acceptance test, so a host can refuse a file before it resets the machine to load it. */
static void test_check_prg(dd_test* t)
{
	static const uint8_t address_only[] = {0x01, 0x08};
	static const uint8_t fits_exactly[] = {0xFF, 0xFF, 0x60};
	static const uint8_t runs_past_end[] = {0xFF, 0xFF, 0x60, 0x60};
	const dd_view_u8 prg = dd_test_fixture(t, "example.prg");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	(void)dd_test_expect(t, c64_check_prg(prg) == DD_OK, "check_prg accepts example.prg", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_check_prg(dd_view_u8_make(address_only, sizeof address_only)) == DD_TRUNCATED,
	                     "check_prg rejects a load address with no data as truncated", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_check_prg(dd_view_u8_make(fits_exactly, sizeof fits_exactly)) == DD_OK &&
	                         c64_check_prg(dd_view_u8_make(runs_past_end, sizeof runs_past_end)) == DD_MALFORMED,
	                     "check_prg rejects only a program that runs past $FFFF, as malformed", __FILE__, __LINE__);
	(void)dd_test_expect(t,
	                     c64_machine_load_prg(m, dd_view_u8_make(runs_past_end, sizeof runs_past_end)) == DD_MALFORMED,
	                     "load_prg rejects what check_prg rejects, for the same reason", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_crt_fixtures(dd_test* t)
{
	static const char* const names[] = {"gng_bl.crt", "pitfall.crt", "river_raid.crt"};
	for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
	{
		const c64_test_crt info = c64_test_inspect_crt(dd_test_fixture(t, names[i]));
		char what[96];
		(void)snprintf(what, sizeof what, "parses CRT fixture: %s", names[i]);
		(void)dd_test_expect(t, info.valid, what, __FILE__, __LINE__);
		if (info.valid)
		{
			(void)snprintf(what, sizeof what, "%s: type=%" PRIu32 ", chips=%zu, ROM bytes=%zu", names[i],
			               (uint32_t)info.hardware_type, info.chip_count, info.rom_size);
			dd_test_note(t, what);
		}
	}
}

static uint32_t crt_be32(dd_view_u8 crt, size_t at)
{
	return (uint32_t)crt.p[at] << 24 | (uint32_t)crt.p[at + 1] << 16 | (uint32_t)crt.p[at + 2] << 8 | crt.p[at + 3];
}

/* The normal - type 0 - cartridges, loaded into a machine, show their ROM in the CPU's address space. */
static void test_cartridges_map(dd_test* t)
{
	static const char* const names[] = {"pitfall.crt", "river_raid.crt"};
	for (size_t n = 0; n < sizeof names / sizeof names[0]; ++n)
	{
		const dd_view_u8 crt = dd_test_fixture(t, names[n]);
		c64_machine* m = c64_test_machine(t);
		char what[96];
		bool loaded;
		if (m == NULL || crt.len < 0x40)
		{
			c64_test_free(t, m);
			return;
		}
		loaded = c64_machine_load_crt(m, crt) == DD_OK;
		(void)snprintf(what, sizeof what, "loads cartridge into machine: %s", names[n]);
		(void)dd_test_expect(t, loaded, what, __FILE__, __LINE__);
		if (loaded)
		{
			const uint32_t header_len = crt_be32(crt, 0x10);
			const uint16_t load_addr = (uint16_t)((uint32_t)crt.p[header_len + 12] << 8 | crt.p[header_len + 13]);
			const uint8_t* rom = crt.p + header_len + 16;
			bool maps = true;
			for (uint16_t i = 0; i < 16 && maps; ++i)
			{
				maps = c64_state_ram_read(&m->st, (uint16_t)(load_addr + i)) == rom[i];
			}
			(void)snprintf(what, sizeof what, "maps cartridge ROM into memory: %s", names[n]);
			(void)dd_test_expect(t, maps, what, __FILE__, __LINE__);
		}
		c64_test_free(t, m);
	}
}

/* The PLA shows cartridge ROM only while the processor port asks for ROM, so a cartridge reaches the RAM underneath
   itself by writing $34 to $01. */
static void test_cartridge_banked_out(dd_test* t)
{
	const dd_view_u8 crt = dd_test_fixture(t, "pitfall.crt");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	if (DD_EXPECT_OK(t, c64_machine_load_crt(m, crt)))
	{
		const uint8_t rom_byte = c64_state_ram_read(&m->st, 0x8000);
		uint8_t ram_byte;
		c64_state_ram_write(&m->st, 0x8000, (uint8_t)(rom_byte ^ 0xFF));
		c64_state_ram_write(&m->st, 0x0000, 0x2F); /* the port's lines are outputs, as the KERNAL's IOINIT sets them */
		c64_state_ram_write(&m->st, 0x0001, 0x34); /* all RAM: no BASIC, KERNAL or ROML */
		ram_byte = c64_state_ram_read(&m->st, 0x8000);
		c64_state_ram_write(&m->st, 0x0001, 0x37);
		(void)dd_test_expect(t, ram_byte == (uint8_t)(rom_byte ^ 0xFF),
		                     "banking cartridge ROM out reveals the RAM underneath", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_state_ram_read(&m->st, 0x8000) == rom_byte,
		                     "banking cartridge ROM back in restores it", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
}

/* A malformed image is refused without side effects: the inserted cartridge stays mapped, and the program running from
   it keeps running. */
static void test_cartridge_refused(dd_test* t)
{
	const dd_view_u8 crt = dd_test_fixture(t, "pitfall.crt");
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	if (DD_EXPECT_OK(t, c64_machine_load_crt(m, crt)))
	{
		const uint8_t rom_byte = c64_state_ram_read(&m->st, 0x8000);
		const uint16_t pc = m->st.cpu.pc;
		const dd_view_u8 truncated = dd_view_u8_make(crt.p, 0x40); /* a valid header, but no CHIP packets */
		(void)dd_test_expect(t, c64_machine_load_crt(m, truncated) == DD_TRUNCATED,
		                     "a CRT with no ROM is rejected as truncated", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_state_ram_read(&m->st, 0x8000) == rom_byte && m->st.cpu.pc == pc,
		                     "a rejected CRT leaves the inserted cartridge running", __FILE__, __LINE__);
	}
	c64_test_free(t, m);
}

/* A 4K Ultimax cartridge at $F000 repeats through $E000-$FFFF, where its reset vector comes from; the VIC sees its top 4K
   at $3000. */
static void test_ultimax(dd_test* t)
{
	static const uint8_t chip[16] = {'C', 'H', 'I', 'P', 0, 0, 0x10, 0x10, 0, 0, 0, 0, 0xF0, 0x00, 0x10, 0x00};
	c64_test_bytes crt = c64_test_bytes_alloc(t, 0x40 + 16 + 0x1000);
	c64_machine* m;
	uint8_t* rom;
	uint8_t vic_byte = 0;
	bool loaded;
	if (crt.p == NULL)
	{
		return;
	}
	memcpy(crt.p, "C64 CARTRIDGE   ", 16);
	crt.p[0x13] = 0x40; /* the header's length */
	crt.p[0x14] = 0x01; /* version 1.0 */
	crt.p[0x18] = 1;    /* /EXROM high */
	crt.p[0x19] = 0;    /* /GAME low: Ultimax */
	memcpy(crt.p + 0x40, chip, sizeof chip);
	rom = crt.p + 0x50;
	memset(rom, 0xEA, 0x1000);
	rom[0x0000] = 0x4C;
	rom[0x0001] = 0x00;
	rom[0x0002] = 0xF0; /* JMP $F000 */
	rom[0x0FFC] = 0x00;
	rom[0x0FFD] = 0xF0; /* the reset vector, $F000 */
	rom[0x0123] = 0x5A;

	m = c64_test_machine(t);
	if (m != NULL)
	{
		loaded = c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK;
		(void)dd_test_expect(t, loaded && m->st.cpu.pc == 0xF000, "a 4K Ultimax cartridge supplies the reset vector",
		                     __FILE__, __LINE__);
		(void)dd_test_expect(t,
		                     c64_state_ram_read(&m->st, 0xE123) == 0x5A && c64_state_ram_read(&m->st, 0xF123) == 0x5A,
		                     "a 4K Ultimax ROM repeats through $E000-$FFFF", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_cart_vic_read(&m->st, 0x3123, &vic_byte) && vic_byte == 0x5A,
		                     "the VIC sees an Ultimax cartridge's ROM at $3000", __FILE__, __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

typedef struct test_chip
{
	uint16_t bank;
	uint16_t load;
	uint16_t size;
	uint8_t fill;
} test_chip;

/* A CRT of the hardware type and lines given, its chips each filled with a byte of their own, so a read says which chip
   is mapped. */
static c64_test_bytes make_crt(dd_test* t, uint16_t type, uint8_t exrom, uint8_t game, const test_chip* chips,
                               size_t count)
{
	size_t size = 0x40;
	size_t at = 0x40;
	c64_test_bytes crt;
	for (size_t i = 0; i < count; ++i)
	{
		size += 16u + chips[i].size;
	}
	crt = c64_test_bytes_alloc(t, size);
	if (crt.p == NULL)
	{
		return crt;
	}
	memcpy(crt.p, "C64 CARTRIDGE   ", 16);
	crt.p[0x13] = 0x40;
	crt.p[0x14] = 0x01;
	crt.p[0x16] = (uint8_t)(type >> 8);
	crt.p[0x17] = (uint8_t)(type & 0xFF);
	crt.p[0x18] = exrom;
	crt.p[0x19] = game;
	for (size_t i = 0; i < count; ++i)
	{
		const uint32_t total = 0x10u + chips[i].size;
		uint8_t* header = crt.p + at;
		c64_test_put_text(dd_slice_u8_make(crt.p, crt.len), at, "CHIP");
		header[4] = (uint8_t)(total >> 24);
		header[5] = (uint8_t)(total >> 16);
		header[6] = (uint8_t)(total >> 8);
		header[7] = (uint8_t)total;
		header[10] = (uint8_t)(chips[i].bank >> 8);
		header[11] = (uint8_t)(chips[i].bank & 0xFF);
		header[12] = (uint8_t)(chips[i].load >> 8);
		header[13] = (uint8_t)(chips[i].load & 0xFF);
		header[14] = (uint8_t)(chips[i].size >> 8);
		header[15] = (uint8_t)(chips[i].size & 0xFF);
		memset(header + 16, chips[i].fill, chips[i].size);
		at += total;
	}
	return crt;
}

static uint8_t basic_first(void)
{
	return c64_roms_builtin().basic.p[0];
}

/* EasyFlash boots in Ultimax mode from ROMH; $DE02 then sets /EXROM from bit 1, and /GAME from bit 0 while bit 2 is set,
   the boot jumper's low otherwise. $DE00 picks the bank, and 256 bytes of RAM sit at $DF00. */
static void test_easyflash(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x10},
	                                  {0, 0xA000, 0x2000, 0x20},
	                                  {1, 0x8000, 0x2000, 0x11},
	                                  {1, 0xA000, 0x2000, 0x21}};
	c64_test_bytes crt = make_crt(t, 32, 1, 0, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	c64_machine_state* s;
	if (m != NULL)
	{
		s = &m->st;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(s, 0xE000) == 0x20,
		                     "EasyFlash boots in Ultimax mode, from ROMH", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE02, 0x07);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x10 && c64_state_ram_read(s, 0xA000) == 0x20,
		                     "EasyFlash's $DE02 = 7 selects 16K mode", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE00, 0x01);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x11 && c64_state_ram_read(s, 0xA000) == 0x21,
		                     "EasyFlash's $DE00 switches both chips to another bank", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE02, 0x06);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x11 && c64_state_ram_read(s, 0xA000) == basic_first(),
		                     "EasyFlash's $DE02 = 6 releases /GAME: 8K mode", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE02, 0x00);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0xE000) == 0x21,
		                     "without bit 2 the boot jumper holds /GAME low: Ultimax again", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDF05, 0x77);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0xDF05) == 0x77, "EasyFlash's RAM at $DF00 keeps what is written",
		                     __FILE__, __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* Simons' BASIC: reading IO1 turns ROMH off, 8K, and writing it turns it on. */
static void test_simons_basic(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x30}, {0, 0xA000, 0x2000, 0x31}};
	c64_test_bytes crt = make_crt(t, 4, 0, 0, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	c64_machine_state* s;
	if (m != NULL)
	{
		s = &m->st;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(s, 0xA000) == 0x31,
		                     "Simons' BASIC starts in 16K mode", __FILE__, __LINE__);
		(void)c64_state_ram_read(s, 0xDE00);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x30 && c64_state_ram_read(s, 0xA000) == basic_first(),
		                     "reading IO1 drops Simons' BASIC to 8K, showing BASIC", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE00, 0);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0xA000) == 0x31, "writing IO1 brings its ROMH back", __FILE__,
		                     __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* Westermann: reading IO2 drops the cartridge from 16K to 8K. */
static void test_westermann(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x40}, {0, 0xA000, 0x2000, 0x41}};
	c64_test_bytes crt = make_crt(t, 11, 0, 0, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	c64_machine_state* s;
	if (m != NULL)
	{
		s = &m->st;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(s, 0xA000) == 0x41,
		                     "a Westermann cartridge starts in 16K mode", __FILE__, __LINE__);
		(void)c64_state_ram_read(s, 0xDF00);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x40 && c64_state_ram_read(s, 0xA000) == basic_first(),
		                     "reading IO2 drops it to 8K", __FILE__, __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* Zaxxon: a 4K ROML repeated through $8000-$9FFF; reading its upper copy selects ROMH's second bank, its lower copy the
   first. */
static void test_zaxxon(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x1000, 0x50}, {0, 0xA000, 0x2000, 0x60}, {1, 0xA000, 0x2000, 0x61}};
	c64_test_bytes crt = make_crt(t, 18, 0, 0, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	c64_machine_state* s;
	if (m != NULL)
	{
		s = &m->st;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(s, 0xA000) == 0x60,
		                     "Zaxxon starts on its first ROMH bank", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x9000) == 0x50 && c64_state_ram_read(s, 0xA000) == 0x61,
		                     "reading ROML's upper 4K selects the second ROMH bank", __FILE__, __LINE__);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x50 && c64_state_ram_read(s, 0xA000) == 0x60,
		                     "reading its lower 4K selects the first again", __FILE__, __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* RGCD: $DE00 bits 0-2 pick an 8K bank; bit 3 switches the cartridge off. */
static void test_rgcd(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x70}, {1, 0x8000, 0x2000, 0x71}};
	c64_test_bytes crt = make_crt(t, 57, 0, 1, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	c64_machine_state* s;
	if (m != NULL)
	{
		uint8_t off;
		s = &m->st;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(s, 0x8000) == 0x70,
		                     "an RGCD cartridge starts on bank 0", __FILE__, __LINE__);
		c64_state_ram_write(s, 0xDE00, 0x01);
		(void)dd_test_expect(t, c64_state_ram_read(s, 0x8000) == 0x71, "RGCD's $DE00 picks another bank", __FILE__,
		                     __LINE__);
		c64_state_ram_write(s, 0xDE00, 0x08);
		off = c64_state_ram_read(s, 0x8000);
		(void)dd_test_expect(t, off != 0x70 && off != 0x71, "RGCD's bit 3 switches the cartridge off", __FILE__,
		                     __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* A CRT header's line bytes are levels: any byte but 0 holds the line high, as VICE reads them, so /GAME = 2 with /EXROM
   low is an 8K cartridge. */
static void test_crt_line_levels(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x80}};
	c64_test_bytes crt = make_crt(t, 0, 0, 2, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	if (m != NULL)
	{
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(&m->st, 0x8000) == 0x80 && m->st.cart.game == 1,
		                     "a CRT whose /GAME byte is 2 loads as 8K, its ROM mapped", __FILE__, __LINE__);
		c64_test_free(t, m);
	}
	c64_test_bytes_free(t, &crt);
}

/* A reset leaves the processor port's lines inputs, pulled high: a program that starts there and writes $01 before $00
   keeps the ROMs and the I/O until it makes them outputs. */
static void test_port_at_reset(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	uint8_t inputs;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->RAM[0xE000] = (uint8_t)~c64_roms_builtin().kernal.p[0];
	c64_state_ram_write(s, 0x0001, 0x34);
	inputs = c64_state_ram_read(s, 0xE000);
	c64_state_ram_write(s, 0x0000, 0x2F);
	(void)dd_test_expect(t, inputs == c64_roms_builtin().kernal.p[0] && c64_state_ram_read(s, 0xE000) == s->RAM[0xE000],
	                     "after a reset $01 banks nothing out until $00 makes its lines outputs", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* CRTs whose stated lengths are wrong in the ways real ones are: what the file holds says what they mean. */
static void test_crt_wrong_lengths(dd_test* t)
{
	static const test_chip chips[] = {{0, 0x8000, 0x2000, 0x80}};
	static const struct
	{
		size_t at;
		uint8_t value;
		uint8_t rom_size_high;
		const char* what;
	} wrong[] = {
		{0x13, 0x20, 0x20, "a header said to be $20 long is $40, as all are"},
		{0x40 + 6, 0x40, 0x40, "an 8K chip said to be 16K is the 8K there is"},
		{0x40 + 6, 0x40, 0x20, "and so is one in a 16K packet"},
		{0x40 + 6, 0x10, 0x20, "a last packet said to be shorter than its chip holds the chip"},
	};
	c64_test_bytes crt = make_crt(t, 0, 0, 1, chips, sizeof chips / sizeof chips[0]);
	c64_machine* m = crt.p != NULL ? c64_test_machine(t) : NULL;
	for (size_t i = 0; m != NULL && i < sizeof wrong / sizeof wrong[0]; ++i)
	{
		const uint8_t kept = crt.p[wrong[i].at];
		crt.p[wrong[i].at] = wrong[i].value;
		crt.p[0x40 + 14] = wrong[i].rom_size_high;
		(void)dd_test_expect(t,
		                     c64_machine_load_crt(m, c64_test_bytes_view(crt)) == DD_OK &&
		                         c64_state_ram_read(&m->st, 0x9FFF) == 0x80,
		                     wrong[i].what, __FILE__, __LINE__);
		DD_EXPECT_STATUS(t, DD_TRUNCATED, c64_machine_load_crt(m, dd_view_u8_make(crt.p, crt.len - 1)));
		crt.p[wrong[i].at] = kept;
		crt.p[0x40 + 14] = 0x20;
	}
	c64_test_free(t, m);
	c64_test_bytes_free(t, &crt);
}

/* The RAM under $D000-$DFFF keeps what a program writes there without touching the chips. */
static void test_ram_under_io(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	uint8_t under;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	c64_state_ram_write(s, 0xD020, 0x05); /* a green border, I/O banked in */
	c64_state_ram_write(s, 0x0000, 0x2F); /* the port's lines are outputs, as the KERNAL's IOINIT sets them */
	c64_state_ram_write(s, 0x0001, 0x34); /* all RAM */
	c64_state_ram_write(s, 0xD020, 0xAA);
	c64_state_ram_write(s, 0xD800, 0x55);
	c64_state_ram_write(s, 0xDC0E, 0x01);
	under = c64_state_ram_read(s, 0xD020);
	c64_state_ram_write(s, 0x0001, 0x37); /* I/O back in */
	(void)dd_test_expect(t, under == 0xAA && s->RAM[0xD800] == 0x55, "RAM under I/O keeps what is written there",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, (c64_state_ram_read(s, 0xD020) & 0x0F) == 0x05 && !s->cia1.timer_a_running,
	                     "writes to the RAM under I/O leave the chips alone", __FILE__, __LINE__);
	c64_state_ram_write(s, 0xD800, 0x0C);
	(void)dd_test_expect(t, s->RAM[0xD800] == 0x55 && (c64_state_ram_read(s, 0xD800) & 0x0F) == 0x0C,
	                     "colour RAM is separate from the RAM beneath it", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* An IRQ raised from outside, as a host's 50 Hz tick raises one, is a source of its own: recomputing the line keeps it. */
static void test_external_irq(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	c64_cpu_clear_interrupt(&m->st.cpu);
	c64_machine_irq(m);
	(void)c64_state_read_cia1(&m->st, 0xDC0D); /* reading the ICR recomputes the IRQ line */
	(void)dd_test_expect(t, m->st.irq_pending, "an external IRQ survives a CIA register read", __FILE__, __LINE__);
	c64_machine_exec(m, 1);
	(void)dd_test_expect(t, !m->st.ext_irq && (m->st.cpu.status & C64_FLAG_INTERRUPT) != 0,
	                     "an external IRQ is taken once and then released", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* A machine placed in a block of the caller's: no trace and no profiler, so the block is the least a machine takes. */
static void test_instance_in_static_block(dd_test* t)
{
	static uint64_t block[1 << 18]; /* 2 MiB, aligned to 8 */
	c64_config config = c64_test_config();
	c64_machine* m = NULL;
	size_t size;
	config.trace_capacity = 0;
	config.profiler = false;
	size = c64_machine_size(&config);
	if (!dd_test_expect(t, size != 0 && size <= sizeof block, "a machine without a trace or profiler fits 2 MiB",
	                    __FILE__, __LINE__))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, c64_machine_init(dd_slice_u8_make((uint8_t*)block, size - 1), &config, &m));
	(void)DD_EXPECT(t, m == NULL);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 c64_machine_init(dd_slice_u8_make((uint8_t*)block + 4, size), &config, &m));
	if (DD_EXPECT_OK(t, c64_machine_init(dd_slice_u8_make((uint8_t*)block, size), &config, &m)))
	{
		(void)dd_test_expect(t, c64_test_run_until_screen_contains(m, "READY.", C64_TEST_BOOT_CYCLE_LIMIT),
		                     "a machine in the caller's block boots to READY", __FILE__, __LINE__);
		(void)DD_EXPECT(t, t->tally.live_count == 0);
	}
}

/* The configs a machine cannot be built for, and a machine from the allocator, refused and given back. */
static void test_instance_refusals(dd_test* t)
{
	static const uint8_t short_rom[100] = {0};
	c64_config config = c64_test_config();
	c64_config bad = config;
	c64_machine* m = NULL;
	bad.roms.kernal = dd_view_u8_make(short_rom, sizeof short_rom);
	DD_EXPECT_EQ_U64(t, 0, c64_machine_size(&bad));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, c64_machine_create(&bad, t->alloc, &m));
	bad = config;
	bad.roms.characters = dd_view_u8_make(NULL, 0);
	DD_EXPECT_EQ_U64(t, 0, c64_machine_size(&bad));
	bad = config;
	bad.trace_capacity = C64_TRACE_MAX_CAPACITY + 1;
	DD_EXPECT_EQ_U64(t, 0, c64_machine_size(&bad));
	(void)DD_EXPECT(t, c64_machine_size(&config) > c64_machine_size(&(c64_config){config.roms, 0, false}));
	c64_machine_destroy(NULL, t->alloc);
	DD_EXPECT_EQ_U64(t, 0, t->tally.live_count);
}

static dd_status create_and_destroy(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	const c64_config* config = (const c64_config*)ctx;
	c64_machine* m = NULL;
	const dd_status status = c64_machine_create(config, alloc, &m);
	(void)t;
	if (status == DD_OK)
	{
		c64_machine_exec(m, 1000);
		c64_machine_destroy(m, alloc);
	}
	return status;
}

/* A machine is one allocation, which a refusal leaves unmade. */
static void test_instance_create_refused(dd_test* t)
{
	c64_config config = c64_test_config();
	dd_test_refuse_each(t, create_and_destroy, &config);
}

static const dd_test_case cases[] = {
	{"instance_in_static_block", test_instance_in_static_block},
	{"instance_refusals", test_instance_refusals},
	{"instance_create_refused", test_instance_create_refused},
	{"boots_to_basic", test_boots_to_basic},
	{"function_key", test_function_key},
	{"keyboard_matrix", test_keyboard_matrix},
	{"queued_taps", test_queued_taps},
	{"restore", test_restore},
	{"key_names", test_key_names},
	{"key_codes", test_key_codes},
	{"picture", test_picture},
	{"picture_refused", test_picture_refused},
	{"collisions_clear_on_read", test_collisions_clear_on_read},
	{"load_prg", test_load_prg},
	{"check_prg", test_check_prg},
	{"crt_fixtures", test_crt_fixtures},
	{"cartridges_map", test_cartridges_map},
	{"cartridge_banked_out", test_cartridge_banked_out},
	{"cartridge_refused", test_cartridge_refused},
	{"ultimax", test_ultimax},
	{"easyflash", test_easyflash},
	{"simons_basic", test_simons_basic},
	{"westermann", test_westermann},
	{"zaxxon", test_zaxxon},
	{"rgcd", test_rgcd},
	{"crt_line_levels", test_crt_line_levels},
	{"port_at_reset", test_port_at_reset},
	{"crt_wrong_lengths", test_crt_wrong_lengths},
	{"ram_under_io", test_ram_under_io},
	{"external_irq", test_external_irq},
};

const dd_test_suite c64_machine_suite = {"machine", cases, sizeof cases / sizeof cases[0]};
