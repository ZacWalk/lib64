/* lib64 by Zac Walker
 *
 * app8bit's start and end, its tables - commands, menus, theme - and what they run, its settings, its title, and which
 * host key stands for which C64 key. The state every file of the app reaches through app8() is defined here.
 */

#include "app.h"

#include "libdesktop/platform/input.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/console.h"
#include "libdesktop/sys/heap.h"
#include "libdesktop/sys/known.h"
#include "libdesktop/sys/log.h"
#include "libdesktop/sys/settings.h"
#include "libdesktop/text/compare.h"

#include <stdio.h>
#include <string.h>

static app8_state app;

app8_state* app8(void)
{
	return &app;
}

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

/* ---- The tables -------------------------------------------------------------------------------------------------- */

enum
{
	MENU_BAR = APP8_MENU_BAR,
	MENU_FILE,
	MENU_MACHINE,
	MENU_DEBUG,
	MENU_INPUT,
	MENU_VIEW,
	MENU_HELP
};

/* The name names the command to an agent's run_command, whatever its text says: its menu's path, file_open. */
static const ui_command commands[APP8_COMMANDS] = {
	{.id = APP8_CMD_OPEN, .text = DD_STR("&Open..."), .name = DD_STR("file_open"), .keys = {UI_MOD_CTRL | 'O'}},
	{.id = APP8_CMD_EJECT,
     .text = DD_STR("&Eject Media"),
     .name = DD_STR("file_eject_media"),
     .keys = {UI_MOD_CTRL | 'E'}},
	/* Exit would end an agent's session, so it is the watching user's alone. */
	{.id = APP8_CMD_EXIT,
     .text = DD_STR("E&xit"),
     .name = DD_STR("file_exit"),
     .tier = UI_AGENT_TIER_REFUSED,
     .role = UI_COMMAND_ROLE_QUIT},
	/* A reset leaves a disk and a cartridge in, as the C64's power switch does. */
	{.id = APP8_CMD_RESET, .text = DD_STR("&Reset"), .name = DD_STR("machine_reset"), .keys = {UI_MOD_CTRL | 'R'}},
	{.id = APP8_CMD_PAUSE,
     .text = DD_STR("&Pause"),
     .name = DD_STR("machine_pause"),
     .keys = {UI_KEY_F1 + 8},
     .flags = UI_COMMAND_CHECKABLE | UI_COMMAND_NO_REPEAT},
	{.id = APP8_CMD_STEP_INTO,
     .text = DD_STR("Step &Into"),
     .name = DD_STR("debug_step_into"),
     .keys = {UI_MOD_CTRL | (UI_KEY_F1 + 9)}},
	{.id = APP8_CMD_STEP_OVER,
     .text = DD_STR("Step &Over"),
     .name = DD_STR("debug_step_over"),
     .keys = {UI_KEY_F1 + 9}},
	{.id = APP8_CMD_STEP_OUT,
     .text = DD_STR("Step O&ut"),
     .name = DD_STR("debug_step_out"),
     .keys = {UI_MOD_CTRL | UI_MOD_SHIFT | (UI_KEY_F1 + 9)}},
	{.id = APP8_CMD_STEP_FRAME,
     .text = DD_STR("Step &Frame"),
     .name = DD_STR("debug_step_frame"),
     .keys = {UI_MOD_SHIFT | (UI_KEY_F1 + 9)}},
	{.id = APP8_CMD_RELOAD,
     .text = DD_STR("&Reload Source"),
     .name = DD_STR("debug_reload"),
     .keys = {UI_MOD_CTRL | UI_MOD_SHIFT | 'R'}},
	{.id = APP8_CMD_CURSOR_KEYS,
     .text = DD_STR("&Cursor Keys"),
     .name = DD_STR("input_cursor_keys"),
     .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_JOYSTICK_1,
     .text = DD_STR("Joystick &1"),
     .name = DD_STR("input_joystick_1"),
     .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_JOYSTICK_2,
     .text = DD_STR("Joystick &2"),
     .name = DD_STR("input_joystick_2"),
     .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_VIEW_PLAY, .text = DD_STR("&Play"), .name = DD_STR("view_play"), .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_VIEW_SIMPLE,
     .text = DD_STR("&Simple Debugger"),
     .name = DD_STR("view_simple_debugger"),
     .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_VIEW_ADVANCED,
     .text = DD_STR("&Advanced Debugger"),
     .name = DD_STR("view_advanced_debugger"),
     .flags = UI_COMMAND_RADIO},
	{.id = APP8_CMD_VIEW_CYCLE,
     .text = DD_STR("&Cycle Debug Mode"),
     .name = DD_STR("view_debug_panel"),
     .keys = {UI_KEY_F1 + 10},
     .flags = UI_COMMAND_CHECKABLE},
	{.id = APP8_CMD_OVERLAYS,
     .text = DD_STR("Raster && Sprite &Overlays"),
     .name = DD_STR("view_overlays"),
     .flags = UI_COMMAND_CHECKABLE},
	{.id = APP8_CMD_HELP_KEYBOARD, .text = DD_STR("&Keyboard..."), .name = DD_STR("help_keyboard")},
	{.id = APP8_CMD_HELP_ABOUT,
     .text = DD_STR("&About..."),
     .name = DD_STR("help_about"),
     .keys = {UI_KEY_F12},
     .role = UI_COMMAND_ROLE_ABOUT},
};

