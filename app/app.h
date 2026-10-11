#ifndef APP8_APP_H
#define APP8_APP_H

/* lib64 by Zac Walker
 *
 * app8bit, lib64's Commodore 64 for Windows, Linux and macOS, in C17 on libdesktop's views (dd's docs/apps.md): one
 * window whose slots show the menu bar, the C64's screen and, in the debugger modes, the Simple panel or the Advanced
 * workbench. The emulator is a byte-in, byte-out library reached through its public headers alone: this program owns
 * media and source files, which host key stands for which C64 key, presentation, menus, settings, the agent's tools,
 * and the emulator's thread and its audio clock.
 *
 * Its state is one struct, static, reached through app8(): main.c defines it. The machine is shared by the emulator's
 * thread and the window's thread under machine_lock; everything else belongs to the window's thread, but for the flags
 * the emulator's thread reads and writes atomically and the frame handoff under frame_lock. Where both locks are held,
 * machine_lock is taken first; nothing is taken inside frame_lock.
 */

#include "lib64/assembler.h"
#include "lib64/basic.h"
#include "lib64/debug.h"
#include "lib64/keyboard.h"
#include "lib64/listing.h"
#include "lib64/machine.h"
#include "lib64/media.h"
#include "lib64/sid.h"
#include "lib64/video.h"

#include "libdesktop/platform.h"
#include "libdesktop/sys/sync.h"
#include "libdesktop/sys/thread.h"
#include "libdesktop/text/json.h"
#include "libdesktop/ui.h"

#include <stddef.h>
#include <stdint.h>

/* ---- Constants --------------------------------------------------------------------------------------------------- */

enum
{
	APP8_WINDOW = 1,
	APP8_PIXELS = C64_FRAME_WIDTH * C64_FRAME_HEIGHT,
	APP8_SAMPLE_RATE = 44100,
	APP8_AUDIO_BLOCKS = 4,
	APP8_PCM = 4096,                  /* the samples a frame's sound may take */
	APP8_MAX_FILE = 16 * 1024 * 1024, /* the largest file the app opens */
	APP8_PANEL_COLUMNS = 31,          /* the Simple panel's widest line, in characters */
	APP8_MAX_START_FRAMES = 600,      /* the most frames a file's start may take: the boot, then typing LOAD and RUN */
	APP8_PATH = 2048,
	APP8_NAME = 64,
	APP8_EXPR = 64,
	APP8_ERROR = 512,
	APP8_ASM_ERRORS = 32,
	APP8_SEGMENTS = 64,
	APP8_UNRESOLVED = 8,
	APP8_UNRESOLVED_TEXT = 256, /* a trap's note whole: its kind, its expression and why it did not resolve */
	APP8_SNAPSHOTS = 16,
	APP8_WAITS = 8,
	APP8_LINES = 1024,           /* the lines a code or traps view holds */
	APP8_LINE_TEXT = 128 * 1024, /* their text */
	APP8_LINE_MAX = 240,         /* the longest line kept */
	APP8_PANEL_W = 40 * 8 + 2,   /* the Simple panel's picture: 40 characters, 64 lines, at the ROM's own size */
	APP8_PANEL_H = 64 * 8 + 2,
	APP8_BADGE_W = 128, /* the overlay's labels: ten of up to sixteen characters */
	APP8_BADGE_H = 10 * 8,
	APP8_BADGES = 10,
	APP8_SPLITTER = 5,         /* the slots' splitter, in dips (the theme's) */
	APP8_SIMPLE_DEFAULT = 504, /* the panels' widths at first, in dips */
	APP8_ADVANCED_DEFAULT = 520,
	APP8_SIMPLE_MIN = APP8_PANEL_COLUMNS * 8 + 2,
	APP8_ADVANCED_MIN = 360,
	APP8_MENU_RESERVE = 32,
	APP8_MENU_BAR = 1,         /* the menu the bar shows */
	APP8_SYMBOL_REACH = 0x400, /* how far past a label an address is still named by it */
	APP8_PANEL_TEXT = 4096,    /* the Simple panel's lines as words, for the agent */
	APP8_TEXT = 1024 * 1024    /* a tool's words, and its structure */
};

/* The PAL frames the emulator runs a second by the wall clock, without a stream to keep its time: the PAL clock over a
   frame's cycles, a little over fifty. */
static const double app8_frames_per_second = (double)C64_PAL_CLOCK_HZ / (double)C64_PAL_CYCLES_PER_FRAME;

/* The window's slots. */
enum
{
	APP8_SLOT_MENU = 1,
	APP8_SLOT_SIMPLE,
	APP8_SLOT_ADVANCED,
	APP8_SLOT_SCREEN
};

