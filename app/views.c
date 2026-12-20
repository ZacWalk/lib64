/* lib64 by Zac Walker
 *
 * app8bit's views: the menu bar, the C64's screen with the debugger's overlay, the Simple panel, the Advanced
 * workbench and the message dialog. Each is a constant definition and a block in app8()'s state, with one callback;
 * the screen and the panel are canvases that draw the app's textures, the workbench native controls - its code and
 * traps as virtual lines, its memory a hex view, its chips tables. A canvas draws no text, so what the C64's own screen
 * does not show - the panel's lines, the overlay's labels - is drawn in the C64's character ROM.
 */

#include "app.h"

#include "libdesktop/draw/list.h"
#include "libdesktop/draw/textures.h"
#include "libdesktop/platform/data.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/time.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* The controls the app names, by view. */
enum
{
	MENU_BAR_ID = 1
};

enum
{
	SCREEN_CANVAS = 1
};

enum
{
	PANEL_CANVAS = 1
};

enum
{
	B_PAUSE = 1,
	B_STEP,
	B_OVER,
	B_OUT,
	B_FRAME,
	B_RELOAD,
	B_OVERLAYS,
	B_PILL,
	B_WHERE,
	B_REGS,
	B_BANK,
	B_HW,
	B_TABS,
	B_TAB_CODE,
	B_TAB_MEMORY,
	B_TAB_CHIPS,
	B_TAB_TRAPS,
	B_PAGES,
	B_SOURCE,
	B_DISASM,
	B_FOLLOW,
	B_CODE_HINT,
	B_CODE,
	B_ZP,
	B_STACK,
	B_SCREEN,
	B_CODE_JUMP,
	B_VIC,
	B_COLOUR,
	B_RAW,
	B_HEX,
	B_CHIPS,
	B_CHIPS_BOX,
	B_SPRITES_HEAD,
	B_SPRITES,
	B_VIC_HEAD,
	B_VIC1,
	B_VIC2,
	B_VIC3,
	B_COLOURS,
	B_SID_HEAD,
	B_CIA1,
	B_CIA2,
	B_VOICES,
	B_FILTER,
	B_TRACE,
	B_BRK,
	B_CLEAR,
	B_TRAPS
};

enum
{
	M_TEXT = 1,
	M_OK
};

/* The pages of the workbench's tabs, in the switch's order. */
enum
{
	PAGE_CODE,
	PAGE_MEMORY,
	PAGE_CHIPS,
	PAGE_TRAPS
};

enum
{
	SOURCE_WINDOW = 160, /* the source lines shown each side of the PC's, which keeps huge files instantaneous */
	DISASSEMBLY_LINES = 64,
	TRACE_SHOWN = 32,
	TRACE_CAPACITY = 256 /* the entries the Trace check records */
};

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

static bool same_string(dd_string a, dd_string b)
{
	return a.len == b.len && (a.len == 0 || memcmp(a.p, b.p, a.len) == 0);
}

/* ---- The definitions --------------------------------------------------------------------------------------------- */

static const ui_def menu_def[] = {
	{.kind = UI_ROW, .children = 1, .state = offsetof(app8_menu_view, row)},
	{.kind = UI_MENU_BAR, .id = MENU_BAR_ID, .grow = 1, .group = APP8_MENU_BAR, .state = offsetof(app8_menu_view, bar)},
};

static const ui_def screen_def[] = {
	{.kind = UI_COLUMN, .children = 1, .state = offsetof(app8_screen_view, root)},
	{.kind = UI_CANVAS,
     .id = SCREEN_CANVAS,
     .grow = 1,
     .state = offsetof(app8_screen_view, canvas),
     .text = DD_STR("C64 screen"),
     .flags = UI_FOCUSABLE | UI_DROP},
};

static const ui_def panel_def[] = {
	{.kind = UI_COLUMN, .children = 1, .state = offsetof(app8_panel_view, root)},
	{.kind = UI_CANVAS,
     .id = PANEL_CANVAS,
     .grow = 1,
     .state = offsetof(app8_panel_view, canvas),
     .text = DD_STR("Simple debugger")},
};

/* Debugger buttons act on a click without taking the keyboard from the C64. */
static const ui_def bench_def[] = {
	{.kind = UI_COLUMN, .children = 4, .gap = 4, .state = offsetof(app8_bench_view, root)},
	{.kind = UI_ROW,
     .children = 7,
     .pad = 6,
     .gap = 4,
     .align = UI_ALIGN_CENTRE,
     .state = offsetof(app8_bench_view, toolbar),
     .flags = UI_WRAP},
	{.kind = UI_BUTTON,
     .id = B_PAUSE,
     .state = offsetof(app8_bench_view, pause),
     .buffer = offsetof(app8_bench_view, pause_text),
     .capacity = sizeof(((app8_bench_view*)0)->pause_text),
     .command = APP8_CMD_PAUSE,
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_STEP,
     .state = offsetof(app8_bench_view, step),
     .text = DD_STR("Step"),
     .command = APP8_CMD_STEP_INTO,
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_OVER,
     .state = offsetof(app8_bench_view, over),
     .text = DD_STR("Over"),
     .command = APP8_CMD_STEP_OVER,
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_OUT,
     .state = offsetof(app8_bench_view, out),
     .text = DD_STR("Out"),
     .command = APP8_CMD_STEP_OUT,
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_FRAME,
     .state = offsetof(app8_bench_view, frame),
     .text = DD_STR("+Frame"),
     .command = APP8_CMD_STEP_FRAME,
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_RELOAD,
     .state = offsetof(app8_bench_view, reload),
     .text = DD_STR("Reload"),
     .command = APP8_CMD_RELOAD,
     .flags = UI_NO_FOCUS},
	{.kind = UI_CHECK,
     .id = B_OVERLAYS,
     .state = offsetof(app8_bench_view, overlays),
     .text = DD_STR("Overlays"),
     .flags = UI_NO_FOCUS},
	/* The telemetry card. */
	{.kind = UI_COLUMN,
     .children = 5,
     .pad = 8,
     .gap = 2,
     .state = offsetof(app8_bench_view, telemetry),
     .flags = UI_PANEL | UI_BORDER},
	{.kind = UI_LABEL,
     .id = B_PILL,
     .state = offsetof(app8_bench_view, pill),
     .buffer = offsetof(app8_bench_view, pill_text),
     .capacity = sizeof(((app8_bench_view*)0)->pill_text),
     .style = UI_TEXT_STRONG},
	{.kind = UI_LABEL,
     .id = B_WHERE,
     .state = offsetof(app8_bench_view, where),
     .buffer = offsetof(app8_bench_view, where_text),
     .capacity = sizeof(((app8_bench_view*)0)->where_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_REGS,
     .state = offsetof(app8_bench_view, regs),
     .buffer = offsetof(app8_bench_view, regs_text),
     .capacity = sizeof(((app8_bench_view*)0)->regs_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_BANK,
     .state = offsetof(app8_bench_view, bank),
     .buffer = offsetof(app8_bench_view, bank_text),
     .capacity = sizeof(((app8_bench_view*)0)->bank_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_HW,
     .state = offsetof(app8_bench_view, hw),
     .buffer = offsetof(app8_bench_view, hw_text),
     .capacity = sizeof(((app8_bench_view*)0)->hw_text),
     .style = UI_TEXT_CODE},
	/* The tabs, and the page each shows. */
	{.kind = UI_TABS, .id = B_TABS, .children = 4, .state = offsetof(app8_bench_view, tabs), .flags = UI_NO_FOCUS},
	{.kind = UI_LABEL, .id = B_TAB_CODE, .text = DD_STR("Code")},
	{.kind = UI_LABEL, .id = B_TAB_MEMORY, .text = DD_STR("Memory")},
	{.kind = UI_LABEL, .id = B_TAB_CHIPS, .text = DD_STR("Sprites & VIC")},
	{.kind = UI_LABEL, .id = B_TAB_TRAPS, .text = DD_STR("Traps & Trace")},
	{.kind = UI_SWITCH, .id = B_PAGES, .children = 4, .grow = 1, .state = offsetof(app8_bench_view, pages)},
	/* Code: the source, or the disassembly with its symbols. */
	{.kind = UI_COLUMN, .children = 2, .pad = 4, .gap = 4, .state = offsetof(app8_bench_view, code_page)},
	{.kind = UI_ROW, .children = 4, .gap = 4, .align = UI_ALIGN_CENTRE, .state = offsetof(app8_bench_view, code_bar)},
	{.kind = UI_BUTTON,
     .id = B_SOURCE,
     .state = offsetof(app8_bench_view, source),
     .text = DD_STR("Source"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_DISASM,
     .state = offsetof(app8_bench_view, disasm),
     .text = DD_STR("Disasm"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_FOLLOW,
     .state = offsetof(app8_bench_view, follow),
     .text = DD_STR("Follow PC"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_LABEL,
     .id = B_CODE_HINT,
     .state = offsetof(app8_bench_view, code_hint),
     .text = DD_STR("Double-click a line to toggle a breakpoint"),
     .style = UI_TEXT_MUTED},
	{.kind = UI_CODE,
     .id = B_CODE,
     .grow = 1,
     .state = offsetof(app8_bench_view, code),
     .buffer = offsetof(app8_bench_view, code_find),
     .capacity = sizeof(((app8_bench_view*)0)->code_find),
     .text = DD_STR("Code"),
     .flags = UI_READ_ONLY | UI_NO_FOCUS},
	/* Memory: the 64 KiB the CPU sees, I/O as the chips hold it, or the RAM beneath. */
	{.kind = UI_COLUMN, .children = 2, .pad = 4, .gap = 4, .state = offsetof(app8_bench_view, memory_page)},
	{.kind = UI_ROW,
     .children = 7,
     .gap = 4,
     .align = UI_ALIGN_CENTRE,
     .state = offsetof(app8_bench_view, memory_bar),
     .flags = UI_WRAP},
	{.kind = UI_BUTTON,
     .id = B_ZP,
     .state = offsetof(app8_bench_view, jump_zp),
     .text = DD_STR("ZP"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_STACK,
     .state = offsetof(app8_bench_view, jump_stack),
     .text = DD_STR("Stack"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_SCREEN,
     .state = offsetof(app8_bench_view, jump_screen),
     .text = DD_STR("Screen"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_CODE_JUMP,
     .state = offsetof(app8_bench_view, jump_code),
     .text = DD_STR("Code"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_VIC,
     .state = offsetof(app8_bench_view, jump_vic),
     .text = DD_STR("VIC"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_COLOUR,
     .state = offsetof(app8_bench_view, jump_colour),
     .text = DD_STR("Color"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_CHECK,
     .id = B_RAW,
     .state = offsetof(app8_bench_view, raw),
     .text = DD_STR("Raw RAM"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_HEX,
     .id = B_HEX,
     .grow = 1,
     .state = offsetof(app8_bench_view, hex),
     .text = DD_STR("Memory"),
     .flags = UI_READ_ONLY | UI_NO_FOCUS},
	/* The chips: the sprites, the VIC-II's registers and colours, the CIAs' timers and the SID's voices. */
	{.kind = UI_SCROLL, .id = B_CHIPS, .children = 1, .state = offsetof(app8_bench_view, chips_page)},
	{.kind = UI_COLUMN,
     .id = B_CHIPS_BOX,
     .children = 12,
     .pad = 6,
     .gap = 4,
     .state = offsetof(app8_bench_view, chips)},
	{.kind = UI_LABEL,
     .id = B_SPRITES_HEAD,
     .state = offsetof(app8_bench_view, sprites_head),
     .text = DD_STR("HARDWARE SPRITES (0-7)"),
     .style = UI_TEXT_STRONG},
	{.kind = UI_TABLE,
     .id = B_SPRITES,
     .height = 236,
     .state = offsetof(app8_bench_view, sprites),
     .text = DD_STR("Sprites"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_LABEL,
     .id = B_VIC_HEAD,
     .state = offsetof(app8_bench_view, vic_head),
     .text = DD_STR("VIC-II"),
     .style = UI_TEXT_STRONG},
	{.kind = UI_LABEL,
     .id = B_VIC1,
     .state = offsetof(app8_bench_view, vic1),
     .buffer = offsetof(app8_bench_view, vic1_text),
     .capacity = sizeof(((app8_bench_view*)0)->vic1_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_VIC2,
     .state = offsetof(app8_bench_view, vic2),
     .buffer = offsetof(app8_bench_view, vic2_text),
     .capacity = sizeof(((app8_bench_view*)0)->vic2_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_VIC3,
     .state = offsetof(app8_bench_view, vic3),
     .buffer = offsetof(app8_bench_view, vic3_text),
     .capacity = sizeof(((app8_bench_view*)0)->vic3_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_TABLE,
     .id = B_COLOURS,
     .height = 212,
     .state = offsetof(app8_bench_view, colours),
     .text = DD_STR("Colours"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_LABEL,
     .id = B_SID_HEAD,
     .state = offsetof(app8_bench_view, sid_head),
     .buffer = offsetof(app8_bench_view, sid_head_text),
     .capacity = sizeof(((app8_bench_view*)0)->sid_head_text),
     .style = UI_TEXT_STRONG},
	{.kind = UI_LABEL,
     .id = B_CIA1,
     .state = offsetof(app8_bench_view, cia1),
     .buffer = offsetof(app8_bench_view, cia1_text),
     .capacity = sizeof(((app8_bench_view*)0)->cia1_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_LABEL,
     .id = B_CIA2,
     .state = offsetof(app8_bench_view, cia2),
     .buffer = offsetof(app8_bench_view, cia2_text),
     .capacity = sizeof(((app8_bench_view*)0)->cia2_text),
     .style = UI_TEXT_CODE},
	{.kind = UI_TABLE,
     .id = B_VOICES,
     .height = 116,
     .state = offsetof(app8_bench_view, voices),
     .text = DD_STR("SID voices"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_LABEL,
     .id = B_FILTER,
     .state = offsetof(app8_bench_view, filter),
     .buffer = offsetof(app8_bench_view, filter_text),
     .capacity = sizeof(((app8_bench_view*)0)->filter_text),
     .style = UI_TEXT_CODE},
	/* Traps: breakpoints, watchpoints, the call stack and the trace. */
	{.kind = UI_COLUMN, .children = 2, .pad = 4, .gap = 4, .state = offsetof(app8_bench_view, traps_page)},
	{.kind = UI_ROW, .children = 3, .gap = 6, .align = UI_ALIGN_CENTRE, .state = offsetof(app8_bench_view, traps_bar)},
	{.kind = UI_CHECK,
     .id = B_TRACE,
     .state = offsetof(app8_bench_view, trace),
     .text = DD_STR("Trace"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_CHECK,
     .id = B_BRK,
     .state = offsetof(app8_bench_view, brk),
     .text = DD_STR("Break on BRK"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_BUTTON,
     .id = B_CLEAR,
     .state = offsetof(app8_bench_view, clear),
     .text = DD_STR("Clear Traps"),
     .flags = UI_NO_FOCUS},
	{.kind = UI_CODE,
     .id = B_TRAPS,
     .grow = 1,
     .state = offsetof(app8_bench_view, traps),
     .buffer = offsetof(app8_bench_view, traps_find),
     .capacity = sizeof(((app8_bench_view*)0)->traps_find),
     .text = DD_STR("Traps"),
     .flags = UI_READ_ONLY | UI_NO_FOCUS},
};

static const ui_def message_def[] = {
	{.kind = UI_COLUMN, .children = 2, .pad = 16, .gap = 12, .state = offsetof(app8_message_view, root)},
	{.kind = UI_LABEL,
     .id = M_TEXT,
     .state = offsetof(app8_message_view, text),
     .buffer = offsetof(app8_message_view, text_buf),
     .capacity = sizeof(((app8_message_view*)0)->text_buf),
     .flags = UI_WRAP | UI_SELECTABLE},
	{.kind = UI_ROW, .children = 1, .align = UI_JUSTIFY_END, .state = offsetof(app8_message_view, buttons)},
	{.kind = UI_BUTTON,
     .id = M_OK,
     .width = 88,
     .state = offsetof(app8_message_view, ok),
     .text = DD_STR("OK"),
     .flags = UI_PRIMARY | UI_CANCEL},
};

/* The menu bar above, the debugger's panel at the right - one of two, each with its splitter - and the screen in what
   is left. */
static const ui_slot window_slots[] = {
	{.slot = APP8_SLOT_MENU, .dock = UI_TOP},
	{.slot = APP8_SLOT_SIMPLE, .dock = UI_RIGHT, .split = {APP8_SIMPLE_DEFAULT, APP8_SIMPLE_MIN, 0, 0}, .hidden = 1},
	{.slot = APP8_SLOT_ADVANCED,
     .dock = UI_RIGHT,
     .split = {APP8_ADVANCED_DEFAULT, APP8_ADVANCED_MIN, 0, 0},
     .hidden = 1},
	{.slot = APP8_SLOT_SCREEN, .dock = UI_FILL},
};

/* The chips' tables: a record each, its text written by the refresh. */
static const ui_field sprite_fields[] = {
	{.use = UI_USE_KEY, .type = UI_TYPE_U64, .at = offsetof(app8_sprite_row, key)},
	{.use = UI_USE_STATE, .type = UI_TYPE_U8, .at = offsetof(app8_sprite_row, state)},
	{.use = UI_USE_TITLE,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, index),
     .text = DD_STR("#"),
     .width = 32,
     .size = 4},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, enabled),
     .text = DD_STR("EN"),
     .width = 40,
     .size = 4},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, x),
     .text = DD_STR("X"),
     .width = 44,
     .flags = UI_FIELD_RIGHT,
     .size = 6},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, y),
     .text = DD_STR("Y"),
     .width = 44,
     .flags = UI_FIELD_RIGHT,
     .size = 6},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, pointer),
     .text = DD_STR("PTR"),
     .width = 48,
     .size = 6},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, address),
     .text = DD_STR("ADDR"),
     .width = 60,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, colour),
     .text = DD_STR("COL"),
     .width = 104,
     .size = 16},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, flags),
     .text = DD_STR("FLAGS"),
     .width = 100,
     .size = 16},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_sprite_row, hits),
     .text = DD_STR("HIT"),
     .width = 40,
     .size = 4},
};

static const ui_field colour_fields[] = {
	{.use = UI_USE_KEY, .type = UI_TYPE_U64, .at = offsetof(app8_colour_row, key)},
	{.use = UI_USE_STATE, .type = UI_TYPE_U8, .at = offsetof(app8_colour_row, state)},
	{.use = UI_USE_TITLE,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_colour_row, tag),
     .text = DD_STR("Register"),
     .width = 80,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_colour_row, value),
     .text = DD_STR("Colour"),
     .width = 160,
     .size = 24},
};

static const ui_field voice_fields[] = {
	{.use = UI_USE_KEY, .type = UI_TYPE_U64, .at = offsetof(app8_voice_row, key)},
	{.use = UI_USE_STATE, .type = UI_TYPE_U8, .at = offsetof(app8_voice_row, state)},
	{.use = UI_USE_TITLE,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_voice_row, voice),
     .text = DD_STR("Voice"),
     .width = 52,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_voice_row, frequency),
     .text = DD_STR("F"),
     .width = 56,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_voice_row, wave),
     .text = DD_STR("W"),
     .width = 44,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_voice_row, adsr),
     .text = DD_STR("AD/SR"),
     .width = 80,
     .size = 16},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_CHARS,
     .at = offsetof(app8_voice_row, envelope_text),
     .text = DD_STR("E"),
     .width = 44,
     .size = 8},
	{.use = UI_USE_COLUMN,
     .type = UI_TYPE_F64,
     .at = offsetof(app8_voice_row, level),
     .text = DD_STR("Level"),
     .width = 90,
     .flags = UI_FIELD_BAR},
};