/* Files first, then what the machine does, its input and view, and help last. */
static const ui_menu_entry bar_entries[] = {
	{.kind = UI_MENU_SUBMENU, .menu = MENU_FILE},  {.kind = UI_MENU_SUBMENU, .menu = MENU_MACHINE},
	{.kind = UI_MENU_SUBMENU, .menu = MENU_DEBUG}, {.kind = UI_MENU_SUBMENU, .menu = MENU_INPUT},
	{.kind = UI_MENU_SUBMENU, .menu = MENU_VIEW},  {.kind = UI_MENU_SUBMENU, .menu = MENU_HELP},
};

static const ui_menu_entry file_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_OPEN},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_EJECT},
	{.kind = UI_MENU_SEPARATOR},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_EXIT},
};

static const ui_menu_entry machine_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_RESET},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_PAUSE},
};

static const ui_menu_entry debug_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_STEP_INTO},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_STEP_OVER},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_STEP_OUT},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_STEP_FRAME},
	{.kind = UI_MENU_SEPARATOR},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_RELOAD},
};

static const ui_menu_entry input_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_CURSOR_KEYS},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_JOYSTICK_1},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_JOYSTICK_2},
};

static const ui_menu_entry view_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_VIEW_PLAY},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_VIEW_SIMPLE},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_VIEW_ADVANCED},
	{.kind = UI_MENU_SEPARATOR},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_VIEW_CYCLE},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_OVERLAYS},
};

static const ui_menu_entry help_entries[] = {
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_HELP_KEYBOARD},
	{.kind = UI_MENU_COMMAND, .command = APP8_CMD_HELP_ABOUT},
};

static const ui_menu menus[] = {
	{.id = MENU_BAR, .entries = bar_entries, .entry_count = sizeof bar_entries / sizeof bar_entries[0]},
	{.id = MENU_FILE,
     .text = DD_STR("&File"),
     .entries = file_entries,
     .entry_count = sizeof file_entries / sizeof file_entries[0]},
	{.id = MENU_MACHINE,
     .text = DD_STR("&Machine"),
     .entries = machine_entries,
     .entry_count = sizeof machine_entries / sizeof machine_entries[0]},
	{.id = MENU_DEBUG,
     .text = DD_STR("&Debug"),
     .entries = debug_entries,
     .entry_count = sizeof debug_entries / sizeof debug_entries[0]},
	{.id = MENU_INPUT,
     .text = DD_STR("&Input"),
     .entries = input_entries,
     .entry_count = sizeof input_entries / sizeof input_entries[0]},
	{.id = MENU_VIEW,
     .text = DD_STR("&View"),
     .entries = view_entries,
     .entry_count = sizeof view_entries / sizeof view_entries[0]},
	{.id = MENU_HELP,
     .text = DD_STR("&Help"),
     .entries = help_entries,
     .entry_count = sizeof help_entries / sizeof help_entries[0]},
};

static ui_color rgb(uint32_t r, uint32_t g, uint32_t b)
{
	return 0xFF000000u | (b << 16) | (g << 8) | r;
}

/* The debugger's palette, dark, for the whole window; the screen draws its own black ground. */
static void make_theme(ui_theme* t)
{
	memset(t, 0, sizeof *t);
	t->dark = 1;
	t->ground = rgb(22, 25, 31);
	t->panel = rgb(28, 32, 40);
	t->raised = rgb(30, 34, 42);
	t->text = rgb(232, 236, 244);
	t->text_muted = rgb(140, 148, 165);
	t->border = rgb(52, 58, 74);
	t->divider = rgb(46, 52, 66);
	t->header = rgb(34, 38, 48);
	t->accent = rgb(74, 144, 236);
	t->badge = rgb(46, 128, 78);
	t->badge_text = rgb(255, 255, 255);
	t->code[TXT_STYLE_NORMAL_TEXT] = rgb(232, 236, 244);
	t->code[TXT_STYLE_NORMAL_BKGND] = rgb(22, 25, 31);
}

static void make_tables(void)
{
	memset(&app.tables, 0, sizeof app.tables);
	make_theme(&app.theme);
	app.tables.name = cstr("lib64");
	app.tables.commands = commands;
	app.tables.command_count = APP8_COMMANDS;
	app.tables.command_states = app.command_states;
	app.tables.menus = menus;
	app.tables.menu_count = (uint32_t)(sizeof menus / sizeof menus[0]);
	app.tables.menu_bar = MENU_BAR;
	app.tables.theme = &app.theme;
}

uint32_t app8_command_for_chord(uint16_t chord)
{
	size_t i;
	if ((chord & UI_KEY_MASK) == 0)
	{
		return 0;
	}
	for (i = 0; i < sizeof commands / sizeof commands[0]; ++i)
	{
		uint32_t k;
		for (k = 0; k < UI_COMMAND_KEYS && commands[i].keys[k] != 0; ++k)
		{
			if (commands[i].keys[k] == chord)
			{
				return commands[i].id;
			}
		}
	}
	return 0;
}

const ui_command* app8_command_named(const char* name)
{
	size_t i;
	for (i = 0; i < sizeof commands / sizeof commands[0]; ++i)
	{
		if (commands[i].name.len == strlen(name) && memcmp(commands[i].name.p, name, commands[i].name.len) == 0)
		{
			return &commands[i];
		}
	}
	return NULL;
}

static void set_state(uint32_t command, bool disabled, bool checked)
{
	app.command_states[command - 1] = (uint8_t)((disabled ? UI_COMMAND_DISABLED : 0) |
	                                            (checked ? UI_COMMAND_CHECKED : 0));
}