/* The commands, in the order of the table (main.c). */
typedef enum app8_command
{
	APP8_CMD_OPEN = 1,
	APP8_CMD_EJECT,
	APP8_CMD_EXIT,
	APP8_CMD_RESET,
	APP8_CMD_PAUSE,
	APP8_CMD_STEP_INTO,
	APP8_CMD_STEP_OVER,
	APP8_CMD_STEP_OUT,
	APP8_CMD_STEP_FRAME,
	APP8_CMD_RELOAD,
	APP8_CMD_CURSOR_KEYS,
	APP8_CMD_JOYSTICK_1,
	APP8_CMD_JOYSTICK_2,
	APP8_CMD_VIEW_PLAY,
	APP8_CMD_VIEW_SIMPLE,
	APP8_CMD_VIEW_ADVANCED,
	APP8_CMD_VIEW_CYCLE,
	APP8_CMD_OVERLAYS,
	APP8_CMD_HELP_KEYBOARD,
	APP8_CMD_HELP_ABOUT
} app8_command;

enum
{
	APP8_COMMANDS = APP8_CMD_HELP_ABOUT
};

/* What the window's views hear posted. */
enum
{
	APP8_POST_FRAME = 1, /* the emulator's thread published a frame */
	APP8_POST_OPEN       /* File > Open's answer */
};

/* The views' timers. */
enum
{
	APP8_TIMER_REFRESH = 1, /* the debugger's slower refresh and the frame rate, four times a second */
	APP8_TIMER_TEST         /* -test's steps */
};

typedef enum app8_mode
{
	APP8_PLAY,
	APP8_SIMPLE,
	APP8_ADVANCED
} app8_mode;

/* Where the arrow keys go. */
typedef enum app8_arrows
{
	APP8_CURSOR,
	APP8_JOYSTICK1,
	APP8_JOYSTICK2
} app8_arrows;

/* The media the machine holds in place: their bytes are the app's until the machine lets go of them. */
typedef enum app8_hold
{
	APP8_HOLD_DISK,
	APP8_HOLD_CARTRIDGE,
	APP8_HOLD_TUNE,
	APP8_HOLD_PROGRAM
} app8_hold;

enum
{
	APP8_HOLDS = APP8_HOLD_PROGRAM + 1
};

/* A block of bytes from the app's allocator. */
typedef struct app8_bytes
{
	uint8_t* p;
	size_t len;
} app8_bytes;

/* ---- Symbols (symbols.c) ----------------------------------------------------------------------------------------- */

typedef struct app8_symbol
{
	dd_string name; /* upper case */
	dd_string file;
	int32_t line;
	uint16_t address;
	uint8_t is_equate;
	uint8_t reserved;
} app8_symbol;

typedef struct app8_label
{
	dd_string name;
	uint16_t address;
	uint16_t reserved;
} app8_label;

typedef struct app8_location
{
	dd_string file;
	int32_t line;
	uint16_t address;
	uint16_t length;
} app8_location;

typedef struct app8_segment
{
	dd_view_u8 bytes;
	uint16_t origin;
	uint16_t reserved;
} app8_segment;

/* A source file's text and where each of its lines starts. */
typedef struct app8_source
{
	dd_string name;
	dd_string text;
	const uint32_t* starts;
	uint32_t lines;
	uint32_t reserved;
} app8_source;

/* Where an address came from: its file, line and that line's text, trimmed. */
typedef struct app8_where
{
	dd_string file;
	dd_string text;
	int32_t line;
	int32_t reserved;
} app8_where;

/* The symbols of the program loaded, in one arena made again whole for each: an assembly's labels, equates, source map,
   segments and sources, or an external symbol file's names. */
typedef struct app8_symbols
{
	dd_arena arena;
	const dd_block* block; /* the assembly whose texts the table reads where they lie; freed with it */
	const dd_allocator* block_alloc;
	const app8_symbol* all;
	size_t count;
	const app8_label* by_address; /* labels, or every symbol where there are none: sorted by address */
	size_t by_address_count;
	const app8_label* exact; /* the first label at each address, then equates: sorted by address */
	size_t exact_count;
	const app8_label* by_name; /* every name, sorted; the last definition of a name wins */
	size_t name_count;
	const app8_location* map; /* sorted by address */
	size_t map_count;
	const app8_segment* segments;
	size_t segment_count;
	const app8_source* sources;
	size_t source_count;
} app8_symbols;

/* The words a symbol is written in for a person, at most this long. */
typedef struct app8_name
{
	char text[96];
} app8_name;

/* ---- Opening (machine.c) ----------------------------------------------------------------------------------------- */

/* What to open: a file, or inline source; and how. Its strings are the caller's, valid for the call. */
typedef struct app8_open_spec
{
	dd_string path;
	dd_string source; /* inline source text, in format's language */
	dd_string format; /* "asm" (the default for source) or "basic" */
	dd_string entry;  /* a disk's or tape's program, or an entry address or symbol */
	dd_string symbols_path;
	uint32_t song;
	uint32_t sid_model; /* a c64_sid_model, where has_sid_model */
	uint16_t load_address;
	bool has_sid_model;
	bool has_load_address;
} app8_open_spec;