static const char* const colour_names[16] = {"black",  "white",       "red",        "cyan",
                                             "purple", "green",       "blue",       "yellow",
                                             "orange", "brown",       "light red",  "dark grey",
                                             "grey",   "light green", "light blue", "light grey"};

/* ---- Drawing in the character ROM -------------------------------------------------------------------------------- */

/* The screen code of an ASCII character in the ROM's upper-case set. */
static uint8_t screen_code(char c)
{
	const uint8_t value = (uint8_t)c;
	if (value >= 0x60 && value < 0x80)
	{
		return (uint8_t)(value - 0x60);
	}
	if (value >= 0x40 && value < 0x60)
	{
		return (uint8_t)(value - 0x40);
	}
	if (value >= 0x20 && value < 0x40)
	{
		return value;
	}
	return 0x20;
}

/* A character's eight rows of eight pixels, in colour where its bits are set, into pixels stride wide. */
static void glyph(uint32_t* pixels, int32_t stride, int32_t rows, int32_t x, int32_t y, char c, uint32_t colour)
{
	const dd_view_u8 rom = app8()->roms.characters;
	const size_t at = (size_t)screen_code(c) * 8;
	int32_t gy;
	if (rom.len < at + 8)
	{
		return;
	}
	for (gy = 0; gy < 8; ++gy)
	{
		const uint8_t bits = rom.p[at + (size_t)gy];
		const int32_t py = y + gy;
		int32_t gx;
		if (py < 0 || py >= rows)
		{
			continue;
		}
		for (gx = 0; gx < 8; ++gx)
		{
			const int32_t px = x + gx;
			if ((bits & (0x80 >> gx)) != 0 && px >= 0 && px < stride)
			{
				pixels[(size_t)py * (size_t)stride + (size_t)px] = colour;
			}
		}
	}
}

static draw_color palette_colour(uint32_t index)
{
	const uint32_t rgb = c64_palette[index & 15u];
	return draw_color_rgba8((rgb >> 16) & 255u, (rgb >> 8) & 255u, rgb & 255u, 255u);
}

static dd_image_view image_of(const uint32_t* pixels, int32_t width, int32_t height, dd_pixel_format format)
{
	dd_image_view view;
	memset(&view, 0, sizeof view);
	view.pixels = (const uint8_t*)pixels;
	view.stride = (ptrdiff_t)width * 4;
	view.width = width;
	view.height = height;
	view.format = format;
	return view;
}

/* ---- The Simple panel -------------------------------------------------------------------------------------------- */

/* Writes the panel's lines into its picture at the ROM's size, and keeps them as words for the agent. */
typedef struct panel_writer
{
	app8_state* a;
	int32_t y;
	int32_t widest;
} panel_writer;

static void panel_text_add(app8_state* a, const char* text, size_t len)
{
	const size_t room = sizeof a->panel_text - 1 - a->panel_text_len;
	const size_t n = len < room ? len : room;
	memcpy(a->panel_text + a->panel_text_len, text, n);
	a->panel_text_len += (uint32_t)n;
	a->panel_text[a->panel_text_len] = 0;
}

static void panel_line(panel_writer* w, uint32_t colour, const char* text)
{
	app8_state* a = w->a;
	const size_t len = strlen(text);
	const int32_t chars = (int32_t)(len < 40 ? len : 40);
	int32_t i;
	if (chars * 8 > w->widest)
	{
		w->widest = chars * 8;
	}
	if (w->y + 8 <= APP8_PANEL_H)
	{
		for (i = 0; i < chars; ++i)
		{
			glyph(a->panel_pixels, APP8_PANEL_W, APP8_PANEL_H, i * 8, w->y, text[i], 0xFF000000u | colour);
		}
	}
	w->y += 8;
	panel_text_add(a, text, len);
	panel_text_add(a, "\n", 1);
}

static void panel_blank(panel_writer* w)
{
	w->y += 8;
	panel_text_add(w->a, "\n", 1);
}