void app8_update_commands(void)
{
	const app8_mode mode = (app8_mode)sys_atomic_load_u32(&app.mode);
	const app8_arrows arrows = (app8_arrows)sys_atomic_load_u32(&app.arrows);
	ui_window* w = pf_window_ui(APP8_WINDOW);
	set_state(APP8_CMD_EJECT, !app.cart_inserted && !app.disk_inserted, false);
	set_state(APP8_CMD_PAUSE, false, sys_atomic_load_u32(&app.paused) != 0);
	set_state(APP8_CMD_RELOAD, !app.last_open.valid, false);
	set_state(APP8_CMD_CURSOR_KEYS, false, arrows == APP8_CURSOR);
	set_state(APP8_CMD_JOYSTICK_1, false, arrows == APP8_JOYSTICK1);
	set_state(APP8_CMD_JOYSTICK_2, false, arrows == APP8_JOYSTICK2);
	set_state(APP8_CMD_VIEW_PLAY, false, mode == APP8_PLAY);
	set_state(APP8_CMD_VIEW_SIMPLE, false, mode == APP8_SIMPLE);
	set_state(APP8_CMD_VIEW_ADVANCED, false, mode == APP8_ADVANCED);
	set_state(APP8_CMD_VIEW_CYCLE, false, mode != APP8_PLAY);
	set_state(APP8_CMD_OVERLAYS, mode != APP8_ADVANCED, sys_atomic_load_u32(&app.overlays) != 0);
	if (w != NULL)
	{
		ui_commands_changed(w);
	}
}

/* ---- What the commands do ---------------------------------------------------------------------------------------- */

static void open_dialog(void)
{
	static const pf_file_filter filters[] = {
		{DD_STR("C64 Files"), DD_STR("*.asm;*.s;*.bas;*.prg;*.p00;*.t64;*.crt;*.sid;*.d64;*.d71;*.d81")},
		{DD_STR("Assembly Sources"), DD_STR("*.asm;*.s;*.a;*.6502")},
		{DD_STR("BASIC Sources"), DD_STR("*.bas")},
		{DD_STR("Programs"), DD_STR("*.prg;*.p00")},
		{DD_STR("Tapes"), DD_STR("*.t64")},
		{DD_STR("Cartridges"), DD_STR("*.crt")},
		{DD_STR("SID Tunes"), DD_STR("*.sid;*.psid")},
		{DD_STR("Disk Images"), DD_STR("*.d64;*.d71;*.d81")},
		{DD_STR("All Files"), DD_STR("*.*")},
	};
	pf_file_dialog dialog;
	dd_status status;
	memset(&dialog, 0, sizeof dialog);
	dialog.kind = (uint32_t)PF_DIALOG_OPEN;
	dialog.window = APP8_WINDOW;
	dialog.view = &app.screen_view.view;
	dialog.token = APP8_POST_OPEN;
	dialog.generation = app.screen_view.view.generation;
	dialog.title = cstr("Open");
	dialog.filters.p = filters;
	dialog.filters.len = sizeof filters / sizeof filters[0];
	status = pf_file_dialog_show(&dialog);
	if (status != DD_OK && status != DD_LIMIT)
	{
		app8_report_c("The system's file dialog could not be shown.");
	}
}

static const char keyboard_help[] = "Emulated C64 keys\n\n"
									"Keys are mapped by position, so Shift types the C64's own shifted symbols.\n\n"
									"Esc: RUN/STOP\n"
									"Page Up: RESTORE (with Esc held: RUN/STOP+RESTORE)\n"
									"Tab: the Commodore key\n"
									"Ctrl: CTRL\n"
									"` (backtick): left arrow\n"
									"Home: CLR/HOME\n"
									"Backspace or Delete: INST/DEL\n"
									"' (quote): colon\n"
									"[ and ]: @ and *\n"
									"\\ (backslash): up arrow\n"
									"Page Down: equals sign\n"
									"End: pound sign\n"
									"F1 to F8: the C64's function keys\n"
									"Arrow keys: the cursor keys, or a joystick (Input menu)\n"
									"Space: space, and fire with a joystick\n\n"
									"Shortcuts\n\n"
									"Ctrl+O: open a file\n"
									"Ctrl+E: eject media\n"
									"Ctrl+R: reset, leaving media in\n"
									"Ctrl+Shift+R: reload current source\n"
									"F9: pause or resume\n"
									"F10: step over (Ctrl: step into, Shift: +1 frame, Ctrl+Shift: step out)\n"
									"F11: cycle view mode (Play / Simple / Advanced)\n"
									"F12: about lib64";

static const char about_text[] =
	"lib64\n\nA Commodore 64 emulator.\n\n"
	"Open or drop a .ASM, .BAS, .PRG, .P00, .T64, .CRT, .SID, .D64, .D71 or .D81 file, or pass one on the command "
	"line.\n"
	"A .SID tune opens in a player screen: 1-9 select a sub-tune and X stops playback.\n"
	"Use the Input menu to point the arrow keys at the C64 cursor keys or at joystick port 1 or 2.";

static void cycle_mode(void)
{
	switch ((app8_mode)sys_atomic_load_u32(&app.mode))
	{
	case APP8_PLAY: app8_set_mode(APP8_SIMPLE); break;
	case APP8_SIMPLE: app8_set_mode(APP8_ADVANCED); break;
	case APP8_ADVANCED: app8_set_mode(APP8_PLAY); break;
	}
}

static void toggle_overlays(void)
{
	sys_atomic_store_u32(&app.overlays, sys_atomic_load_u32(&app.overlays) != 0 ? 0u : 1u);
	app8_update_commands();
	app8_redraw_panel();
	ui_update(&app.screen_view.view, 0);
}

static bool command_of(uint32_t id, app8_command* out)
{
	if (id < (uint32_t)APP8_CMD_OPEN || id > (uint32_t)APP8_CMD_HELP_ABOUT)
	{
		return false;
	}
	*out = (app8_command)id;
	return true;
}