/* The last spec opened, kept for Reload. */
typedef struct app8_kept_spec
{
	char path[APP8_PATH];
	char format[8];
	char entry[APP8_EXPR];
	char symbols_path[APP8_PATH];
	app8_bytes source; /* inline source, from the allocator */
	uint32_t song;
	uint32_t sid_model;
	uint16_t load_address;
	bool has_sid_model;
	bool has_load_address;
	bool valid;
} app8_kept_spec;

typedef struct app8_asm_error
{
	int32_t line;
	char file[64];
	char message[160];
} app8_asm_error;

typedef struct app8_segment_note
{
	uint16_t origin;
	uint16_t reserved;
	uint32_t size;
} app8_segment_note;

typedef enum app8_start
{
	APP8_START_RUN,
	APP8_START_PAUSE,
	APP8_START_ASSEMBLE_ONLY
} app8_start;

/* What an open did. */
typedef struct app8_outcome
{
	char error[APP8_ERROR];
	app8_asm_error asm_errors[APP8_ASM_ERRORS];
	uint32_t asm_error_count;
	uint32_t segment_count;
	app8_segment_note segments[APP8_SEGMENTS];
	char unresolved[APP8_UNRESOLVED][APP8_UNRESOLVED_TEXT];
	uint32_t unresolved_count;
	uint32_t rebound_traps;
	size_t symbol_count;
	size_t assembled_bytes;
	c64_debug_event stop;
	char exported_prg[APP8_PATH];
	uint16_t origin;
	bool assembled;
} app8_outcome;

/* A breakpoint or watchpoint set by expression, which a reload binds again to where its symbol is now. */
typedef struct app8_symbolic_bp
{
	uint32_t id;
	uint32_t ignore_count;
	bool temporary;
	char expr[APP8_EXPR];
} app8_symbolic_bp;

typedef struct app8_symbolic_wp
{
	uint32_t id;
	uint32_t length;
	uint8_t kind;
	uint8_t match;
	bool has_match;
	char start[APP8_EXPR];
	char end[APP8_EXPR];
} app8_symbolic_wp;

/* ---- Audio and pacing (machine.c) -------------------------------------------------------------------------------- */

/* Where a frame's sound goes: the platform's stream, or -test's fake. */
typedef struct app8_audio_sink
{
	bool (*can_write)(void* ctx);
	bool (*write)(void* ctx, dd_view_u8 block);
	void (*stop)(void* ctx);
	void* ctx;
} app8_audio_sink;

typedef enum app8_submit
{
	APP8_SUBMIT_DONE,
	APP8_SUBMIT_NO_STREAM,
	APP8_SUBMIT_NOT_READY,
	APP8_SUBMIT_GENERATE_FAILED,
	APP8_SUBMIT_REJECTED
} app8_submit;

/* When the emulator's next frame is due: whenever the sink has room while audio plays, by the clock otherwise. */
typedef struct app8_pacer
{
	const app8_audio_sink* sink;
	double step;
	double pending;
	uint32_t max_steps;
	uint32_t reserved;
} app8_pacer;

typedef struct app8_frame
{
	uint32_t pixels[APP8_PIXELS];
	c64_debug_snapshot debug;
} app8_frame;

/* ---- The views (views.c) ----------------------------------------------------------------------------------------- */

typedef struct app8_menu_view
{
	ui_view view;
	ui_box_state row;
	ui_menu_bar_state bar;
} app8_menu_view;

typedef struct app8_screen_view
{
	ui_view view;
	ui_box_state root;
	ui_canvas_state canvas;
} app8_screen_view;

typedef struct app8_panel_view
{
	ui_view view;
	ui_box_state root;
	ui_canvas_state canvas;
} app8_panel_view;

/* The lines a code or traps view shows, by UI_Q_LINE. */
typedef struct app8_lines
{
	uint32_t count;
	uint32_t used;
	uint32_t start[APP8_LINES];
	uint16_t len[APP8_LINES];
	uint16_t address[APP8_LINES]; /* the address a line stands for */
	uint8_t has_address[APP8_LINES];
	char text[APP8_LINE_TEXT];
} app8_lines;

typedef struct app8_sprite_row
{
	uint64_t key;
	char index[4];
	char enabled[4];
	char x[6];
	char y[6];
	char pointer[6];
	char address[8];
	char colour[16];
	char flags[16];
	char hits[4];
	uint8_t state;
	uint8_t reserved[7];
} app8_sprite_row;

typedef struct app8_colour_row
{
	uint64_t key;
	char tag[8];
	char value[24];
	uint8_t state;
	uint8_t reserved[7];
} app8_colour_row;

typedef struct app8_voice_row
{
	uint64_t key;
	char voice[8];
	char frequency[8];
	char wave[8];
	char envelope_text[8];
	char adsr[16];
	double level; /* the envelope, 0 to 1 */
	uint8_t state;
	uint8_t reserved[7];
} app8_voice_row;