static void panel_lines(panel_writer* w, const c64_debug_snapshot* s, int32_t fps, dd_string pc_label,
                        const c64_debug_event* stop)
{
	const uint32_t head = c64_palette[1];
	const uint32_t text = c64_palette[14];
	const uint32_t mark = c64_palette[7];
	char line[96];
	char flags[9];
	uint32_t i;
	app8_flags_text(s->status, flags);
	panel_line(w, head, "CPU");
	(void)snprintf(line, sizeof line, "PC %04X A %02X X %02X Y %02X SP %02X", s->pc, s->a, s->x, s->y, s->sp);
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "P %02X %s  IRQ %c NMI %c", s->status, flags, s->irq_pending ? '*' : '.',
	               s->nmi_pending ? '*' : '.');
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "$01 %02X %s %s %s %s%s", s->port, s->basic_on ? "BAS" : "---",
	               s->kernal_on ? "KER" : "---", s->io_on ? "I/O" : "---", s->char_on ? "CHR" : "---",
	               s->cart_inserted ? " CRT" : "");
	panel_line(w, text, line);
	if (pc_label.len != 0)
	{
		(void)snprintf(line, sizeof line, "%.*s",
		               (int)(pc_label.len < APP8_PANEL_COLUMNS ? pc_label.len : APP8_PANEL_COLUMNS),
		               (const char*)pc_label.p);
		panel_line(w, mark, line);
	}

	panel_blank(w);
	panel_line(w, head, "DISASSEMBLY");
	for (i = 0; i < s->disassembly_count && i < C64_DISASSEMBLY_LINES; ++i)
	{
		const c64_disassembly_line* d = &s->disassembly[i];
		char raw[12];
		switch (d->length)
		{
		case 1: (void)snprintf(raw, sizeof raw, "%02X      ", d->bytes[0]); break;
		case 2: (void)snprintf(raw, sizeof raw, "%02X %02X   ", d->bytes[0], d->bytes[1]); break;
		default: (void)snprintf(raw, sizeof raw, "%02X %02X %02X", d->bytes[0], d->bytes[1], d->bytes[2]); break;
		}
		(void)snprintf(line, sizeof line, "%c%04X %s %s", i == s->current ? '>' : ' ', d->address, raw, d->text);
		panel_line(w, i == s->current ? mark : text, line);
	}

	panel_blank(w);
	panel_line(w, head, "VIC-II");
	(void)snprintf(line, sizeof line, "MODE %-9.*s RASTER %03u/%03u", (int)s->mode.len, (const char*)s->mode.p,
	               (uint32_t)s->raster, (uint32_t)s->raster_compare);
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "D011 %02X D016 %02X D018 %02X", s->ctrl1, s->ctrl2, s->mem_ptr);
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "SCR %04X CHR %04X BMP %04X", s->screen_base, s->char_base, s->bitmap_base);
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "BANK %04X BORDER %X BG %X", s->vic_bank, s->border, s->background);
	panel_line(w, text, line);
	(void)snprintf(line, sizeof line, "SPR %02X HIT %02X/%02X IRQ %02X/%02X", s->sprite_enable, s->sprite_sprite_hit,
	               s->sprite_bg_hit, s->vic_irq_status, s->vic_irq_enable);
	panel_line(w, text, line);

	panel_blank(w);
	panel_line(w, head, "CIA");
	for (i = 0; i < 2; ++i)
	{
		(void)snprintf(line, sizeof line, "%" PRIu32 " A %04X%c B %04X%c ICR %02X/%02X", i + 1, s->timer[i * 2],
		               s->timer_running[i * 2] ? '>' : '.', s->timer[i * 2 + 1],
		               s->timer_running[i * 2 + 1] ? '>' : '.', s->cia_icr[i], s->cia_mask[i]);
		panel_line(w, text, line);
	}

	panel_blank(w);
	panel_line(w, head, "SID");
	for (i = 0; i < 3; ++i)
	{
		const uint8_t* regs = s->sid + i * 7;
		(void)snprintf(line, sizeof line, "%" PRIu32 " F%04X W%02X AD%02X SR%02X E%02X", i + 1,
		               (uint32_t)regs[0] | ((uint32_t)regs[1] << 8), regs[4], regs[5], regs[6], s->sid_env[i]);
		panel_line(w, text, line);
	}
	(void)snprintf(line, sizeof line, "VOL %X FILT %02X CUTOFF %04X", s->sid[0x18] & 0x0Fu, s->sid[0x17],
	               ((uint32_t)s->sid[0x15] & 7u) | ((uint32_t)s->sid[0x16] << 3));
	panel_line(w, text, line);

	panel_blank(w);
	panel_line(w, head, "HOST");
	if (s->halted)
	{
		panel_line(w, mark, "CPU HALTED (JAM)");
	}
	else if (fps < 0 && c64_debug_event_stopped(*stop))
	{
		switch (stop->reason)
		{
		case C64_STOP_BREAKPOINT:
			(void)snprintf(line, sizeof line, "BREAKPOINT #%" PRIu32 " AT $%04X", stop->id, stop->pc);
			break;
		case C64_STOP_WATCHPOINT:
			(void)snprintf(line, sizeof line, "WATCH $%04X %02X->%02X", stop->address, stop->old_value,
			               stop->new_value);
			break;
		case C64_STOP_BRK: (void)snprintf(line, sizeof line, "STOPPED AT BRK $%04X", stop->pc); break;
		case C64_STOP_NONE:
		case C64_STOP_JAM:
		case C64_STOP_RASTER:
		case C64_STOP_STEP_DONE:
		case C64_STOP_CYCLE_LIMIT: (void)snprintf(line, sizeof line, "PAUSED AT $%04X", stop->pc); break;
		}
		panel_line(w, mark, line);
	}
	else if (fps < 0)
	{
		panel_line(w, text, "EMULATION PAUSED");
	}
	else
	{
		(void)snprintf(line, sizeof line, "EMULATION %" PRId32 " FPS (%" PRId32 "%%)", fps, fps * 2);
		panel_line(w, fps < 48 ? mark : text, line);
	}
}

/* The label the panel shows under the registers: the PC's symbol and where it came from. */
static dd_string pc_label(uint16_t pc, char* storage, size_t cap)
{
	const app8_symbols* syms = app8_syms();
	app8_name name;
	app8_where where;
	const dd_string sym = app8_format_symbol(syms, pc, APP8_SYMBOL_REACH, &name);
	const bool located = app8_locate(syms, pc, &where);
	int n = 0;
	if (sym.len != 0 && located)
	{
		n = snprintf(storage, cap, "%.*s %.*s:%" PRId32, (int)sym.len, (const char*)sym.p, (int)where.file.len,
		             (const char*)where.file.p, where.line);
	}
	else if (sym.len != 0)
	{
		n = snprintf(storage, cap, "%.*s", (int)sym.len, (const char*)sym.p);
	}
	else if (located)
	{
		n = snprintf(storage, cap, "%.*s:%" PRId32, (int)where.file.len, (const char*)where.file.p, where.line);
	}
	if (n <= 0)
	{
		return dd_string_make(NULL, 0);
	}
	return dd_string_make((const uint8_t*)storage, (size_t)n < cap ? (size_t)n : cap - 1);
}

void app8_draw_panel(void)
{
	app8_state* a = app8();
	const c64_debug_snapshot* s = &a->frames[a->frame_read].debug;
	panel_writer w;
	char label[160];
	dd_string pc = dd_string_make(NULL, 0);
	c64_debug_event stop;
	size_t i;
	memset(&stop, 0, sizeof stop);
	if (a->machine != NULL)
	{
		sys_mutex_lock_exclusive(&a->machine_lock);
		stop = a->last_stop;
		pc = pc_label(s->pc, label, sizeof label);
		sys_mutex_unlock_exclusive(&a->machine_lock);
	}
	for (i = 0; i < (size_t)APP8_PANEL_W * APP8_PANEL_H; ++i)
	{
		a->panel_pixels[i] = 0xFF000000u | c64_palette[6];
	}
	a->panel_text_len = 0;
	a->panel_text[0] = 0;
	w.a = a;
	w.y = 0;
	w.widest = 0;
	panel_lines(&w, s, app8_emulated_fps(), pc, &stop);
	a->panel_text_w = (uint32_t)w.widest;
	a->panel_text_h = (uint32_t)(w.y < APP8_PANEL_H ? w.y : APP8_PANEL_H);
	if (a->panel_texture.generation != 0)
	{
		(void)draw_textures_replace(pf_textures(), a->panel_texture,
		                            image_of(a->panel_pixels, APP8_PANEL_W, APP8_PANEL_H, DD_PIXEL_BGRX8));
	}
}

uint32_t app8_panel_scale(uint32_t width, uint32_t height, uint32_t max_scale)
{
	const app8_state* a = app8();
	/* Fitted to the widest line the panel can show, not this frame's widest, so the scale holds as the lines change. */
	const uint32_t w = (a->panel_text_w > APP8_PANEL_COLUMNS * 8 ? a->panel_text_w : APP8_PANEL_COLUMNS * 8) + 2;
	const uint32_t h = a->panel_text_h + 2;
	uint32_t scale = max_scale < 1 ? 1 : max_scale;
	while (scale > 1 && (w * scale > width || h * scale > height))
	{
		scale -= 1;
	}
	return scale;
}

/* The panel's lines centred in it, at the largest scale up to twice a dip at which they all fit, so a small window
   shows them smaller rather than cut off. */
static void paint_panel(app8_state* a, const ui_paint_event* p)
{
	const int32_t width = p->pixels.right - p->pixels.left;
	const int32_t height = p->pixels.bottom - p->pixels.top;
	const int32_t most = (int32_t)(2.0f * p->scale);
	int32_t scale;
	int32_t x;
	int32_t y;
	ld_rect dst;
	ld_rect src;
	draw_list_fill_rect(p->rec, p->pixels, palette_colour(6));
	if (a->panel_texture.generation == 0 || width <= 0 || height <= 0 || a->panel_text_h == 0)
	{
		return;
	}
	scale = (int32_t)app8_panel_scale((uint32_t)width, (uint32_t)height, (uint32_t)(most > 2 ? most : 2));
	x = (width - (int32_t)a->panel_text_w * scale) / 2;
	y = (height - (int32_t)a->panel_text_h * scale) / 2;
	x = x > scale ? x : scale;
	y = y > scale ? y : scale;
	dst.left = p->pixels.left + x;
	dst.top = p->pixels.top + y;
	dst.right = dst.left + (int32_t)a->panel_text_w * scale;
	dst.bottom = dst.top + (int32_t)a->panel_text_h * scale;
	src.left = 0;
	src.top = 0;
	src.right = (int32_t)a->panel_text_w;
	src.bottom = (int32_t)a->panel_text_h;
	draw_list_image(p->rec, a->panel_texture, dst, src, 0, 1.0f, DRAW_SAMPLER_POINT);
}

static uint32_t panel_heard(void* ctx, ui_view* view, const ui_event* e, ui_reply* reply)
{
	app8_state* a = (app8_state*)ctx;
	(void)view;
	switch (e->type)
	{
	case UI_EV_PAINT: paint_panel(a, &e->in.paint); return UI_DONE;
	case UI_Q_SNAPSHOT:
	{
		ui_access_node node;
		memset(&node, 0, sizeof node);
		node.key = 1;
		node.name = cstr("Simple debugger");
		node.value = dd_string_make((const uint8_t*)a->panel_text, a->panel_text_len);
		node.bounds.width = a->panel_view.canvas.control.bounds.width;
		node.bounds.height = a->panel_view.canvas.control.bounds.height;
		node.role = UI_ROLE_TEXT;
		node.parent = UINT32_MAX;
		(void)ui_reply_node(reply, &node);
		return UI_ANSWERED;
	}
	case UI_EV_COMMAND: return app8_run_command(e->id) ? UI_DONE : UI_DEFAULT;
	case UI_EV_KEY:
		return app8_key(e->in.input.key, e->in.input.mods, e->in.input.kind == (uint16_t)UI_IN_KEY_DOWN) ? UI_DONE
		                                                                                                 : UI_DEFAULT;
	default: return UI_DEFAULT;
	}
}

/* ---- The screen -------------------------------------------------------------------------------------------------- */

int32_t app8_emulated_fps(void)
{
	app8_state* a = app8();
	const double now = (double)sys_monotonic_ns() / 1e9;
	double elapsed;
	if (sys_atomic_load_u32(&a->paused) != 0)
	{
		a->fps_paused = true;
		return -1;
	}
	if (a->fps_paused || a->fps_at == 0.0)
	{
		a->fps_paused = false;
		a->fps_frames = (uint64_t)sys_atomic_load_uptr(&a->emu_frames);
		a->fps_at = now;
		if (a->fps == 0)
		{
			a->fps = 50;
		}
		return a->fps;
	}
	elapsed = now - a->fps_at;
	if (elapsed >= 0.5)
	{
		const uint64_t frames = (uint64_t)sys_atomic_load_uptr(&a->emu_frames);
		a->fps = (int32_t)((double)(frames - a->fps_frames) / elapsed + 0.5);
		a->fps_frames = frames;
		a->fps_at = now;
	}
	return a->fps;
}

ld_rect app8_picture_rect(ld_rect canvas)
{
	const int32_t cw = canvas.right - canvas.left;
	const int32_t ch = canvas.bottom - canvas.top;
	const int32_t sx = cw / C64_FRAME_WIDTH;
	const int32_t sy = ch / C64_FRAME_HEIGHT;
	const int32_t scale = sx < sy ? sx : sy;
	int32_t w;
	int32_t h;
	ld_rect r;
	if (scale >= 1)
	{
		w = C64_FRAME_WIDTH * scale;
		h = C64_FRAME_HEIGHT * scale;
	}
	else if ((int64_t)cw * C64_FRAME_HEIGHT <= (int64_t)ch * C64_FRAME_WIDTH)
	{
		/* Smaller than the frame: fitted whole, its shape kept. */
		w = cw;
		h = (int32_t)((int64_t)cw * C64_FRAME_HEIGHT / C64_FRAME_WIDTH);
	}
	else
	{
		h = ch;
		w = (int32_t)((int64_t)ch * C64_FRAME_WIDTH / C64_FRAME_HEIGHT);
	}
	r.left = canvas.left + (cw - w) / 2;
	r.top = canvas.top + (ch - h) / 2;
	r.right = r.left + w;
	r.bottom = r.top + h;
	return r;
}