bool app8_run_command(uint32_t id)
{
	app8_command command;
	if (!command_of(id, &command))
	{
		return false;
	}
	switch (command)
	{
	case APP8_CMD_OPEN: open_dialog(); break;
	case APP8_CMD_EJECT: app8_eject_media(); break;
	case APP8_CMD_EXIT: (void)pf_window_close(APP8_WINDOW); break;
	case APP8_CMD_RESET: app8_reset_machine(); break;
	case APP8_CMD_PAUSE: app8_toggle_pause(); break;
	case APP8_CMD_STEP_INTO: app8_step_into(); break;
	case APP8_CMD_STEP_OVER: app8_step_over(); break;
	case APP8_CMD_STEP_OUT: app8_step_out(); break;
	case APP8_CMD_STEP_FRAME: app8_step_frame(); break;
	case APP8_CMD_RELOAD: app8_reload_source(); break;
	case APP8_CMD_CURSOR_KEYS: app8_set_arrows(APP8_CURSOR); break;
	case APP8_CMD_JOYSTICK_1: app8_set_arrows(APP8_JOYSTICK1); break;
	case APP8_CMD_JOYSTICK_2: app8_set_arrows(APP8_JOYSTICK2); break;
	case APP8_CMD_VIEW_PLAY: app8_set_mode(APP8_PLAY); break;
	case APP8_CMD_VIEW_SIMPLE: app8_set_mode(APP8_SIMPLE); break;
	case APP8_CMD_VIEW_ADVANCED: app8_set_mode(APP8_ADVANCED); break;
	case APP8_CMD_VIEW_CYCLE: cycle_mode(); break;
	case APP8_CMD_OVERLAYS: toggle_overlays(); break;
	case APP8_CMD_HELP_KEYBOARD: app8_show_message(cstr("Keyboard"), cstr(keyboard_help)); break;
	case APP8_CMD_HELP_ABOUT: app8_show_message(cstr("About lib64"), cstr(about_text)); break;
	}
	return true;
}

void app8_toggle_pause(void)
{
	const bool now_paused = sys_atomic_load_u32(&app.paused) == 0;
	if (!now_paused)
	{
		sys_atomic_store_u32(&app.resume_skip_bp, 1);
	}
	sys_atomic_store_u32(&app.paused, now_paused ? 1u : 0u);
	app8_update_title();
	app8_update_commands();
	app8_redraw_panel();
}

void app8_set_arrows(app8_arrows arrows)
{
	sys_atomic_store_u32(&app.arrows, (uint32_t)arrows);
	if (arrows == APP8_CURSOR)
	{
		sys_atomic_store_u32(&app.joystick, 0);
		sys_atomic_store_u32(&app.taps, 0);
	}
	app8_update_title();
	app8_update_commands();
}

void app8_set_mode(app8_mode mode)
{
	ui_window* w = pf_window_ui(APP8_WINDOW);
	sys_atomic_store_u32(&app.mode, (uint32_t)mode);
	if (mode != APP8_PLAY && app.machine != NULL)
	{
		sys_mutex_lock_exclusive(&app.machine_lock);
		app8_capture_frame_locked();
		sys_mutex_unlock_exclusive(&app.machine_lock);
	}
	if (w != NULL)
	{
		ui_window_show_slot(w, APP8_SLOT_SIMPLE, mode == APP8_SIMPLE);
		ui_window_show_slot(w, APP8_SLOT_ADVANCED, mode == APP8_ADVANCED);
		app8_fit_slots();
		app8_present_frame();
		if (mode == APP8_ADVANCED)
		{
			app8_bench_refresh(true);
		}
		ui_update(&app.screen_view.view, 0);
	}
	app8_update_title();
	app8_update_commands();
}

/* ---- The title and messages -------------------------------------------------------------------------------------- */

void app8_update_title(void)
{
	char title[400];
	const char* input;
	switch ((app8_arrows)sys_atomic_load_u32(&app.arrows))
	{
	case APP8_JOYSTICK1: input = " [Joystick 1]"; break;
	case APP8_JOYSTICK2: input = " [Joystick 2]"; break;
	case APP8_CURSOR:
	default: input = " [Keyboard]"; break;
	}
	(void)snprintf(title, sizeof title, "lib64 - %s%s%s%s", app.media[0] != 0 ? app.media : "no media", input,
	               sys_atomic_load_u32(&app.paused) != 0 ? " - Paused" : "",
	               sys_atomic_load_u32(&app.audio_ok) != 0 ? "" : " (no audio)");
	if (pf_window_exists(APP8_WINDOW))
	{
		(void)pf_window_set_title(APP8_WINDOW, cstr(title));
	}
}

void app8_print(dd_string line)
{
	(void)sys_stream_write(SYS_STREAM_OUT, dd_string_bytes(line), NULL);
}

void app8_report(dd_string message)
{
	if (message.len == 0)
	{
		return;
	}
	if (pf_is_running() && pf_log() != NULL)
	{
		sys_log_write(pf_log(), SYS_LOG_MESSAGE, cstr("lib64"), message);
	}
	/* A window out of sight shows nobody a dialog: an agent hears what went wrong from its tool's answer. */
	if (!app.unseen && pf_window_exists(APP8_WINDOW))
	{
		app8_show_message(cstr("lib64"), message);
		return;
	}
	if (!pf_is_running())
	{
		(void)sys_stream_write(SYS_STREAM_ERR, dd_string_bytes(message), NULL);
		(void)sys_stream_write(SYS_STREAM_ERR, dd_string_bytes(cstr("\n")), NULL);
	}
}