/* The Advanced workbench: a toolbar, the telemetry card, and tabs of code, memory, the chips and the traps. */
typedef struct app8_bench_view
{
	ui_view view;
	ui_box_state root;
	ui_box_state toolbar;
	ui_button_state pause;
	char pause_text[8];
	ui_button_state step;
	ui_button_state over;
	ui_button_state out;
	ui_button_state frame;
	ui_button_state reload;
	ui_check_state overlays;
	ui_box_state telemetry;
	ui_label_state pill;
	char pill_text[48];
	ui_label_state where;
	char where_text[128];
	ui_label_state regs;
	char regs_text[128];
	ui_label_state bank;
	char bank_text[256]; /* the banks' line whole, with both vectors' names at their longest */
	ui_label_state hw;
	char hw_text[160];
	ui_tabs_state tabs;
	ui_switch_state pages;
	ui_box_state code_page;
	ui_box_state code_bar;
	ui_button_state source;
	ui_button_state disasm;
	ui_button_state follow;
	ui_label_state code_hint;
	ui_code_state code;
	char code_find[64];
	ui_box_state memory_page;
	ui_box_state memory_bar;
	ui_button_state jump_zp;
	ui_button_state jump_stack;
	ui_button_state jump_screen;
	ui_button_state jump_code;
	ui_button_state jump_vic;
	ui_button_state jump_colour;
	ui_check_state raw;
	ui_hex_state hex;
	ui_scroll_state chips_page;
	ui_box_state chips;
	ui_label_state sprites_head;
	ui_table_state sprites;
	ui_label_state vic_head;
	ui_label_state vic1;
	char vic1_text[96];
	ui_label_state vic2;
	char vic2_text[96];
	ui_label_state vic3;
	char vic3_text[96];
	ui_table_state colours;
	ui_label_state sid_head;
	char sid_head_text[48];
	ui_label_state cia1;
	char cia1_text[96];
	ui_label_state cia2;
	char cia2_text[96];
	ui_table_state voices;
	ui_label_state filter;
	char filter_text[96];
	ui_box_state traps_page;
	ui_box_state traps_bar;
	ui_check_state trace;
	ui_check_state brk;
	ui_button_state clear;
	ui_code_state traps;
	char traps_find[64];
} app8_bench_view;

/* A message the user is shown - what could not be done, the keys, About - with an OK button. */
typedef struct app8_message_view
{
	ui_view view;
	ui_box_state root;
	ui_label_state text;
	char text_buf[2048];
	ui_box_state buttons;
	ui_button_state ok;
} app8_message_view;

/* ---- The agent's waits (agent.c) --------------------------------------------------------------------------------- */

typedef enum app8_wait_kind
{
	APP8_WAIT_FREE,
	APP8_WAIT_TYPE,
	APP8_WAIT_SCREEN,
	APP8_WAIT_JOYSTICK
} app8_wait_kind;

typedef struct app8_wait
{
	uint32_t kind; /* app8_wait_kind */
	uint32_t port;
	uint32_t bits; /* the joystick lines a joystick wait holds */
	uint64_t target_frame;
	double deadline;
	bool has_frames;
	bool autostart_done;
	char text[128];
	char gone[128];
} app8_wait;

/* ---- The state --------------------------------------------------------------------------------------------------- */

/* The open-source ROMs built into the app (cmake/open_roms.c.in), each of the size its machine wants. */
extern const uint8_t app8_open_kernal[];
extern const uint8_t app8_open_basic[];
extern const uint8_t app8_open_characters[];