/* A label of the overlay: its words in the ROM's characters, ink on nothing, in row `row` of the labels' texture.
   Answers its characters. */
static uint32_t badge_text(app8_state* a, uint32_t row, const char* text, uint32_t ink)
{
	uint32_t* base = a->badge_pixels + (size_t)row * 8 * APP8_BADGE_W;
	const size_t len = strlen(text);
	const uint32_t chars = (uint32_t)(len < APP8_BADGE_W / 8 ? len : APP8_BADGE_W / 8);
	uint32_t i;
	memset(base, 0, (size_t)8 * APP8_BADGE_W * sizeof base[0]);
	for (i = 0; i < chars; ++i)
	{
		glyph(base, APP8_BADGE_W, 8, (int32_t)i * 8, 0, text[i], 0xFF000000u | ink);
	}
	return chars;
}

/* A label's ground and its words at scale, the words inset by pad. */
static void badge_draw(app8_state* a, draw_recorder* rec, ld_rect at, uint32_t row, uint32_t chars, int32_t scale,
                       draw_color fill)
{
	ld_rect src;
	ld_rect dst;
	if (at.right <= at.left || at.bottom <= at.top)
	{
		return;
	}
	draw_list_fill_rounded_rect(rec, at, scale > 1 ? scale : 2, fill);
	src.left = 0;
	src.top = (int32_t)row * 8;
	src.right = (int32_t)chars * 8;
	src.bottom = src.top + 8;
	dst.left = at.left + (at.right - at.left - (int32_t)chars * 8 * scale) / 2;
	dst.top = at.top + (at.bottom - at.top - 8 * scale) / 2;
	dst.right = dst.left + (int32_t)chars * 8 * scale;
	dst.bottom = dst.top + 8 * scale;
	draw_list_image(rec, a->badge_texture, dst, src, 0, 1.0f, DRAW_SAMPLER_POINT);
}

static int32_t map_to(int32_t origin, double fb, double scale)
{
	return origin + (int32_t)lround(fb * scale);
}

/* Raster lines and sprites' boxes over the picture, in the Advanced debugger: where the raster interrupt is due, where
   the beam is, and each enabled sprite's bounds and pointer. */
static void paint_overlay(app8_state* a, const ui_paint_event* p, ld_rect pic)
{
	const c64_debug_snapshot* s = &a->frames[a->frame_read].debug;
	const double sx = (double)(pic.right - pic.left) / C64_FRAME_WIDTH;
	const double sy = (double)(pic.bottom - pic.top) / C64_FRAME_HEIGHT;
	const int32_t gs = p->scale >= 1.5f ? (int32_t)(p->scale + 0.5f) : 1;
	const int32_t line_h = (int32_t)(sy / 2) > 1 ? (int32_t)(sy / 2) : 1;
	const int32_t th = 8 * gs + 4;
	char tag[24];
	uint32_t chars;
	int32_t i;
	ld_rect r;
	if (pic.right <= pic.left || a->badge_texture.generation == 0)
	{
		return;
	}
	/* The raster compare's ($D012) interrupt line, amber, where the raster interrupt is enabled. */
	if ((s->vic_irq_enable & 0x01) != 0)
	{
		const int32_t cy = (int32_t)s->raster_compare - C64_FIRST_VISIBLE_RASTER;
		if (cy >= 0 && cy < C64_FRAME_HEIGHT)
		{
			const int32_t py = map_to(pic.top, cy, sy);
			r.left = pic.left;
			r.top = py;
			r.right = pic.right;
			r.bottom = py + line_h;
			draw_list_fill_rect(p->rec, r, draw_color_rgba8(255, 190, 50, 210));
			(void)snprintf(tag, sizeof tag, "IRQ %u", (uint32_t)s->raster_compare);
			chars = badge_text(a, 0, tag, 0xFFF0BEu);
			r.right = pic.right - 4;
			r.left = r.right - ((int32_t)chars * 8 * gs + 8);
			r.bottom = py;
			r.top = py - th > pic.top ? py - th : pic.top;
			badge_draw(a, p->rec, r, 0, chars, gs, draw_color_rgba8(140, 92, 12, 220));
		}
	}
	/* The beam's line, cyan. */
	{
		const int32_t cy = (int32_t)s->raster - C64_FIRST_VISIBLE_RASTER;
		if (cy >= 0 && cy < C64_FRAME_HEIGHT)
		{
			const int32_t py = map_to(pic.top, cy, sy);
			r.left = pic.left;
			r.top = py;
			r.right = pic.right;
			r.bottom = py + line_h;
			draw_list_fill_rect(p->rec, r, draw_color_rgba8(80, 225, 255, 200));
			(void)snprintf(tag, sizeof tag, "R %u", (uint32_t)s->raster);
			chars = badge_text(a, 1, tag, 0xD7F8FFu);
			r.left = pic.left + 4;
			r.right = r.left + (int32_t)chars * 8 * gs + 8;
			r.bottom = py;
			r.top = py - th > pic.top ? py - th : pic.top;
			badge_draw(a, p->rec, r, 1, chars, gs, draw_color_rgba8(14, 96, 124, 220));
		}
	}
	/* Each enabled sprite's box. */
	for (i = 0; i < 8; ++i)
	{
		const c64_sprite_snapshot* sp = &s->sprites[i];
		const int32_t fb_w = sp->expand_x ? 48 : 24;
		const int32_t fb_h = sp->expand_y ? 42 : 21;
		const uint32_t row = 2u + (uint32_t)i;
		int32_t vic_x = (int32_t)sp->x;
		int32_t fb_x;
		int32_t fb_y;
		ld_rect box;
		int32_t full_tw;
		int32_t tw;
		int32_t bh;
		if (!sp->enabled || vic_x >= 0x1F8)
		{
			continue;
		}
		if (vic_x >= 0x1F8 - 48)
		{
			vic_x -= 0x1F8;
		}
		fb_x = vic_x + 8; /* vic_x - 24 + the border's 32 */
		fb_y = (int32_t)sp->y + 1 - C64_FIRST_VISIBLE_RASTER;
		box.left = map_to(pic.left, fb_x, sx);
		box.top = map_to(pic.top, fb_y, sy);
		box.right = map_to(pic.left, fb_x + fb_w, sx);
		box.bottom = map_to(pic.top, fb_y + fb_h, sy);
		box.left = box.left > pic.left ? box.left : pic.left;
		box.top = box.top > pic.top ? box.top : pic.top;
		box.right = box.right < pic.right ? box.right : pic.right;
		box.bottom = box.bottom < pic.bottom ? box.bottom : pic.bottom;
		if (box.right <= box.left || box.bottom <= box.top)
		{
			continue;
		}
		draw_list_stroke_rect(p->rec, box, 1, draw_color_rgba8(255, 110, 200, 200));
		(void)snprintf(tag, sizeof tag, "#%" PRId32 " $%02X", i, sp->pointer);
		full_tw = (int32_t)strlen(tag) * 8 * gs + 6;
		if (box.right - box.left < full_tw + 4)
		{
			(void)snprintf(tag, sizeof tag, "#%" PRId32, i);
		}
		chars = badge_text(a, row, tag, 0xFFE1F5u);
		tw = (int32_t)chars * 8 * gs + 6;
		bh = 8 * gs + 2;
		if (box.right - box.left >= tw + 2 && box.bottom - box.top >= bh + 2)
		{
			r.left = box.left + 1;
			r.top = box.top + 1;
		}
		else
		{
			r.left = box.left;
			r.top = box.top - bh > pic.top ? box.top - bh : pic.top;
		}
		r.right = r.left + tw;
		r.bottom = r.top + bh;
		badge_draw(a, p->rec, r, row, chars, gs, draw_color_rgba8(120, 24, 88, 195));
	}
	(void)draw_textures_replace(pf_textures(), a->badge_texture,
	                            image_of(a->badge_pixels, APP8_BADGE_W, APP8_BADGE_H, DD_PIXEL_BGRA8));
}

static void paint_screen(app8_state* a, const ui_paint_event* p)
{
	const ld_rect pic = app8_picture_rect(p->pixels);
	const ld_rect whole = {0, 0, 0, 0};
	draw_list_fill_rect(p->rec, p->pixels, draw_color_rgba8(0, 0, 0, 255));
	if (a->screen_texture.generation != 0)
	{
		draw_list_image(p->rec, a->screen_texture, pic, whole, 0, 1.0f, DRAW_SAMPLER_POINT);
	}
	if ((app8_mode)sys_atomic_load_u32(&a->mode) == APP8_ADVANCED && sys_atomic_load_u32(&a->overlays) != 0)
	{
		paint_overlay(a, p, pic);
	}
}

/* Widths the slots are given: the workbench, until the user sizes it, leaves the screen a crisp double size where the
   window has room for it beside a roomy workbench. */
static void fit_slots(app8_state* a)
{
	ui_window* w = pf_window_ui(APP8_WINDOW);
	pf_window_info info;
	float scale;
	float client;
	float room;
	float size;
	if (w == NULL || (app8_mode)sys_atomic_load_u32(&a->mode) != APP8_ADVANCED ||
	    pf_window_get(APP8_WINDOW, &info) != DD_OK || info.scale <= 0.0)
	{
		return;
	}
	if (!a->advanced_user_sized && a->set_advanced_width != 0 &&
	    (uint32_t)ui_window_slot_size(w, APP8_SLOT_ADVANCED) != a->set_advanced_width)
	{
		a->advanced_user_sized = true;
	}
	if (a->advanced_user_sized)
	{
		return;
	}
	scale = (float)info.scale;
	client = (float)info.size.width / scale;
	room = client - (float)(C64_FRAME_WIDTH * 2) / scale - (float)APP8_SPLITTER;
	size = room >= 460.0f ? (room < 660.0f ? room : 660.0f) : (float)APP8_ADVANCED_DEFAULT;
	if ((uint32_t)size != a->set_advanced_width)
	{
		a->set_advanced_width = (uint32_t)size;
		ui_window_set_slot_size(w, APP8_SLOT_ADVANCED, (float)a->set_advanced_width);
	}
}

static const char* audio_failure_text(app8_submit reason)
{
	switch (reason)
	{
	case APP8_SUBMIT_DONE: return NULL;
	case APP8_SUBMIT_NO_STREAM: return "no audio stream was available; falling back to wall-clock pacing";
	case APP8_SUBMIT_NOT_READY: return "the audio stream had no room; falling back to wall-clock pacing";
	case APP8_SUBMIT_GENERATE_FAILED: return "the PCM buffer was too small; falling back to wall-clock pacing";
	case APP8_SUBMIT_REJECTED: return "the audio stream rejected a PCM block; falling back to wall-clock pacing";
	}
	return NULL;
}

/* What the emulator's thread has flagged with its frame: a tune that ended, the sound that failed, a trap that paused
   the machine. */
static void frame_arrived(app8_state* a)
{
	const char* audio_failure;
	bool trap_paused;
	sys_mutex_lock_exclusive(&a->frame_lock);
	a->frame_posted = false;
	sys_mutex_unlock_exclusive(&a->frame_lock);
	if (sys_atomic_exchange_u32(&a->sid_stopped, 0) != 0 &&
	    sys_atomic_load_u32(&a->sid_stopped_generation) == sys_atomic_load_u32(&a->media_generation))
	{
		a->media[0] = 0;
		a->media_kind = (uint32_t)C64_MEDIA_UNKNOWN;
		app8_update_title();
	}
	audio_failure = audio_failure_text((app8_submit)sys_atomic_exchange_u32(&a->audio_failed, APP8_SUBMIT_DONE));
	if (audio_failure != NULL)
	{
		sys_log_write(pf_log(), SYS_LOG_MESSAGE, cstr("lib64"), cstr(audio_failure));
		app8_update_title();
	}
	trap_paused = sys_atomic_exchange_u32(&a->trap_paused, 0) != 0;
	if (trap_paused)
	{
		app8_update_title();
		app8_update_commands();
	}
	app8_present_frame();
	if (trap_paused)
	{
		app8_redraw_panel();
	}
}