void app8_report_c(const char* message)
{
	app8_report(cstr(message));
}

/* ---- Keys -------------------------------------------------------------------------------------------------------- */

/* The C64 key a host key stands for, by where it sits, as VICE maps them: letters and digits are themselves and the
   punctuation around them the C64's in the same places; Escape is RUN/STOP, Tab the Commodore key, and Up and Left the
   C64's shifted cursor keys. */
static bool c64_key_for(uint16_t key, c64_key* out)
{
	if ((key >= (uint16_t)'0' && key <= (uint16_t)'9') || (key >= (uint16_t)'A' && key <= (uint16_t)'Z'))
	{
		return c64_key_for_character((uint32_t)key, out);
	}
	switch (key)
	{
	case UI_KEY_COMMA: *out = C64_KEY_COMMA; return true;
	case UI_KEY_PERIOD: *out = C64_KEY_PERIOD; return true;
	case UI_KEY_SLASH: *out = C64_KEY_SLASH; return true;
	case UI_KEY_SEMICOLON: *out = C64_KEY_SEMICOLON; return true;
	case UI_KEY_MINUS: *out = C64_KEY_MINUS; return true;
	case UI_KEY_EQUALS: *out = C64_KEY_PLUS; return true;
	case UI_KEY_GRAVE: *out = C64_KEY_LEFT_ARROW; return true;
	case UI_KEY_QUOTE: *out = C64_KEY_COLON; return true;
	case UI_KEY_LEFT_BRACKET: *out = C64_KEY_AT; return true;
	case UI_KEY_RIGHT_BRACKET: *out = C64_KEY_ASTERISK; return true;
	case UI_KEY_BACKSLASH:
	case PF_KEY_OEM_102: *out = C64_KEY_UP_ARROW; return true;
	case UI_KEY_PAGE_DOWN: *out = C64_KEY_EQUALS; return true;
	case UI_KEY_END: *out = C64_KEY_POUND; return true;
	case UI_KEY_ENTER: *out = C64_KEY_RETURN; return true;
	case UI_KEY_SPACE: *out = C64_KEY_SPACE; return true;
	case UI_KEY_BACKSPACE:
	case UI_KEY_DELETE: *out = C64_KEY_INST_DEL; return true;
	case UI_KEY_SHIFT: *out = C64_KEY_LEFT_SHIFT; return true;
	case UI_KEY_CONTROL: *out = C64_KEY_CTRL; return true;
	case UI_KEY_TAB: *out = C64_KEY_COMMODORE; return true;
	case UI_KEY_ESCAPE: *out = C64_KEY_RUN_STOP; return true;
	case UI_KEY_HOME: *out = C64_KEY_CLR_HOME; return true;
	case UI_KEY_DOWN: *out = C64_KEY_CURSOR_DOWN; return true;
	case UI_KEY_RIGHT: *out = C64_KEY_CURSOR_RIGHT; return true;
	case UI_KEY_UP: *out = C64_KEY_CURSOR_UP; return true;
	case UI_KEY_LEFT: *out = C64_KEY_CURSOR_LEFT; return true;
	case UI_KEY_F1: *out = C64_KEY_F1; return true;
	case UI_KEY_F1 + 1: *out = C64_KEY_F2; return true;
	case UI_KEY_F1 + 2: *out = C64_KEY_F3; return true;
	case UI_KEY_F1 + 3: *out = C64_KEY_F4; return true;
	case UI_KEY_F1 + 4: *out = C64_KEY_F5; return true;
	case UI_KEY_F1 + 5: *out = C64_KEY_F6; return true;
	case UI_KEY_F1 + 6: *out = C64_KEY_F7; return true;
	case UI_KEY_F1 + 7: *out = C64_KEY_F8; return true;
	default: return false;
	}
}

static uint8_t joystick_bit(uint16_t key)
{
	switch (key)
	{
	case UI_KEY_UP: return (uint8_t)C64_JOYSTICK_UP;
	case UI_KEY_DOWN: return (uint8_t)C64_JOYSTICK_DOWN;
	case UI_KEY_LEFT: return (uint8_t)C64_JOYSTICK_LEFT;
	case UI_KEY_RIGHT: return (uint8_t)C64_JOYSTICK_RIGHT;
	case UI_KEY_SPACE: return (uint8_t)C64_JOYSTICK_FIRE;
	default: return 0;
	}
}

static void release_key(uint16_t key)
{
	uint32_t i;
	const uint8_t bit = joystick_bit(key);
	if (bit != 0)
	{
		uint32_t seen = sys_atomic_load_u32(&app.joystick);
		while (!sys_atomic_compare_exchange_u32(&app.joystick, &seen, seen & ~(uint32_t)bit))
		{
		}
	}
	for (i = 0; i < app.held_count; ++i)
	{
		if (app.held_keys[i].key == key)
		{
			const c64_key c64 = (c64_key)app.held_keys[i].c64;
			app.held_count -= 1;
			app.held_keys[i] = app.held_keys[app.held_count];
			app8_send_key(c64, false);
			return;
		}
	}
}

static void or_atomic(uint32_t* p, uint32_t bits)
{
	uint32_t seen = sys_atomic_load_u32(p);
	while (!sys_atomic_compare_exchange_u32(p, &seen, seen | bits))
	{
	}
}