typedef struct app8_state
{
	const dd_allocator* alloc;
	dd_arena scratch; /* a call's working memory, restored after it */

	/* How the run was started. */
	bool headless; /* -test: the self-test, offscreen, frames back to back */
	bool unseen;   /* the window is out of sight - -test's or an agent's - so it is neither heard nor remembered */
	bool agent;
	ui_agent_options agent_options;
	char start_path[APP8_PATH];

	/* The machine, shared with the emulator's thread under machine_lock. */
	uint8_t kernal_rom[C64_KERNAL_ROM_SIZE]; /* these three only when LIB64_ROM_DIR replaces the built-in ROMs */
	uint8_t basic_rom[C64_BASIC_ROM_SIZE];
	uint8_t character_rom[C64_CHARACTER_ROM_SIZE];
	c64_roms roms;
	c64_machine* machine;
	sys_mutex machine_lock;
	uint32_t picture[APP8_PIXELS]; /* what the machine draws into */
	int16_t pcm[APP8_PCM];         /* a frame's sound, under machine_lock */
	app8_bytes held[APP8_HOLDS];
	c64_debug_event last_stop;

	/* The frames the emulator's thread publishes: written, ready, and read by the window. frame_write changes only with
	   machine_lock and then frame_lock held, so a capture under machine_lock reads it; frame_read changes only on the
	   window's thread, which reads that frame without a lock. */
	sys_mutex frame_lock;
	app8_frame frames[3];
	uint32_t frame_write;
	uint32_t frame_ready;
	uint32_t frame_read;
	bool frame_fresh;
	bool frame_posted;
	uint64_t screen_generation; /* the screen showing a pending post belongs to, under frame_lock */

	/* The emulator's thread and what it shares, read and written atomically. */
	sys_thread thread;
	sys_event wake;
	bool thread_started;
	uint32_t stopping;
	uint32_t paused;
	uint32_t mode;   /* app8_mode */
	uint32_t arrows; /* app8_arrows */
	uint32_t overlays;
	uint32_t audio_ok;
	uint32_t joystick;
	uint32_t taps;
	uint32_t
		agent_joy1; /* the lines the agent's holds and scripts press on each port: app8_publish_agent_joy's union */
	uint32_t agent_joy2;
	uint32_t resume_skip_bp;
	uint32_t trap_paused;
	uint32_t sid_playing;
	uint32_t sid_stopped;
	uint32_t sid_stopped_generation;
	uint32_t media_generation;
	uint32_t audio_failed; /* app8_submit; APP8_SUBMIT_DONE when no failure is pending */
	uintptr_t emu_frames;

	/* Sound: the platform's stream, and the pacer that keeps the frames to it. */
	pf_audio_stream stream;
	app8_audio_sink stream_sink;
	app8_pacer pacer;
	bool stream_open;

	/* The host keys held on the machine, kept on the window's thread. */
	struct
	{
		uint16_t key;
		uint16_t reserved;
		uint32_t c64; /* a c64_key */
	} held_keys[32];
	uint32_t held_count;
	bool restore_sent;

	/* What the window shows of the media. */
	char media[256];
	uint32_t media_kind; /* c64_media_kind */
	bool cart_inserted;
	bool disk_inserted;
	app8_kept_spec last_open;
	app8_outcome outcome;

	/* Symbols, and the traps set by expression. */
	app8_symbols symbols[2];
	uint32_t symbols_current;
	app8_symbolic_bp bps[C64_MAX_BREAKPOINTS];
	uint32_t bp_count;
	app8_symbolic_wp wps[C64_MAX_WATCHPOINTS];
	uint32_t wp_count;

	/* The agent's save states and memory snapshots. */
	struct
	{
		char name[APP8_NAME];
		app8_bytes bytes;
	} snapshots[APP8_SNAPSHOTS];
	struct
	{
		char name[APP8_NAME];
		app8_bytes bytes;
		uint32_t space; /* c64_memory_space */
		uint16_t start;
		uint16_t reserved;
	} memory_snapshots[APP8_SNAPSHOTS];
	app8_wait waits[APP8_WAITS];
	/* The agent's joystick lines by holder, on the window's thread: what each port is held at continuously, and what a
	   script's inputs press on it. Timed holds are in waits; app8_publish_agent_joy presents the union of all three. */
	uint32_t joy_continuous[2];
	uint32_t joy_script[2];
	uint32_t simple_width; /* in dips, as saved */
	uint32_t advanced_width;
	uint32_t settings_mode; /* app8_mode */
	bool settings_overlays;
	bool settings_available;
	bool advanced_user_sized;
	bool end_session_saved;
	uint32_t set_advanced_width; /* the width the app last gave the Advanced slot */

	/* The tables every window reads. */
	ui_app_def tables;
	ui_theme theme;
	uint8_t command_states[APP8_COMMANDS];

	/* The views and what they draw. */
	app8_menu_view menu_view;
	app8_screen_view screen_view;
	app8_panel_view panel_view;
	app8_bench_view bench_view;
	app8_message_view message_view;
	bool message_open;
	draw_texture_ref screen_texture;
	draw_texture_ref panel_texture;
	draw_texture_ref badge_texture;
	uint32_t panel_pixels[APP8_PANEL_W * APP8_PANEL_H];
	uint32_t panel_text_w; /* what the panel's text takes of panel_pixels */
	uint32_t panel_text_h;
	char panel_text[APP8_PANEL_TEXT];
	uint32_t panel_text_len;
	uint64_t presented;
	uint32_t badge_pixels[APP8_BADGE_W * APP8_BADGE_H];
	uint32_t screen_uploads;
	int32_t fps;
	uint64_t fps_frames;
	double fps_at;
	bool fps_paused;

	/* The workbench's content. */
	app8_lines code_lines;
	app8_lines trap_lines;
	uint8_t memory[65536];
	uint32_t memory_generation;
	app8_sprite_row sprite_rows[8];
	app8_colour_row colour_rows[7];
	app8_voice_row voice_rows[3];
	uint32_t last_code_pc;
	bool has_last_code_pc;
	bool show_source;
	bool force_scroll_pc;
	bool raw_ram;
	double last_heavy;

	/* The profiler's per-address counts. */
	uint64_t profile_cycles[C64_PROFILE_PCS];
	uint64_t profile_hits[C64_PROFILE_PCS];

	/* -test. */
	uint32_t test_step;
	uint32_t test_checks;
	uint32_t test_failures;
	uint64_t test_target;
	double test_deadline;
	bool test_waited;
	bool test_p00_failed;
	char test_p00[APP8_PATH];
	uint64_t test_presented;
	uint32_t test_version;
	struct
	{
		uint32_t queued;
		uint32_t capacity;
		size_t last_block;
		bool reject_next;
	} test_sink; /* the fake stream the pacer is checked against */
	app8_audio_sink test_audio;
	int exit_code;
} app8_state;