static uint32_t screen_posted(app8_state* a, const ui_view* view, const ui_posted* posted)
{
	switch (posted->token)
	{
	case APP8_POST_FRAME:
		if (posted->generation == view->generation)
		{
			frame_arrived(a);
		}
		return UI_DONE;
	case APP8_POST_OPEN:
	{
		const pf_paths_block* paths = pf_paths_check(posted->payload);
		if (posted->generation != view->generation || paths == NULL || (paths->flags & PF_PATHS_CANCELLED) != 0 ||
		    pf_paths_count(paths) == 0)
		{
			return UI_DONE;
		}
		app8_report(app8_load_file(pf_paths_at(paths, 0)));
		return UI_DONE;
	}
	default: return UI_DEFAULT;
	}
}

static void screen_opened(app8_state* a, ui_view* view)
{
	draw_textures* textures = pf_textures();
	sys_mutex_lock_exclusive(&a->frame_lock);
	a->screen_generation = view->generation;
	a->frame_posted = false;
	sys_mutex_unlock_exclusive(&a->frame_lock);
	if (textures != NULL && a->screen_texture.generation == 0)
	{
		(void)draw_textures_put(textures,
		                        image_of(a->frames[a->frame_read].pixels, C64_FRAME_WIDTH, C64_FRAME_HEIGHT,
		                                 DD_PIXEL_BGRX8),
		                        &a->screen_texture);
		(void)draw_textures_put(textures, image_of(a->panel_pixels, APP8_PANEL_W, APP8_PANEL_H, DD_PIXEL_BGRX8),
		                        &a->panel_texture);
		(void)draw_textures_put(textures, image_of(a->badge_pixels, APP8_BADGE_W, APP8_BADGE_H, DD_PIXEL_BGRA8),
		                        &a->badge_texture);
	}
	(void)ui_view_timer(view, APP8_TIMER_REFRESH, 250);
	if (a->headless)
	{
		(void)ui_view_timer(view, APP8_TIMER_TEST, 20);
	}
	(void)ui_focus(view, SCREEN_CANVAS);
}

/* Four times a second: a frame's post that went astray is noticed, and the debugger's refresh runs while no frames
   come. */
static void screen_refresh(app8_state* a)
{
	frame_arrived(a);
	switch ((app8_mode)sys_atomic_load_u32(&a->mode))
	{
	case APP8_PLAY: break;
	case APP8_SIMPLE:
		if (sys_atomic_load_u32(&a->paused) == 0)
		{
			app8_draw_panel();
			ui_update(&a->panel_view.view, PANEL_CANVAS);
		}
		break;
	case APP8_ADVANCED: app8_bench_refresh(false); break;
	}
}

static uint32_t screen_heard(void* ctx, ui_view* view, const ui_event* e, ui_reply* reply)
{
	app8_state* a = (app8_state*)ctx;
	switch (e->type)
	{
	case UI_EV_OPENED: screen_opened(a, view); return UI_DONE;
	case UI_EV_PAINT: paint_screen(a, &e->in.paint); return UI_DONE;
	case UI_EV_KEY:
		return app8_key(e->in.input.key, e->in.input.mods, e->in.input.kind == (uint16_t)UI_IN_KEY_DOWN) ? UI_DONE
		                                                                                                 : UI_DEFAULT;
	case UI_EV_FOCUS:
		/* The keys held when the keyboard went are let go, as the C64's would be. */
		if (e->in.value == 0)
		{
			app8_release_all_keys();
		}
		return UI_DONE;
	case UI_EV_POINTER: return UI_DONE;
	case UI_EV_POSTED: return screen_posted(a, view, &e->in.posted);
	case UI_Q_DROP:
		ui_reply_effect(reply, e->in.drop.paths.len != 0 ? (uint32_t)UI_EFFECT_COPY : (uint32_t)UI_EFFECT_NONE);
		return UI_ANSWERED;
	case UI_EV_DROP:
		if (e->in.drop.paths.len != 0)
		{
			app8_report(app8_load_file(e->in.drop.paths.p[0]));
		}
		return UI_DONE;
	case UI_EV_TIMER:
		if (e->id == APP8_TIMER_REFRESH)
		{
			screen_refresh(a);
			return UI_DONE;
		}
		if (e->id == APP8_TIMER_TEST)
		{
			app8_test_tick();
			return UI_DONE;
		}
		return UI_DEFAULT;
	case UI_EV_RESIZED: fit_slots(a); return UI_DONE;
	case UI_Q_SNAPSHOT:
	{
		ui_access_node node;
		uint8_t storage[2048];
		dd_string text = dd_string_make(NULL, 0);
		if (a->machine != NULL)
		{
			sys_mutex_lock_exclusive(&a->machine_lock);
			text = app8_screen_text_locked(dd_slice_u8_make(storage, sizeof storage));
			sys_mutex_unlock_exclusive(&a->machine_lock);
		}
		memset(&node, 0, sizeof node);
		node.key = 1;
		node.name = cstr("C64 screen");
		node.value = text;
		node.bounds.width = a->screen_view.canvas.control.bounds.width;
		node.bounds.height = a->screen_view.canvas.control.bounds.height;
		node.role = UI_ROLE_IMAGE;
		node.parent = UINT32_MAX;
		(void)ui_reply_node(reply, &node);
		return UI_ANSWERED;
	}
	case UI_EV_COMMAND: return app8_run_command(e->id) ? UI_DONE : UI_DEFAULT;
	default: return UI_DEFAULT;
	}
}

void app8_present_frame(void)
{
	app8_state* a = app8();
	if (!ui_view_shown(&a->screen_view.view) || !app8_take_frame())
	{
		return;
	}
	a->presented += 1;
	if (a->screen_texture.generation != 0)
	{
		(void)draw_textures_replace(pf_textures(), a->screen_texture,
		                            image_of(a->frames[a->frame_read].pixels, C64_FRAME_WIDTH, C64_FRAME_HEIGHT,
		                                     DD_PIXEL_BGRX8));
	}
	ui_update(&a->screen_view.view, SCREEN_CANVAS);
	switch ((app8_mode)sys_atomic_load_u32(&a->mode))
	{
	case APP8_PLAY: break;
	case APP8_SIMPLE:
		app8_draw_panel();
		ui_update(&a->panel_view.view, PANEL_CANVAS);
		break;
	case APP8_ADVANCED: app8_bench_refresh(false); break;
	}
}

void app8_redraw_panel(void)
{
	app8_state* a = app8();
	switch ((app8_mode)sys_atomic_load_u32(&a->mode))
	{
	case APP8_PLAY: break;
	case APP8_SIMPLE:
		if (ui_view_shown(&a->panel_view.view))
		{
			app8_draw_panel();
			ui_update(&a->panel_view.view, PANEL_CANVAS);
		}
		break;
	case APP8_ADVANCED: app8_bench_refresh(true); break;
	}
}

/* ---- The Advanced workbench -------------------------------------------------------------------------------------- */

static void lines_clear(app8_lines* l)
{
	l->count = 0;
	l->used = 0;
}

static void lines_add(app8_lines* l, const char* text, bool has_address, uint16_t address)
{
	size_t n = strlen(text);
	if (l->count >= APP8_LINES)
	{
		return;
	}
	n = n < APP8_LINE_MAX ? n : APP8_LINE_MAX;
	if (l->used + n > APP8_LINE_TEXT)
	{
		return;
	}
	memcpy(l->text + l->used, text, n);
	l->start[l->count] = l->used;
	l->len[l->count] = (uint16_t)n;
	l->address[l->count] = address;
	l->has_address[l->count] = has_address ? 1 : 0;
	l->used += (uint32_t)n;
	l->count += 1;
}

static dd_string lines_at(const app8_lines* l, uint64_t line)
{
	if (line >= l->count)
	{
		return dd_string_make(NULL, 0);
	}
	return dd_string_make((const uint8_t*)l->text + l->start[line], l->len[line]);
}

/* The breakpoints and watchpoints the machine has, into the scratch. Under machine_lock. */
static size_t breakpoints_locked(app8_state* a, c64_breakpoint** out)
{
	size_t count = 0;
	*out = (c64_breakpoint*)dd_arena_array(&a->scratch, C64_MAX_BREAKPOINTS, sizeof(c64_breakpoint),
	                                       _Alignof(c64_breakpoint));
	if (*out == NULL ||
	    c64_machine_breakpoints(a->machine, (c64_slice_breakpoint){*out, C64_MAX_BREAKPOINTS}, &count) != DD_OK)
	{
		return 0;
	}
	return count;
}

static size_t watchpoints_locked(app8_state* a, c64_watchpoint** out)
{
	size_t count = 0;
	*out = (c64_watchpoint*)dd_arena_array(&a->scratch, C64_MAX_WATCHPOINTS, sizeof(c64_watchpoint),
	                                       _Alignof(c64_watchpoint));
	if (*out == NULL ||
	    c64_machine_watchpoints(a->machine, (c64_slice_watchpoint){*out, C64_MAX_WATCHPOINTS}, &count) != DD_OK)
	{
		return 0;
	}
	return count;
}

static bool has_breakpoint(const c64_breakpoint* bps, size_t count, uint16_t address)
{
	size_t i;
	for (i = 0; i < count; ++i)
	{
		if (bps[i].enabled && bps[i].address == address)
		{
			return true;
		}
	}
	return false;
}

/* The source around the PC's line, each line with the address it assembled to: where the PC came from a source. */
static bool code_source_locked(app8_state* a, const c64_debug_snapshot* s, const c64_breakpoint* bps, size_t bp_count,
                               int32_t* reveal)
{
	app8_lines* l = &a->code_lines;
	const app8_symbols* syms = app8_syms();
	uint16_t line_address[2 * SOURCE_WINDOW + 1];
	uint8_t line_has[2 * SOURCE_WINDOW + 1];
	char line[APP8_LINE_MAX + 1];
	const app8_source* source;
	app8_where where;
	int32_t first;
	int32_t last;
	int32_t ln;
	size_t i;
	if (!a->show_source || syms->source_count == 0 || !app8_locate(syms, s->pc, &where))
	{
		return false;
	}
	source = app8_source_named(syms, where.file);
	if (source == NULL || source->lines == 0)
	{
		return false;
	}
	ln = where.line > 1 ? where.line : 1;
	first = ln - SOURCE_WINDOW > 1 ? ln - SOURCE_WINDOW : 1;
	last = ln + SOURCE_WINDOW < (int32_t)source->lines ? ln + SOURCE_WINDOW : (int32_t)source->lines;
	memset(line_has, 0, sizeof line_has);
	for (i = 0; i < syms->map_count; ++i)
	{
		const app8_location* loc = &syms->map[i];
		if (loc->line >= first && loc->line <= last && line_has[loc->line - first] == 0 &&
		    same_string(loc->file, where.file))
		{
			line_has[loc->line - first] = 1;
			line_address[loc->line - first] = loc->address;
		}
	}
	for (ln = first; ln <= last; ++ln)
	{
		const dd_string text = app8_source_line(source, (uint32_t)ln);
		const size_t at = (size_t)(ln - first);
		if (ln == where.line)
		{
			*reveal = (int32_t)l->count;
		}
		if (line_has[at] != 0)
		{
			(void)snprintf(line, sizeof line, "%c%c $%04X %5" PRId32 " | %.*s",
			               has_breakpoint(bps, bp_count, line_address[at]) ? '*' : ' ', ln == where.line ? '>' : ' ',
			               line_address[at], ln, (int)text.len, (const char*)text.p);
			lines_add(l, line, true, line_address[at]);
		}
		else
		{
			(void)snprintf(line, sizeof line, "        %5" PRId32 " | %.*s", ln, (int)text.len, (const char*)text.p);
			lines_add(l, line, false, 0);
		}
	}
	return l->count != 0;
}