bool app8_key(uint16_t key, uint16_t mods, bool down)
{
	const bool repeat = (mods & UI_MOD_REPEAT) != 0;
	c64_key c64;
	uint32_t command;
	uint32_t i;
	if (!down)
	{
		if (key == (uint16_t)UI_KEY_PAGE_UP)
		{
			app.restore_sent = false;
		}
		release_key(key);
		return false;
	}
	/* Alt's chords belong to the window and its menus, not the C64's matrix. */
	if ((mods & UI_MOD_ALT) != 0 || app.machine == NULL)
	{
		return false;
	}
	/* The commands' keys come before the C64's, as the menus' accelerators did. */
	command = app8_command_for_chord((uint16_t)((mods & UI_MOD_MASK) | key));
	if (command != 0)
	{
		const ui_command* c = &commands[command - 1];
		if (repeat && (c->flags & UI_COMMAND_NO_REPEAT) != 0)
		{
			return true;
		}
		if ((app.command_states[command - 1] & (UI_COMMAND_DISABLED | UI_COMMAND_HIDDEN)) == 0)
		{
			(void)app8_run_command(command);
		}
		return true;
	}
	if (key == (uint16_t)UI_KEY_PAGE_UP)
	{
		if (!repeat && !app.restore_sent)
		{
			app.restore_sent = true;
			sys_mutex_lock_exclusive(&app.machine_lock);
			c64_machine_press_restore(app.machine);
			sys_mutex_unlock_exclusive(&app.machine_lock);
		}
		return true;
	}
	if ((app8_arrows)sys_atomic_load_u32(&app.arrows) != APP8_CURSOR)
	{
		const uint8_t bit = joystick_bit(key);
		if (bit != 0)
		{
			or_atomic(&app.joystick, bit);
			if (sys_atomic_load_u32(&app.paused) == 0)
			{
				or_atomic(&app.taps, bit);
			}
			if (key != (uint16_t)UI_KEY_SPACE)
			{
				return true;
			}
		}
	}
	if (!c64_key_for(key, &c64))
	{
		return false;
	}
	for (i = 0; i < app.held_count; ++i)
	{
		if (app.held_keys[i].key == key)
		{
			return true;
		}
	}
	/* A key that cannot be tracked is not pressed, since its release could not be sent. */
	if (app.held_count >= (uint32_t)(sizeof app.held_keys / sizeof app.held_keys[0]))
	{
		return true;
	}
	app.held_keys[app.held_count].key = key;
	app.held_keys[app.held_count].c64 = (uint32_t)c64;
	app.held_count += 1;
	app8_send_key(c64, true);
	return true;
}

void app8_release_all_keys(void)
{
	app.held_count = 0;
	app.restore_sent = false;
	sys_atomic_store_u32(&app.joystick, 0);
	sys_atomic_store_u32(&app.taps, 0);
	sys_atomic_store_u32(&app.agent_joy1, 0);
	sys_atomic_store_u32(&app.agent_joy2, 0);
	if (app.machine != NULL)
	{
		sys_mutex_lock_exclusive(&app.machine_lock);
		c64_machine_clear_keys(app.machine);
		sys_mutex_unlock_exclusive(&app.machine_lock);
	}
}

/* ---- Settings ---------------------------------------------------------------------------------------------------- */

static app8_mode mode_named(dd_string text)
{
	if (txt_icmp(text, cstr("simple")) == 0)
	{
		return APP8_SIMPLE;
	}
	if (txt_icmp(text, cstr("advanced")) == 0)
	{
		return APP8_ADVANCED;
	}
	return APP8_PLAY;
}

static const char* mode_name(app8_mode mode)
{
	switch (mode)
	{
	case APP8_PLAY: return "play";
	case APP8_SIMPLE: return "simple";
	case APP8_ADVANCED: return "advanced";
	}
	return "play";
}

/* The panel's widths, the mode and the overlays, where they have always been kept, and the window's place. A window out
   of sight leaves the user's settings alone. */
static void load_settings(pf_placement* placement)
{
	sys_settings* st = pf_settings();
	const dd_string panel = cstr("panel");
	const dd_string window = cstr("window");
	uint8_t text[32];
	dd_string value;
	int32_t v = 0;
	bool flag = false;
	app.settings_mode = (uint32_t)APP8_PLAY;
	app.settings_overlays = true;
	memset(placement, 0, sizeof *placement);
	if (app.unseen || st == NULL)
	{
		return;
	}
	app.settings_available = true;
	if (sys_settings_get_i32(st, panel, cstr("width"), &v) && v > 0)
	{
		app.simple_width = (uint32_t)v;
	}
	if (sys_settings_get_i32(st, panel, cstr("adv_width"), &v) && v > 0)
	{
		app.advanced_width = (uint32_t)v;
		app.advanced_user_sized = true;
	}
	if (sys_settings_get_bool(st, panel, cstr("overlays"), &flag))
	{
		app.settings_overlays = flag;
	}
	if (sys_settings_get_text(st, panel, cstr("mode"), dd_slice_u8_make(text, sizeof text), &value, NULL) == DD_OK &&
	    value.len != 0)
	{
		app.settings_mode = (uint32_t)mode_named(value);
	}
	else if (sys_settings_get_bool(st, panel, cstr("visible"), &flag))
	{
		app.settings_mode = (uint32_t)(flag ? APP8_SIMPLE : APP8_PLAY);
	}
	if (sys_settings_get_i32(st, window, cstr("left"), &placement->bounds.left) &&
	    sys_settings_get_i32(st, window, cstr("top"), &placement->bounds.top) &&
	    sys_settings_get_i32(st, window, cstr("right"), &placement->bounds.right) &&
	    sys_settings_get_i32(st, window, cstr("bottom"), &placement->bounds.bottom) &&
	    placement->bounds.right > placement->bounds.left && placement->bounds.bottom > placement->bounds.top)
	{
		(void)sys_settings_get_bool(st, window, cstr("maximised"), &placement->maximised);
		placement->valid = true;
	}
}