/* The one state, main.c's. */
app8_state* app8(void);

/* ---- main.c ------------------------------------------------------------------------------------------------------ */

/* Determines whether to leave the user's data folder unopened, before the platform starts. */
bool app8_unseen_run(int argc, char* const* argv);
/* The command a chord runs, or 0. */
uint32_t app8_command_for_chord(uint16_t chord);
/* The commands' state bytes brought up to date, and every window told. */
void app8_update_commands(void);
/* Runs a command as its menu row would; whether it was the app's. */
bool app8_run_command(uint32_t command);
/* The window's title, from the media, the input mode, pause and audio. */
void app8_update_title(void);
/* A message the user is shown in a dialog, or written to standard error where no window shows: what could not be done. */
void app8_report(dd_string message);
void app8_report_c(const char* message);
/* The debug mode, and with it the panel's slot and its view. */
void app8_set_mode(app8_mode mode);
void app8_set_arrows(app8_arrows arrows);
void app8_toggle_pause(void);
void app8_save_settings(void);
/* The host key the canvas heard, pressed or let go: whether it was the C64's. */
bool app8_key(uint16_t key, uint16_t mods, bool down);
/* Lets go of every key and keyboard joystick line, as losing the keyboard should. The agent's joystick holds are its own, and
   stay. */
void app8_release_all_keys(void);
/* Writes a line to standard output, for -test. */
void app8_print(dd_string line);
/* The command an agent's run_command names so, or null. */
const ui_command* app8_command_named(const char* name);
/* What the system says - the session ending, a suspend - as the platform hands it over. */
void app8_system_heard(void* ctx, pf_system_event event);

/* ---- machine.c --------------------------------------------------------------------------------------------------- */

dd_status app8_machine_begin(char* why, size_t why_cap);
void app8_machine_end(void);
/* Opens a spec as c64_open and File > Open do, into app8()->outcome. */
const app8_outcome* app8_open(const app8_open_spec* spec, app8_start start, bool rebind_traps, dd_string export_prg,
                              bool basic_stub);
/* Opens a file as File > Open and a drop do: the words of what went wrong, empty when nothing did. */
dd_string app8_load_file(dd_string path);
void app8_reset_machine(void);
void app8_eject_media(void);
void app8_reload_source(void);
/* The last spec opened, for a reload: its strings are app8()'s, valid until the next open. */
app8_open_spec app8_kept_open(void);
/* The four steps of the Debug menu, each pausing first. */
void app8_step_into(void);
void app8_step_over(void);
void app8_step_out(void);
void app8_step_frame(void);
/* Starts and stops the emulator's thread and the sound. */
dd_status app8_thread_start(void);
void app8_thread_stop(void);
void app8_audio_start(void);
void app8_audio_stop(void);
/* Gives the newest frame to the UI by swapping the read and ready slots. Whether one was new. */
bool app8_take_frame(void);
/* Copies the machine's picture, and the debugger's snapshot where it shows, into the frame being written, and hands it
   over under frame_lock. Under machine_lock: every frame is captured through it. */
void app8_capture_frame_locked(void);
/* The joysticks set from the keys' and the agent's lines. Under machine_lock. */
void app8_apply_joystick_locked(void);
/* A C64 key pressed or let go: queued for the next frame, or straight to the matrix while paused. */
void app8_send_key(c64_key key, bool pressed);
/* Discards the sound of the cycles run since the last call, resyncing the clock if the span won't fit. Under
   machine_lock. */
void app8_discard_audio_locked(void);
/* Words for a status, for the user. */
const char* app8_status_text(dd_status status);
/* A whole file, into arena where one is given and from the allocator otherwise, at most APP8_MAX_FILE bytes; false with
   the words of why in why. */
bool app8_read_file(dd_string path, dd_arena* arena, app8_bytes* out, char* why, size_t why_cap);
void app8_free_bytes(app8_bytes* b);
/* Puts the disk a G64 or a Lynx archive holds in place of its bytes, from the arena, or the app's allocator for NULL, as
   app8_read_file read them. A failure leaves them as they were. */
dd_status app8_unpack(app8_bytes* bytes, dd_arena* arena);
bool app8_write_file(dd_string path, dd_view_u8 data, char* why, size_t why_cap);
/* The C64's text screen, a line for each row with what ends them blank left off; empty while the VIC shows a bitmap.
   Written into storage. Under machine_lock. */