/* Sixty-four instructions from a little before the PC, each with its operand's symbol and its source's place. */
static void code_disassembly_locked(app8_state* a, const c64_debug_snapshot* s, const c64_breakpoint* bps,
                                    size_t bp_count, int32_t* reveal)
{
	app8_lines* l = &a->code_lines;
	const app8_symbols* syms = app8_syms();
	uint16_t cursor = s->disassembly_count > 0 ? s->disassembly[0].address : s->pc;
	char line[APP8_LINE_MAX + 1];
	uint32_t i;
	for (i = 0; i < DISASSEMBLY_LINES; ++i)
	{
		const dd_string label = app8_exact_symbol(syms, cursor);
		uint8_t bytes[3];
		char text[24];
		char raw[12];
		app8_name name;
		app8_where where;
		dd_string op;
		size_t length;
		int n;
		uint32_t b;
		if (label.len != 0)
		{
			(void)snprintf(line, sizeof line, "              | %.*s:", (int)label.len, (const char*)label.p);
			lines_add(l, line, true, cursor);
		}
		for (b = 0; b < 3; ++b)
		{
			bytes[b] = c64_machine_peek(a->machine, (uint16_t)(cursor + b));
		}
		memset(text, 0, sizeof text);
		length = c64_disassemble(cursor, dd_view_u8_make(bytes, 3), dd_slice_u8_make((uint8_t*)text, sizeof text - 1));
		length = length >= 1 && length <= 3 ? length : 1;
		switch (length)
		{
		case 1: (void)snprintf(raw, sizeof raw, "%02X", bytes[0]); break;
		case 2: (void)snprintf(raw, sizeof raw, "%02X %02X", bytes[0], bytes[1]); break;
		default: (void)snprintf(raw, sizeof raw, "%02X %02X %02X", bytes[0], bytes[1], bytes[2]); break;
		}
		if (cursor == s->pc)
		{
			*reveal = (int32_t)l->count;
		}
		n = snprintf(line, sizeof line, "%c%c $%04X | %-8s  %-14s", has_breakpoint(bps, bp_count, cursor) ? '*' : ' ',
		             cursor == s->pc ? '>' : ' ', cursor, raw, text);
		op = app8_operand_symbol(syms, text, &name);
		if (op.len != 0 && n > 0 && (size_t)n < sizeof line)
		{
			n += snprintf(line + n, sizeof line - (size_t)n, "  ; %.*s", (int)op.len, (const char*)op.p);
		}
		if (app8_locate(syms, cursor, &where) && where.text.len != 0 && n > 0 && (size_t)n < sizeof line)
		{
			(void)snprintf(line + n, sizeof line - (size_t)n, "  [%.*s:%" PRId32 "]", (int)where.file.len,
			               (const char*)where.file.p, where.line);
		}
		lines_add(l, line, true, cursor);
		cursor = (uint16_t)(cursor + length);
	}
}

static void refresh_code(app8_state* a, app8_bench_view* v)
{
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	c64_debug_snapshot s;
	c64_breakpoint* bps;
	size_t bp_count;
	int32_t reveal = -1;
	bool scroll;
	lines_clear(&a->code_lines);
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_capture_debug(a->machine, &s);
	bp_count = breakpoints_locked(a, &bps);
	if (!code_source_locked(a, &s, bps, bp_count, &reveal))
	{
		lines_clear(&a->code_lines);
		reveal = -1;
		code_disassembly_locked(a, &s, bps, bp_count, &reveal);
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	dd_arena_restore(&a->scratch, mark);
	scroll = a->force_scroll_pc || !a->has_last_code_pc || a->last_code_pc != s.pc;
	a->last_code_pc = s.pc;
	a->has_last_code_pc = true;
	a->force_scroll_pc = false;
	v->code.virtual_lines = a->code_lines.count;
	ui_update(&v->view, B_CODE);
	if (scroll && reveal >= 0)
	{
		v->code.virtual_line = (uint64_t)reveal;
		ui_reveal(&v->view, B_CODE, (uint64_t)reveal + 1);
	}
}

/* The 64 KiB as the CPU sees it, with I/O as each chip holds it - or the RAM beneath everything. */
static void refresh_memory(app8_state* a, app8_bench_view* v)
{
	ui_bytes bytes;
	uint32_t at;
	sys_mutex_lock_exclusive(&a->machine_lock);
	for (at = 0; at < 65536; ++at)
	{
		const uint16_t address = (uint16_t)at;
		c64_memory_space space = C64_MEMORY_CPU;
		if (a->raw_ram)
		{
			space = C64_MEMORY_RAM;
		}
		else if (address >= 0xD000 && address < 0xD400)
		{
			space = C64_MEMORY_VIC;
		}
		else if (address >= 0xD400 && address < 0xD800)
		{
			space = C64_MEMORY_SID;
		}
		else if (address >= 0xD800 && address < 0xDC00)
		{
			space = C64_MEMORY_COLOR;
		}
		else if (address >= 0xDC00 && address < 0xDD00)
		{
			space = C64_MEMORY_CIA1;
		}
		else if (address >= 0xDD00 && address < 0xDE00)
		{
			space = C64_MEMORY_CIA2;
		}
		a->memory[at] = c64_machine_peek_space(a->machine, space, address);
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	a->memory_generation += 1;
	memset(&bytes, 0, sizeof bytes);
	bytes.bytes = dd_slice_u8_make(a->memory, sizeof a->memory);
	bytes.row = 16;
	bytes.generation = a->memory_generation;
	(void)ui_bind_bytes(&v->view, B_HEX, bytes);
}

static void jump_memory(app8_state* a, app8_bench_view* v, uint16_t address)
{
	refresh_memory(a, v);
	v->hex.caret = address;
	v->hex.anchor = address;
	ui_update(&v->view, B_HEX);
	ui_reveal(&v->view, B_HEX, (uint64_t)address + 1);
}

static void colour_text(char* out, size_t cap, uint32_t colour)
{
	(void)snprintf(out, cap, "%X %s", colour & 15u, colour_names[colour & 15u]);
}

static void refresh_chips(app8_state* a, app8_bench_view* v)
{
	c64_debug_snapshot s;
	const char* sid_name;
	uint32_t i;
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_capture_debug(a->machine, &s);
	sid_name = c64_machine_sid_model(a->machine) == C64_SID_MOS8580 ? "8580" : "6581";
	sys_mutex_unlock_exclusive(&a->machine_lock);
	for (i = 0; i < 8; ++i)
	{
		const c64_sprite_snapshot* sp = &s.sprites[i];
		app8_sprite_row* r = &a->sprite_rows[i];
		const uint8_t bit = (uint8_t)(1u << i);
		(void)snprintf(r->index, sizeof r->index, "%" PRIu32, i);
		(void)snprintf(r->enabled, sizeof r->enabled, "%s", sp->enabled ? "ON" : "off");
		(void)snprintf(r->x, sizeof r->x, "%u", (uint32_t)sp->x);
		(void)snprintf(r->y, sizeof r->y, "%u", (uint32_t)sp->y);
		(void)snprintf(r->pointer, sizeof r->pointer, "$%02X", sp->pointer);
		(void)snprintf(r->address, sizeof r->address, "$%04X", (uint32_t)(uint16_t)(s.vic_bank + sp->pointer * 64));
		colour_text(r->colour, sizeof r->colour, sp->color);
		(void)snprintf(r->flags, sizeof r->flags, "%s%s%s%s", sp->multicolor ? "MC " : ".. ",
		               sp->expand_x ? "2X " : ".. ", sp->expand_y ? "2Y " : ".. ", sp->behind_bg ? "BG" : "FG");
		(void)snprintf(r->hits, sizeof r->hits, "%c%c", (s.sprite_sprite_hit & bit) != 0 ? 'S' : '.',
		               (s.sprite_bg_hit & bit) != 0 ? 'B' : '.');
		r->state = (uint8_t)((r->state & ~UI_ITEM_CUT) | (sp->enabled ? 0 : UI_ITEM_CUT));
	}
	(void)snprintf(v->vic1_text, sizeof v->vic1_text, "MODE %-9.*s  RASTER %03u/%03u  XSCR %u  YSCR %u",
	               (int)s.mode.len, (const char*)s.mode.p, (uint32_t)s.raster, (uint32_t)s.raster_compare,
	               (uint32_t)(s.ctrl2 & 7u), (uint32_t)(s.ctrl1 & 7u));
	(void)snprintf(v->vic2_text, sizeof v->vic2_text, "D011:$%02X D016:$%02X D018:$%02X  IRQ:$%02X/$%02X", s.ctrl1,
	               s.ctrl2, s.mem_ptr, s.vic_irq_status, s.vic_irq_enable);
	(void)snprintf(v->vic3_text, sizeof v->vic3_text, "BANK:$%04X  SCR:$%04X  CHR:$%04X  BMP:$%04X", s.vic_bank,
	               s.screen_base, s.char_base, s.bitmap_base);
	{
		static const char* const tags[7] = {"BRD", "BG0", "BG1", "BG2", "BG3", "MC0", "MC1"};
		const uint8_t colours[7] = {s.border,       s.background,   s.bg_colors[0], s.bg_colors[1],
		                            s.bg_colors[2], s.sprite_mc[0], s.sprite_mc[1]};
		for (i = 0; i < 7; ++i)
		{
			(void)snprintf(a->colour_rows[i].tag, sizeof a->colour_rows[i].tag, "%s", tags[i]);
			colour_text(a->colour_rows[i].value, sizeof a->colour_rows[i].value, colours[i]);
		}
	}
	(void)snprintf(v->sid_head_text, sizeof v->sid_head_text, "CIA1 / CIA2 & SID (%s)", sid_name);
	(void)snprintf(v->cia1_text, sizeof v->cia1_text, "CIA1  TA $%04X%c  TB $%04X%c  ICR $%02X/$%02X", s.timer[0],
	               s.timer_running[0] ? '>' : '.', s.timer[1], s.timer_running[1] ? '>' : '.', s.cia_icr[0],
	               s.cia_mask[0]);
	(void)snprintf(v->cia2_text, sizeof v->cia2_text, "CIA2  TA $%04X%c  TB $%04X%c  ICR $%02X/$%02X", s.timer[2],
	               s.timer_running[2] ? '>' : '.', s.timer[3], s.timer_running[3] ? '>' : '.', s.cia_icr[1],
	               s.cia_mask[1]);
	for (i = 0; i < 3; ++i)
	{
		const uint8_t* r = s.sid + i * 7;
		app8_voice_row* row = &a->voice_rows[i];
		(void)snprintf(row->voice, sizeof row->voice, "SID%" PRIu32, i + 1);
		(void)snprintf(row->frequency, sizeof row->frequency, "$%04X", (uint32_t)r[0] | ((uint32_t)r[1] << 8));
		(void)snprintf(row->wave, sizeof row->wave, "$%02X", r[4]);
		(void)snprintf(row->adsr, sizeof row->adsr, "$%02X/$%02X", r[5], r[6]);
		(void)snprintf(row->envelope_text, sizeof row->envelope_text, "$%02X", s.sid_env[i]);
		row->level = (double)s.sid_env[i] / 255.0;
		row->state = (uint8_t)((row->state & ~UI_ITEM_CUT) | (s.sid_env[i] > 0 ? 0 : UI_ITEM_CUT));
	}
	(void)snprintf(v->filter_text, sizeof v->filter_text, "VOL %X   FILTER $%02X   CUTOFF $%04X", s.sid[0x18] & 0x0Fu,
	               s.sid[0x17], ((uint32_t)s.sid[0x15] & 7u) | ((uint32_t)s.sid[0x16] << 3));
	ui_changed(&v->view, B_SPRITES, 0);
	ui_changed(&v->view, B_COLOURS, 0);
	ui_changed(&v->view, B_VOICES, 0);
	ui_update(&v->view, B_VIC1);
	ui_update(&v->view, B_VIC2);
	ui_update(&v->view, B_VIC3);
	ui_update(&v->view, B_SID_HEAD);
	ui_update(&v->view, B_CIA1);
	ui_update(&v->view, B_CIA2);
	ui_update(&v->view, B_FILTER);
}

/* JSR frames on the stack: each pushed return address whose call site holds a JSR. Under machine_lock. */
static void traps_stack_locked(app8_state* a, const c64_debug_snapshot* s)
{
	app8_lines* l = &a->trap_lines;
	const app8_symbols* syms = app8_syms();
	char line[APP8_LINE_MAX + 1];
	uint32_t frames = 0;
	uint32_t off;
	(void)snprintf(line, sizeof line, "; === CALL STACK (SP=$%02X, %u bytes) ===", s->sp, 0xFFu - s->sp);
	lines_add(l, "", false, 0);
	lines_add(l, line, false, 0);
	for (off = (uint32_t)s->sp + 1; off < 0xFF; ++off)
	{
		const uint8_t lo = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, (uint16_t)(0x0100 + off));
		const uint8_t hi = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, (uint16_t)(0x0100 + off + 1));
		const uint16_t pushed = (uint16_t)(lo | (hi << 8));
		if (pushed >= 2 && c64_machine_peek(a->machine, (uint16_t)(pushed - 2)) == 0x20)
		{
			const uint16_t site = (uint16_t)(pushed - 2);
			const uint16_t callee = (uint16_t)(c64_machine_peek(a->machine, (uint16_t)(pushed - 1)) |
			                                   (c64_machine_peek(a->machine, pushed) << 8));
			app8_name site_name;
			app8_name callee_name;
			const dd_string ssym = app8_format_symbol(syms, site, APP8_SYMBOL_REACH, &site_name);
			const dd_string csym = app8_format_symbol(syms, callee, APP8_SYMBOL_REACH, &callee_name);
			(void)snprintf(line, sizeof line, "  $01%02X: JSR $%04X (%.*s)  from $%04X (%.*s)", off, callee,
			               (int)csym.len, (const char*)csym.p, site, (int)ssym.len, (const char*)ssym.p);
			lines_add(l, line, true, site);
			frames += 1;
		}
	}
	if (frames == 0)
	{
		lines_add(l, "  (no JSR frames on stack)", false, 0);
	}
}