void app8_save_settings(void)
{
	sys_settings* st = pf_settings();
	ui_window* w = pf_window_ui(APP8_WINDOW);
	const dd_string panel = cstr("panel");
	const dd_string window = cstr("window");
	const app8_mode mode = (app8_mode)sys_atomic_load_u32(&app.mode);
	pf_window_info info;
	if (w == NULL)
	{
		return;
	}
	app.end_session_saved = true;
	if (app.headless || app.agent || !app.settings_available || st == NULL)
	{
		return;
	}
	(void)sys_settings_set_i32(st, panel, cstr("width"), (int32_t)ui_window_slot_size(w, APP8_SLOT_SIMPLE));
	/* A width the app did not give the workbench is the user's, kept from now on. */
	if (app.set_advanced_width != 0 && (uint32_t)ui_window_slot_size(w, APP8_SLOT_ADVANCED) != app.set_advanced_width)
	{
		app.advanced_user_sized = true;
	}
	if (app.advanced_user_sized)
	{
		(void)sys_settings_set_i32(st, panel, cstr("adv_width"), (int32_t)ui_window_slot_size(w, APP8_SLOT_ADVANCED));
	}
	(void)sys_settings_set_text(st, panel, cstr("mode"), cstr(mode_name(mode)));
	(void)sys_settings_set_bool(st, panel, cstr("visible"), mode != APP8_PLAY);
	(void)sys_settings_set_bool(st, panel, cstr("overlays"), sys_atomic_load_u32(&app.overlays) != 0);
	if (pf_window_get(APP8_WINDOW, &info) == DD_OK && info.placement.valid)
	{
		(void)sys_settings_set_i32(st, window, cstr("left"), info.placement.bounds.left);
		(void)sys_settings_set_i32(st, window, cstr("top"), info.placement.bounds.top);
		(void)sys_settings_set_i32(st, window, cstr("right"), info.placement.bounds.right);
		(void)sys_settings_set_i32(st, window, cstr("bottom"), info.placement.bounds.bottom);
		(void)sys_settings_set_bool(st, window, cstr("maximised"), info.placement.maximised);
	}
}

/* ---- The run ----------------------------------------------------------------------------------------------------- */

static bool switch_named(dd_string part, const char* name)
{
	dd_string body = part;
	if (body.len > 2 && body.p[0] == '-' && body.p[1] == '-')
	{
		body = dd_string_make(body.p + 2, body.len - 2);
	}
	else if (body.len > 1 && (body.p[0] == '-' || body.p[0] == '/'))
	{
		body = dd_string_make(body.p + 1, body.len - 1);
	}
	else
	{
		return false;
	}
	return txt_icmp(body, cstr(name)) == 0;
}

/* -test, an agent's switches, and the file to start with: the first argument that is no switch. */
static void read_command_line(dd_view_string args)
{
	ui_agent_command_line line = {0};
	size_t i;
	app.start_path[0] = 0;
	for (i = 1; i < args.len; ++i)
	{
		const dd_string part = args.p[i];
		if (part.len == 0 || ui_agent_command_line_read(&line, part))
		{
			continue;
		}
		if (switch_named(part, "test"))
		{
			app.headless = true;
		}
		else if (app.start_path[0] == 0 && part.p[0] != '-' && part.len < sizeof app.start_path)
		{
			memcpy(app.start_path, part.p, part.len);
			app.start_path[part.len] = 0;
		}
	}
	app.agent = ui_agent_command_line_wanted(&line);
	ui_agent_command_line_options(&line, &app.agent_options);
	app.unseen = app.headless || (app.agent && app.agent_options.presence != (uint32_t)UI_AGENT_PRESENCE_VISIBLE);
}

void app8_system_heard(void* ctx, pf_system_event event)
{
	(void)ctx;
	switch (event)
	{
	case PF_SYS_SESSION_ENDING: app8_save_settings(); break;
	case PF_SYS_SUSPENDING: app8_audio_stop(); break;
	case PF_SYS_RESUMED:
		if (!app.unseen)
		{
			app8_audio_start();
		}
		break;
	case PF_SYS_OPTIONS_CHANGED:
	case PF_SYS_SCREEN_LOCKED:
	case PF_SYS_SCREEN_UNLOCKED:
	case PF_SYS_DEVICES_CHANGED:
	case PF_SYS_SCREENS_CHANGED:
	case PF_SYS_CLIPBOARD_CHANGED:
	case PF_SYS_APPEARANCE_CHANGED:
	case PF_SYS_GRAPHICS_DEVICE_LOST: break;
	}
}

static int32_t panel_room(app8_mode mode)
{
	switch (mode)
	{
	case APP8_PLAY: return 0;
	case APP8_SIMPLE: return (int32_t)(app.simple_width != 0 ? app.simple_width : APP8_SIMPLE_DEFAULT) + APP8_SPLITTER;
	case APP8_ADVANCED:
		return (int32_t)(app.advanced_width != 0 ? app.advanced_width : APP8_ADVANCED_DEFAULT) + APP8_SPLITTER;
	}
	return 0;
}