dd_string app8_screen_text_locked(dd_slice_u8 storage);
/* The pacer and the sink, for -test. */
void app8_pacer_init(app8_pacer* p, double steps_per_second, const app8_audio_sink* sink);
uint32_t app8_pacer_due(app8_pacer* p, double elapsed);
uint32_t app8_pacer_wait_ms(const app8_pacer* p);
app8_submit app8_audio_submit(const app8_audio_sink* sink, c64_machine* m, int16_t* pcm, size_t cap);
/* Rebinds the traps set by expression to the symbols now. Under machine_lock. */
void app8_rebind_traps_locked(app8_outcome* out);
/* The id a breakpoint or watchpoint is given, or 0 where the machine has no room for one. Under machine_lock. */
uint32_t app8_add_breakpoint_locked(uint16_t address, bool temporary, uint32_t ignore_count);
uint32_t app8_add_watchpoint_locked(uint16_t start, uint16_t end, uint8_t kind, bool has_match, uint8_t match);
void app8_toggle_breakpoint(uint16_t address);
/* The names of a media kind, a stop's reason, a memory space and a watch's kind. */
const char* app8_media_kind_name(uint32_t kind);
const char* app8_stop_reason_name(c64_stop_reason reason);
const char* app8_space_name(c64_memory_space space);
bool app8_parse_space(dd_string name, c64_memory_space* out);
void app8_watch_kind_text(uint8_t kind, char* out, size_t cap);
void app8_flags_text(uint8_t status, char out[9]);
/* Whether the machine has a breakpoint, a watchpoint or BRK's trap. Under machine_lock. */
bool app8_user_traps_locked(void);

/* ---- symbols.c --------------------------------------------------------------------------------------------------- */

void app8_symbols_init(app8_symbols* s, const dd_allocator* alloc);
void app8_symbols_free(app8_symbols* s);
void app8_symbols_clear(app8_symbols* s);
/* The symbols in force. */
const app8_symbols* app8_syms(void);
/* Makes the other table current, cleared, for a load that succeeded into it; or takes it back. */
app8_symbols* app8_symbols_next(void);
void app8_symbols_commit(void);
/* An assembly's symbols, source map, segments and sources - the main file's and those it included - into s. */
dd_status app8_symbols_from_assembly(app8_symbols* s, const c64_assembly* assembly, dd_string main_name,
                                     dd_string main_text, const dd_string* included_names,
                                     const dd_string* included_texts, size_t included_count);
/* The assembly's block is the table's from here, freed when the table is cleared. */
void app8_symbols_hold(app8_symbols* s, const c64_assembly* assembly, const dd_allocator* alloc);
/* An external symbol file - 64Ready JSON ({"SYM": 2064}), VICE labels ("al C:0810 .start"), or "NAME = $0810" and
   "0810 NAME" lines - into s. */
dd_status app8_symbols_from_file(app8_symbols* s, dd_string text, dd_string file_name);
/* Resolves "$D012", "0x0810", "2064", "MAIN_LOOP", "F_X+2", "SCREEN+$28" or "IRQ-1". */
bool app8_resolve(const app8_symbols* s, dd_string expr, uint16_t* out, char* error, size_t error_cap);
bool app8_parse_number(dd_string text, int64_t* out);
/* The label at an address, or empty. */
dd_string app8_exact_symbol(const app8_symbols* s, uint16_t address);
/* The nearest label at or below an address within max_offset, as NAME or NAME+$1F; empty where there is none. */
dd_string app8_format_symbol(const app8_symbols* s, uint16_t address, uint16_t max_offset, app8_name* storage);
bool app8_locate(const app8_symbols* s, uint16_t address, app8_where* out);
/* The source whose name is name, or null. */
const app8_source* app8_source_named(const app8_symbols* s, dd_string name);
dd_string app8_source_line(const app8_source* source, uint32_t line);
/* The operand's symbol of a disassembled line: its address's label, or the nearest within $40 for a 16-bit one. */
dd_string app8_operand_symbol(const app8_symbols* s, const char* text, app8_name* storage);
dd_string app8_trim(dd_string s);
bool app8_same_text(dd_string a, const char* b);

/* ---- views.c ----------------------------------------------------------------------------------------------------- */

/* Shows the views in the window's slots. */
dd_status app8_views_open(ui_window* w);
/* A new frame: the screen's texture, and the panel the mode shows. */
void app8_present_frame(void);
/* The debugger's panel drawn again, forcing the workbench's slower refresh. */
void app8_redraw_panel(void);
/* The workbench's refresh: its heavy parts when forced, paused, or a quarter of a second has passed. */
void app8_bench_refresh(bool force);
/* The largest whole scale, up to max_scale, at which the Simple panel's lines - as app8_draw_panel last drew them, at the
   ROM's size - fit width by height pixels. */
uint32_t app8_panel_scale(uint32_t width, uint32_t height, uint32_t max_scale);
/* The Simple panel's lines drawn at the ROM's size from the frame shown, and its texture replaced. */
void app8_draw_panel(void);
/* Where the screen's picture lies in the canvas, in its pixels: a whole multiple of the frame where one fits. */
ld_rect app8_picture_rect(ld_rect canvas);
/* The message dialog, shown or its text replaced. */
void app8_show_message(dd_string title, dd_string text);
/* The frames per second the emulator runs, or -1 while it is paused. */
int32_t app8_emulated_fps(void);
/* The workbench's width, until the user sizes it: what leaves the screen a crisp double size where there is room. */
void app8_fit_slots(void);