static void traps_trace_locked(app8_state* a)
{
	app8_lines* l = &a->trap_lines;
	const app8_symbols* syms = app8_syms();
	const size_t capacity = c64_machine_trace_count(a->machine);
	c64_trace_entry* entries = NULL;
	size_t count = 0;
	size_t i;
	char line[APP8_LINE_MAX + 1];
	if (capacity != 0)
	{
		entries = (c64_trace_entry*)dd_arena_array(&a->scratch, capacity, sizeof(c64_trace_entry),
		                                           _Alignof(c64_trace_entry));
		if (entries == NULL ||
		    c64_machine_trace(a->machine, (c64_slice_trace_entry){entries, capacity}, &count) != DD_OK)
		{
			count = 0;
		}
	}
	(void)snprintf(line, sizeof line, "; === EXECUTION TRACE (%zu entries, %s) ===", count,
	               c64_machine_trace_enabled(a->machine) ? "recording" : "off");
	lines_add(l, "", false, 0);
	lines_add(l, line, false, 0);
	for (i = count > TRACE_SHOWN ? count - TRACE_SHOWN : 0; i < count; ++i)
	{
		const c64_trace_entry* t = &entries[i];
		char dis[24];
		app8_name name;
		dd_string sym;
		memset(dis, 0, sizeof dis);
		(void)c64_disassemble(t->pc, dd_view_u8_make(t->bytes, 3), dd_slice_u8_make((uint8_t*)dis, sizeof dis - 1));
		sym = app8_format_symbol(syms, t->pc, APP8_SYMBOL_REACH, &name);
		(void)snprintf(line, sizeof line, "  $%04X | %-14s A=%02X X=%02X Y=%02X SP=%02X R=%3u%s%.*s", t->pc, dis, t->a,
		               t->x, t->y, t->sp, (uint32_t)t->raster, sym.len != 0 ? "  ; " : "", (int)sym.len,
		               (const char*)sym.p);
		lines_add(l, line, true, t->pc);
	}
}

static void refresh_traps(app8_state* a, app8_bench_view* v)
{
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	app8_lines* l = &a->trap_lines;
	const app8_symbols* syms = app8_syms();
	c64_debug_snapshot s;
	c64_breakpoint* bps;
	c64_watchpoint* wps;
	size_t bp_count;
	size_t wp_count;
	size_t i;
	char line[APP8_LINE_MAX + 1];
	lines_clear(l);
	sys_mutex_lock_exclusive(&a->machine_lock);
	v->trace.value = c64_machine_trace_enabled(a->machine) ? (uint8_t)UI_CHECK_ON : (uint8_t)UI_CHECK_OFF;
	v->brk.value = c64_machine_break_on_brk(a->machine) ? (uint8_t)UI_CHECK_ON : (uint8_t)UI_CHECK_OFF;
	bp_count = breakpoints_locked(a, &bps);
	wp_count = watchpoints_locked(a, &wps);
	c64_machine_capture_debug(a->machine, &s);
	(void)snprintf(line, sizeof line, "; === BREAKPOINTS (%zu) ===", bp_count);
	lines_add(l, line, false, 0);
	if (bp_count == 0)
	{
		lines_add(l, "  (none - double-click a line in Code or use c64_trap)", false, 0);
	}
	for (i = 0; i < bp_count; ++i)
	{
		const c64_breakpoint* b = &bps[i];
		app8_name name;
		app8_where where;
		const dd_string sym = app8_format_symbol(syms, b->address, APP8_SYMBOL_REACH, &name);
		int n = snprintf(line, sizeof line, "  #%-2" PRIu32 " $%04X  %-20.*s hits=%" PRIu32, b->id, b->address,
		                 (int)sym.len, (const char*)sym.p, b->hits);
		if (app8_locate(syms, b->address, &where) && n > 0 && (size_t)n < sizeof line)
		{
			(void)snprintf(line + n, sizeof line - (size_t)n, "  ; %.*s:%" PRId32, (int)where.file.len,
			               (const char*)where.file.p, where.line);
		}
		lines_add(l, line, true, b->address);
	}
	(void)snprintf(line, sizeof line, "; === WATCHPOINTS (%zu) ===", wp_count);
	lines_add(l, "", false, 0);
	lines_add(l, line, false, 0);
	if (wp_count == 0)
	{
		lines_add(l, "  (none)", false, 0);
	}
	for (i = 0; i < wp_count; ++i)
	{
		const c64_watchpoint* w = &wps[i];
		app8_name name;
		char kind[24];
		dd_string sym = app8_exact_symbol(syms, w->start);
		if (sym.len == 0)
		{
			sym = app8_format_symbol(syms, w->start, 0x40, &name);
		}
		app8_watch_kind_text(w->kind, kind, sizeof kind);
		(void)snprintf(line, sizeof line, "  #%-2" PRIu32 " $%04X-$%04X %-10s %-16.*s hits=%" PRIu32, w->id, w->start,
		               w->end, kind, (int)sym.len, (const char*)sym.p, w->hits);
		lines_add(l, line, true, w->start);
	}
	traps_stack_locked(a, &s);
	traps_trace_locked(a);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	dd_arena_restore(&a->scratch, mark);
	v->traps.virtual_lines = l->count;
	ui_update(&v->view, B_TRAPS);
	ui_update(&v->view, B_TRACE);
	ui_update(&v->view, B_BRK);
}

/* The telemetry card: the state, where the PC is, the registers and flags, the banking, the chips in a line. */
static void refresh_telemetry(app8_state* a, app8_bench_view* v)
{
	const app8_symbols* syms = app8_syms();
	const bool paused = sys_atomic_load_u32(&a->paused) != 0;
	c64_debug_snapshot s;
	c64_debug_event stop;
	app8_name pc_name;
	app8_name irq_name;
	app8_name hw_name;
	app8_where where;
	dd_string pc_sym;
	dd_string irq_sym;
	dd_string hw_sym;
	bool located;
	const char* sid_name;
	char flags[9];
	char irq_part[sizeof(app8_name) + 2];
	char hw_part[sizeof(app8_name) + 2];
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_capture_debug(a->machine, &s);
	stop = a->last_stop;
	pc_sym = app8_format_symbol(syms, s.pc, APP8_SYMBOL_REACH, &pc_name);
	located = app8_locate(syms, s.pc, &where);
	irq_sym = app8_format_symbol(syms, s.irq_vector, APP8_SYMBOL_REACH, &irq_name);
	hw_sym = app8_format_symbol(syms, s.hw_irq_vector, APP8_SYMBOL_REACH, &hw_name);
	sid_name = c64_machine_sid_model(a->machine) == C64_SID_MOS8580 ? "8580" : "6581";
	sys_mutex_unlock_exclusive(&a->machine_lock);

	if (s.halted)
	{
		(void)snprintf(v->pill_text, sizeof v->pill_text, "HALTED (JAM)");
	}
	else if (paused && c64_debug_event_stopped(stop))
	{
		switch (stop.reason)
		{
		case C64_STOP_BREAKPOINT:
			(void)snprintf(v->pill_text, sizeof v->pill_text, "BREAKPOINT #%" PRIu32, stop.id);
			break;
		case C64_STOP_WATCHPOINT:
			(void)snprintf(v->pill_text, sizeof v->pill_text, "WATCH $%04X %02X->%02X", stop.address, stop.old_value,
			               stop.new_value);
			break;
		case C64_STOP_BRK: (void)snprintf(v->pill_text, sizeof v->pill_text, "BRK TRAP"); break;
		case C64_STOP_RASTER:
			(void)snprintf(v->pill_text, sizeof v->pill_text, "RASTER %u", (uint32_t)stop.raster);
			break;
		case C64_STOP_NONE:
		case C64_STOP_JAM:
		case C64_STOP_STEP_DONE:
		case C64_STOP_CYCLE_LIMIT: (void)snprintf(v->pill_text, sizeof v->pill_text, "PAUSED"); break;
		}
	}
	else if (paused)
	{
		(void)snprintf(v->pill_text, sizeof v->pill_text, "PAUSED");
	}
	else
	{
		const int32_t fps = app8_emulated_fps();
		(void)snprintf(v->pill_text, sizeof v->pill_text, "RUNNING %" PRId32 " FPS", fps > 0 ? fps : 0);
	}

	if (pc_sym.len != 0 && located)
	{
		(void)snprintf(v->where_text, sizeof v->where_text, "%.*s  %.*s:%" PRId32, (int)pc_sym.len,
		               (const char*)pc_sym.p, (int)where.file.len, (const char*)where.file.p, where.line);
	}
	else if (pc_sym.len != 0)
	{
		(void)snprintf(v->where_text, sizeof v->where_text, "%.*s", (int)pc_sym.len, (const char*)pc_sym.p);
	}
	else if (located)
	{
		(void)snprintf(v->where_text, sizeof v->where_text, "%.*s:%" PRId32, (int)where.file.len,
		               (const char*)where.file.p, where.line);
	}
	else
	{
		v->where_text[0] = 0;
	}

	app8_flags_text(s.status, flags);
	(void)snprintf(v->regs_text, sizeof v->regs_text, "PC $%04X  A $%02X  X $%02X  Y $%02X  SP $%02X  %s", s.pc, s.a,
	               s.x, s.y, s.sp, flags);
	irq_part[0] = 0;
	hw_part[0] = 0;
	if (irq_sym.len != 0)
	{
		(void)snprintf(irq_part, sizeof irq_part, "(%.*s)", (int)irq_sym.len, (const char*)irq_sym.p);
	}
	if (hw_sym.len != 0)
	{
		(void)snprintf(hw_part, sizeof hw_part, "(%.*s)", (int)hw_sym.len, (const char*)hw_sym.p);
	}
	(void)snprintf(v->bank_text, sizeof v->bank_text, "$01 $%02X [%s%s%s%s%s]  IRQ $%04X%s  HW $%04X%s", s.port,
	               s.basic_on ? "BAS " : "", s.kernal_on ? "KER " : "", s.io_on ? "I/O " : "", s.char_on ? "CHR " : "",
	               s.cart_inserted ? "CRT" : "", s.irq_vector, irq_part, s.hw_irq_vector, hw_part);
	(void)snprintf(v->hw_text, sizeof v->hw_text, "VIC %.*s R:%03u/%03u $%04X/$%04X SPR:$%02X CIA1:%04X%c SID:%s",
	               (int)s.mode.len, (const char*)s.mode.p, (uint32_t)s.raster, (uint32_t)s.raster_compare,
	               s.screen_base, s.char_base, s.sprite_enable, s.timer[0], s.timer_running[0] ? '>' : '.', sid_name);
	ui_update(&v->view, B_PILL);
	ui_update(&v->view, B_WHERE);
	ui_update(&v->view, B_REGS);
	ui_update(&v->view, B_BANK);
	ui_update(&v->view, B_HW);
}

void app8_bench_refresh(bool force)
{
	app8_state* a = app8();
	app8_bench_view* v = &a->bench_view;
	const bool paused = sys_atomic_load_u32(&a->paused) != 0;
	const uint8_t overlays = sys_atomic_load_u32(&a->overlays) != 0 ? (uint8_t)UI_CHECK_ON : (uint8_t)UI_CHECK_OFF;
	const char* pause_text = paused ? "Run" : "Pause";
	double now;
	if ((app8_mode)sys_atomic_load_u32(&a->mode) != APP8_ADVANCED || !ui_view_shown(&v->view) || a->machine == NULL)
	{
		return;
	}
	if (strcmp(v->pause_text, pause_text) != 0)
	{
		(void)snprintf(v->pause_text, sizeof v->pause_text, "%s", pause_text);
		ui_update(&v->view, B_PAUSE);
	}
	if (v->overlays.value != overlays)
	{
		v->overlays.value = overlays;
		ui_update(&v->view, B_OVERLAYS);
	}
	now = (double)sys_monotonic_ns() / 1e9;
	if (!force && !paused && now - a->last_heavy < 0.25)
	{
		return;
	}
	a->last_heavy = now;
	refresh_telemetry(a, v);
	switch (v->pages.shown)
	{
	case PAGE_CODE: refresh_code(a, v); break;
	case PAGE_MEMORY: refresh_memory(a, v); break;
	case PAGE_CHIPS: refresh_chips(a, v); break;
	case PAGE_TRAPS: refresh_traps(a, v); break;
	default: break;
	}
}