static dd_status open_window(const pf_placement* placement)
{
	pf_window_desc desc;
	const app8_mode mode = (app8_mode)sys_atomic_load_u32(&app.mode);
	memset(&desc, 0, sizeof desc);
	desc.title = cstr("lib64");
	desc.size.width = C64_FRAME_WIDTH * 2 + panel_room(mode) + 96;
	desc.size.height = C64_FRAME_HEIGHT * 2 + 80 + APP8_MENU_RESERVE;
	/* The least client holds the picture at its own pixels beside the splitter, under the menu bar. */
	desc.min_size.width = C64_FRAME_WIDTH + APP8_SPLITTER;
	desc.min_size.height = C64_FRAME_HEIGHT + APP8_MENU_RESERVE;
	desc.flags = (uint32_t)PF_WINDOW_ACCEPTS_DROPS | (app.unseen ? (uint32_t)PF_WINDOW_OFFSCREEN : 0u);
	desc.placement = *placement;
	return pf_window_open(APP8_WINDOW, &desc);
}

static dd_status app_start(void* ctx, const pf_start* start)
{
	pf_placement placement;
	ui_window* w;
	dd_status status;
	char machine_error[256] = "The machine could not be made.";
	(void)ctx;
	read_command_line(start->args);
	load_settings(&placement);
	sys_atomic_store_u32(&app.mode, (uint32_t)(app.headless ? APP8_SIMPLE : (app8_mode)app.settings_mode));
	sys_atomic_store_u32(&app.overlays, app.settings_overlays ? 1u : 0u);
	sys_atomic_store_u32(&app.arrows, (uint32_t)APP8_CURSOR);
	app.show_source = true;
	app.force_scroll_pc = true;
	status = app8_machine_begin(machine_error, sizeof machine_error);
	if (status != DD_OK)
	{
		if (app.unseen)
		{
			(void)sys_console_write_text(SYS_STREAM_ERR, cstr(machine_error), NULL);
			(void)sys_console_write_text(SYS_STREAM_ERR, cstr("\n"), NULL);
		}
		else
		{
			pf_fatal(cstr(machine_error));
		}
		return status;
	}
	status = open_window(&placement);
	if (status != DD_OK)
	{
		return status;
	}
	w = pf_window_ui(APP8_WINDOW);
	status = app8_views_open(w);
	if (status != DD_OK)
	{
		return status;
	}
	(void)pf_system_listen(app8_system_heard, NULL);
	if (!app.unseen)
	{
		app8_audio_start();
	}
	status = app8_thread_start();
	if (status != DD_OK)
	{
		app8_report_c("Failed to start the emulation worker.");
		return status;
	}
	app8_set_mode((app8_mode)sys_atomic_load_u32(&app.mode));
	app8_update_title();
	if (app.start_path[0] != 0)
	{
		app8_report(app8_load_file(cstr(app.start_path)));
	}
	if (app.headless)
	{
		app8_test_begin();
	}
	return DD_OK;
}

static void app_stop(void* ctx)
{
	(void)ctx;
	app8_save_settings();
	(void)pf_system_listen(NULL, NULL);
	app8_thread_stop();
	app8_audio_stop();
}

/* Where the settings and the log are kept: the app's roaming folder, for a window the user sees. A run out of sight
   is given no name, so it keeps no files: its log is in memory alone, its settings and the GPU's crash marker last for
   the run, and nothing of the user's is read or written. */
static bool roaming_folder(char* storage, size_t cap, dd_string* out)
{
	uint8_t folder[1600];
	dd_string base;
	int n;
	if (sys_known_folder_path(SYS_KNOWN_ROAMING_APP_DATA, dd_slice_u8_make(folder, sizeof folder), &base, NULL) !=
	        DD_OK ||
	    base.len == 0)
	{
		return false;
	}
	n = snprintf(storage, cap, "%.*s/lib64", (int)base.len, (const char*)base.p);
	if (n <= 0 || (size_t)n >= cap)
	{
		return false;
	}
	*out = dd_string_make((const uint8_t*)storage, (size_t)n);
	return true;
}

/* Whether the process's command line asks for a window out of sight: -test, or an agent's session that does not ask to
   be seen. Its switches are ASCII, so the bytes main is given serve, whatever their encoding. */
bool app8_unseen_run(int argc, char* const* argv)
{
	ui_agent_command_line line = {0};
	ui_agent_options options;
	int i;
	for (i = 1; i < argc; ++i)
	{
		const dd_string part = cstr(argv[i]);
		if (part.len == 0)
		{
			continue;
		}
		if (switch_named(part, "test"))
		{
			return true;
		}
		(void)ui_agent_command_line_read(&line, part);
	}
	ui_agent_command_line_options(&line, &options);
	return ui_agent_command_line_wanted(&line) && options.presence != (uint32_t)UI_AGENT_PRESENCE_VISIBLE;
}

int main(int argc, char** argv)
{
	static char folder[1700];
	pf_config config;
	pf_app callbacks;
	dd_string data_folder;
	int code;
	memset(&app, 0, sizeof app);
	app.alloc = sys_heap_allocator();
	app.exit_code = 0;
	dd_arena_init_growable(&app.scratch, app.alloc, (size_t)256 * 1024);
	make_tables();
	memset(&config, 0, sizeof config);
	config.alloc = app.alloc;
	config.render = PF_RENDER_SOFTWARE_DEFAULT;
	config.ui = &app.tables;
	config.agent = app8_agent_app();
	if (!app8_unseen_run(argc, argv))
	{
		config.name = cstr("lib64");
	}
	if (config.name.len != 0 && roaming_folder(folder, sizeof folder, &data_folder))
	{
		config.data_place = (uint32_t)PF_DATA_FOLDER;
		config.data_folder = data_folder;
	}
	memset(&callbacks, 0, sizeof callbacks);
	callbacks.ctx = &app;
	callbacks.start = app_start;
	callbacks.stop = app_stop;
	code = pf_run(&config, &callbacks);
	app8_machine_end();
	dd_arena_free(&app.scratch);
	return code != 0 ? code : app.exit_code;
}