/* ---- agent.c ----------------------------------------------------------------------------------------------------- */

/* What the app tells the agent: its tools, help, and the hooks. */
const ui_agent_app* app8_agent_app(void);
/* What the window shows, for status and the tools that act: members of the open object, and words. */
void app8_agent_view(txt_json_writer* json, ld_string_buf* text, size_t listed);
/* What the tools share: words, members of the open object, an argument that is an address or a symbol - false with the
   words of why - a number held whole within lo..hi, a nested argument parsed whole, a stop as an object and a summary,
   and the answer of a tool that acts: what the window shows, with whether its condition held first where matched is 0
   or 1. libdesktop holds an argument to its schema's bounds, but not a number nested in one, nor one the schema bounds
   only below, and a double cast beyond an integer's range is undefined: such numbers pass through app8_whole. */
void app8_say(ui_agent_result* r, const char* text);
void app8_json_text(txt_json_writer* j, const char* key, const char* value);
void app8_json_string(txt_json_writer* j, const char* key, dd_string value);
void app8_json_int(txt_json_writer* j, const char* key, int64_t value);
void app8_json_number(txt_json_writer* j, const char* key, double value);
void app8_json_bool(txt_json_writer* j, const char* key, bool value);
void app8_json_hex(txt_json_writer* j, const char* key, uint32_t value);
void app8_json_key(txt_json_writer* j, const char* key);
void app8_json_where(txt_json_writer* j, uint16_t address, bool with_text);
bool app8_arg_address(const ui_agent_call* call, const char* name, uint16_t* out, char* expr, size_t expr_cap,
                      char* error, size_t error_cap);
bool app8_node_address(const txt_json* doc, txt_json_node node, uint16_t* out, char* expr, size_t expr_cap, char* error,
                       size_t error_cap);
/* The numbers and texts the tools take, checked: each refuses what it cannot take, in error, rather than converting or cutting
   it to fit. */
bool app8_node_int(const txt_json* doc, txt_json_node node, int64_t lo, int64_t hi, const char* what, int64_t* out,
                   char* error, size_t error_cap);
bool app8_node_byte(const txt_json* doc, txt_json_node node, const char* what, uint8_t* out, char* error,
                    size_t error_cap);
bool app8_arg_int(const ui_agent_call* call, const char* name, int64_t lo, int64_t hi, int64_t fallback, int64_t* out,
                  char* error, size_t error_cap);
/* Whether a list of count items fits its capacity, with a message saying so when it does not. */
bool app8_check_limit(size_t count, size_t limit, const char* what, char* error, size_t error_cap);
/* A name or path copied into a buffer of cap bytes: false, with why in error, when it does not fit. */
bool app8_copy_text(char* to, size_t cap, dd_string from, const char* what, char* error, size_t error_cap);
int64_t app8_whole(double value, int64_t lo, int64_t hi);
const txt_json* app8_arg_tree(const ui_agent_call* call, const char* name);
/* The JSON array an argument names, into *doc: null when it is not given. False, with why in error, when it is given but is
   not an array. */
bool app8_arg_array(const ui_agent_call* call, const char* name, const txt_json** doc, char* error, size_t error_cap);
void app8_tree_free(const txt_json* doc);
void app8_write_stop(txt_json_writer* j, const c64_debug_event* ev, char* summary, size_t cap);
void app8_answer_view(ui_agent_result* r, int32_t matched);
/* The agent's joystick lines presented to the emulator: each port's, the union of what is held continuously, what a script
   presses and each timed hold. The window's thread alone. */
void app8_publish_agent_joy(void);

/* ---- tools.c and tools_debug.c: the tools, as agent.c's table names them ----------------------------------------- */

void app8_tool_open(void* ctx, ui_agent_call* call);
void app8_tool_list(void* ctx, ui_agent_call* call);
void app8_tool_type(void* ctx, ui_agent_call* call);
void app8_tool_wait(void* ctx, ui_agent_call* call);
void app8_tool_joystick(void* ctx, ui_agent_call* call);
void app8_tool_sid(void* ctx, ui_agent_call* call);
void app8_tool_step(void* ctx, ui_agent_call* call);
void app8_tool_run_script(void* ctx, ui_agent_call* call);
void app8_tool_debug(void* ctx, ui_agent_call* call);
void app8_tool_memory(void* ctx, ui_agent_call* call);
void app8_tool_trap(void* ctx, ui_agent_call* call);
void app8_tool_snapshot(void* ctx, ui_agent_call* call);

/* ---- selftest.c -------------------------------------------------------------------------------------------------- */

/* -test's steps, run from the screen's timer once the window shows. */
void app8_test_begin(void);
void app8_test_tick(void);

#endif