static void bench_opened(app8_state* a, app8_bench_view* v)
{
	ui_binding binding;
	uint32_t i;
	for (i = 0; i < 8; ++i)
	{
		a->sprite_rows[i].key = (uint64_t)i + 1;
	}
	for (i = 0; i < 7; ++i)
	{
		a->colour_rows[i].key = (uint64_t)i + 1;
	}
	for (i = 0; i < 3; ++i)
	{
		a->voice_rows[i].key = (uint64_t)i + 1;
	}
	memset(&binding, 0, sizeof binding);
	binding.fields = sprite_fields;
	binding.field_count = (uint32_t)(sizeof sprite_fields / sizeof sprite_fields[0]);
	binding.records = a->sprite_rows;
	binding.count = 8;
	binding.stride = (uint32_t)sizeof a->sprite_rows[0];
	(void)ui_bind(&v->view, B_SPRITES, binding);
	binding.fields = colour_fields;
	binding.field_count = (uint32_t)(sizeof colour_fields / sizeof colour_fields[0]);
	binding.records = a->colour_rows;
	binding.count = 7;
	binding.stride = (uint32_t)sizeof a->colour_rows[0];
	(void)ui_bind(&v->view, B_COLOURS, binding);
	binding.fields = voice_fields;
	binding.field_count = (uint32_t)(sizeof voice_fields / sizeof voice_fields[0]);
	binding.records = a->voice_rows;
	binding.count = 3;
	binding.stride = (uint32_t)sizeof a->voice_rows[0];
	(void)ui_bind(&v->view, B_VOICES, binding);
	if (a->machine != NULL)
	{
		refresh_memory(a, v);
	}
}

static void bench_pressed(app8_state* a, app8_bench_view* v, uint32_t id)
{
	switch (id)
	{
	case B_SOURCE:
	case B_DISASM:
		a->show_source = id == B_SOURCE;
		a->force_scroll_pc = true;
		app8_bench_refresh(true);
		break;
	case B_FOLLOW:
		a->force_scroll_pc = true;
		app8_bench_refresh(true);
		break;
	case B_ZP: jump_memory(a, v, 0x0000); break;
	case B_STACK: jump_memory(a, v, 0x0100); break;
	case B_SCREEN:
	{
		c64_debug_snapshot s;
		sys_mutex_lock_exclusive(&a->machine_lock);
		c64_machine_capture_debug(a->machine, &s);
		sys_mutex_unlock_exclusive(&a->machine_lock);
		jump_memory(a, v, s.screen_base);
		break;
	}
	case B_CODE_JUMP:
	{
		uint16_t pc;
		sys_mutex_lock_exclusive(&a->machine_lock);
		pc = c64_machine_registers(a->machine).pc;
		sys_mutex_unlock_exclusive(&a->machine_lock);
		jump_memory(a, v, pc);
		break;
	}
	case B_VIC: jump_memory(a, v, 0xD000); break;
	case B_COLOUR: jump_memory(a, v, 0xD800); break;
	case B_CLEAR:
		sys_mutex_lock_exclusive(&a->machine_lock);
		c64_machine_clear_breakpoints(a->machine);
		c64_machine_clear_watchpoints(a->machine);
		a->bp_count = 0;
		a->wp_count = 0;
		memset(&a->last_stop, 0, sizeof a->last_stop);
		sys_mutex_unlock_exclusive(&a->machine_lock);
		app8_bench_refresh(true);
		break;
	default: break;
	}
}

static void bench_toggled(app8_state* a, uint32_t id, bool on)
{
	switch (id)
	{
	case B_OVERLAYS:
		if ((sys_atomic_load_u32(&a->overlays) != 0) != on)
		{
			(void)app8_run_command(APP8_CMD_OVERLAYS);
		}
		break;
	case B_RAW:
		a->raw_ram = on;
		app8_bench_refresh(true);
		break;
	case B_TRACE:
		sys_mutex_lock_exclusive(&a->machine_lock);
		(void)c64_machine_set_trace_enabled(a->machine, on, TRACE_CAPACITY);
		sys_mutex_unlock_exclusive(&a->machine_lock);
		app8_bench_refresh(true);
		break;
	case B_BRK:
		sys_mutex_lock_exclusive(&a->machine_lock);
		c64_machine_set_break_on_brk(a->machine, on);
		sys_mutex_unlock_exclusive(&a->machine_lock);
		app8_bench_refresh(true);
		break;
	default: break;
	}
}

static uint32_t bench_heard(void* ctx, ui_view* view, const ui_event* e, ui_reply* reply)
{
	app8_state* a = (app8_state*)ctx;
	app8_bench_view* v = (app8_bench_view*)view;
	switch (e->type)
	{
	case UI_EV_OPENED: bench_opened(a, v); return UI_DONE;
	case UI_EV_COMMAND: return app8_run_command(e->id) ? UI_DONE : UI_DEFAULT;
	case UI_EV_PRESS:
		if (a->machine == NULL)
		{
			return UI_DONE;
		}
		bench_pressed(a, v, e->id);
		return UI_DONE;
	case UI_EV_TOGGLE:
		if (a->machine == NULL)
		{
			return UI_DONE;
		}
		bench_toggled(a, e->id, e->in.value != 0);
		return UI_DONE;
	case UI_EV_SELECT:
		if (e->id == B_TABS && e->in.value >= B_TAB_CODE && e->in.value <= B_TAB_TRAPS)
		{
			v->pages.shown = (uint32_t)(e->in.value - B_TAB_CODE);
			ui_update(view, B_PAGES);
			app8_bench_refresh(true);
			return UI_DONE;
		}
		return UI_DEFAULT;
	case UI_EV_OPEN:
		/* A line of the code that stands for an address: its breakpoint, toggled. */
		if (e->id == B_CODE && e->item >= 1 && e->item <= a->code_lines.count &&
		    a->code_lines.has_address[e->item - 1] != 0)
		{
			app8_toggle_breakpoint(a->code_lines.address[e->item - 1]);
			return UI_DONE;
		}
		return UI_DEFAULT;
	case UI_Q_LINE:
		if (e->id == B_CODE)
		{
			(void)ui_reply_text(reply, lines_at(&a->code_lines, e->item));
			return UI_ANSWERED;
		}
		if (e->id == B_TRAPS)
		{
			(void)ui_reply_text(reply, lines_at(&a->trap_lines, e->item));
			return UI_ANSWERED;
		}
		return UI_DEFAULT;
	case UI_EV_KEY:
		return app8_key(e->in.input.key, e->in.input.mods, e->in.input.kind == (uint16_t)UI_IN_KEY_DOWN) ? UI_DONE
		                                                                                                 : UI_DEFAULT;
	default: return UI_DEFAULT;
	}
}

/* ---- The menu bar and the message -------------------------------------------------------------------------------- */

static uint32_t menu_heard(void* ctx, ui_view* view, const ui_event* e, ui_reply* reply)
{
	(void)ctx;
	(void)view;
	(void)reply;
	switch (e->type)
	{
	case UI_EV_COMMAND: return app8_run_command(e->id) ? UI_DONE : UI_DEFAULT;
	default: return UI_DEFAULT;
	}
}

static uint32_t message_heard(void* ctx, ui_view* view, const ui_event* e, ui_reply* reply)
{
	app8_state* a = (app8_state*)ctx;
	(void)reply;
	switch (e->type)
	{
	case UI_EV_PRESS:
		if (e->id == M_OK)
		{
			ui_view_close(view);
			return UI_DONE;
		}
		return UI_DEFAULT;
	case UI_EV_CLOSED: a->message_open = false; return UI_DONE;
	case UI_EV_COMMAND: return app8_run_command(e->id) ? UI_DONE : UI_DEFAULT;
	default: return UI_DEFAULT;
	}
}

void app8_show_message(dd_string title, dd_string text)
{
	app8_state* a = app8();
	app8_message_view* v = &a->message_view;
	ui_window* w = pf_window_ui(APP8_WINDOW);
	ui_dialog_desc desc;
	const size_t n = text.len < sizeof v->text_buf - 1 ? text.len : sizeof v->text_buf - 1;
	if (w == NULL)
	{
		return;
	}
	if (a->message_open && ui_view_shown(&v->view))
	{
		memcpy(v->text_buf, text.p, n);
		v->text_buf[n] = 0;
		ui_update(&v->view, M_TEXT);
		return;
	}
	memset(v, 0, sizeof *v);
	memcpy(v->text_buf, text.p, n);
	v->text_buf[n] = 0;
	v->view.def = message_def;
	v->view.count = (uint32_t)(sizeof message_def / sizeof message_def[0]);
	v->view.size = (uint32_t)sizeof *v;
	v->view.name = cstr("message");
	memset(&desc, 0, sizeof desc);
	desc.title = title;
	desc.size.width = 460.0f;
	desc.flags = UI_DIALOG_MODAL;
	if (ui_dialog_show(w, &v->view, message_heard, a, &desc) == DD_OK)
	{
		a->message_open = true;
	}
}

/* ---- Showing them ------------------------------------------------------------------------------------------------ */

static dd_status show_view(ui_window* w, uint32_t slot, ui_view* view, const ui_def* def, uint32_t count, uint32_t size,
                           const char* name, ui_view_fn* fn)
{
	view->def = def;
	view->count = count;
	view->size = size;
	view->name = cstr(name);
	return ui_window_set_view(w, slot, view, fn, app8());
}

dd_status app8_views_open(ui_window* w)
{
	app8_state* a = app8();
	dd_status status;
	if (w == NULL)
	{
		return DD_INVALID_ARGUMENT;
	}
	ui_window_set_slots(w, (ui_slot_list){window_slots, sizeof window_slots / sizeof window_slots[0]});
	if (a->simple_width != 0)
	{
		ui_window_set_slot_size(w, APP8_SLOT_SIMPLE, (float)a->simple_width);
	}
	if (a->advanced_width != 0)
	{
		ui_window_set_slot_size(w, APP8_SLOT_ADVANCED, (float)a->advanced_width);
		a->set_advanced_width = a->advanced_width;
	}
	a->screen_view.canvas.wants = (uint32_t)(UI_CANVAS_KEYS | UI_CANVAS_POINTER | UI_CANVAS_SNAPSHOT);
	a->panel_view.canvas.wants = (uint32_t)UI_CANVAS_SNAPSHOT;
	a->bench_view.tabs.selected = B_TAB_CODE;
	a->bench_view.pages.shown = PAGE_CODE;
	a->bench_view.overlays.value = sys_atomic_load_u32(&a->overlays) != 0 ? (uint8_t)UI_CHECK_ON
	                                                                      : (uint8_t)UI_CHECK_OFF;
	(void)snprintf(a->bench_view.pause_text, sizeof a->bench_view.pause_text, "Pause");
	status = show_view(w, APP8_SLOT_MENU, &a->menu_view.view, menu_def,
	                   (uint32_t)(sizeof menu_def / sizeof menu_def[0]), (uint32_t)sizeof a->menu_view, "menu",
	                   menu_heard);
	if (status == DD_OK)
	{
		status = show_view(w, APP8_SLOT_SCREEN, &a->screen_view.view, screen_def,
		                   (uint32_t)(sizeof screen_def / sizeof screen_def[0]), (uint32_t)sizeof a->screen_view,
		                   "screen", screen_heard);
	}
	if (status == DD_OK)
	{
		status = show_view(w, APP8_SLOT_SIMPLE, &a->panel_view.view, panel_def,
		                   (uint32_t)(sizeof panel_def / sizeof panel_def[0]), (uint32_t)sizeof a->panel_view, "panel",
		                   panel_heard);
	}
	if (status == DD_OK)
	{
		status = show_view(w, APP8_SLOT_ADVANCED, &a->bench_view.view, bench_def,
		                   (uint32_t)(sizeof bench_def / sizeof bench_def[0]), (uint32_t)sizeof a->bench_view,
		                   "debugger", bench_heard);
	}
	if (status == DD_OK)
	{
		ui_window_set_focus(w, &a->screen_view.view);
	}
	return status;
}

void app8_fit_slots(void)
{
	fit_slots(app8());
}
