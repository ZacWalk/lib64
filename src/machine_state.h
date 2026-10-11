#ifndef C64_SRC_MACHINE_STATE_H
#define C64_SRC_MACHINE_STATE_H

/* lib64 by Zac Walker
 *
 * The machine behind c64_machine, as plain data. Internal: lib64's sources and its test suite include it; a host never
 * does.
 *
 * The block. A c64_machine is one block: the header (c64_machine, below), which ends with the state
 * (c64_machine_state), then the scratch region, the trace ring and the profile tables (the last two only where the config
 * asks for them). The state holds no pointer: it refers inside the block by dd_ref, an offset and a length from the
 * block's start, and into the media the machine holds by offsets within each one. The header holds what the caller lends
 * the machine - its ROMs, its media and its picture - as views, which a snapshot leaves alone. A snapshot is the state up
 * to st.dbg, with each medium's fingerprint in it, and it restores into a machine of the same trace and profiler config
 * that holds the same media.
 *
 * Functions take the state, c64_machine_state*. A function that needs the block - the ROMs, the media, the picture, the
 * scratch, the trace ring, the profile tables - takes c64_machine_of(s), the block the state lies in.
 */

#include "c64_base.h"
#include "cartridge.h"
#include "sid.h"
#include "vic.h"

#include "lib64/debug.h"
#include "lib64/machine.h"
#include "lib64/sid.h"
#include "lib64/video.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	C64_RAM_SIZE = 65536,
	C64_MACHINE_MAGIC = 0x4336344D, /* "C64M" */
	C64_KEY_QUEUE_CAPACITY = 512,
	/* Scratch for the calls that read media - a file a LOAD reads, a directory - given back when they return. */
	C64_SCRATCH_BYTES = 128 * 1024,
	/* The room typing keeps, while a program is pending, for the command that starts it: SYS, five digits and the
	   return. */
	C64_START_COMMAND_MAX = 9,
	/* Memory map https://sta.c64.org/cbm64mem.html; KERNAL disassembly https://www.pagetable.com/c64ref/c64disasm/ */
	C64_MEM_LENGTH_OF_KEYBOARD_BUFFER = 0x00C6,
	C64_MEM_KEYBOARD_BUFFER = 0x0277,
	C64_TEXT_VIDEO_MEM_OFFSET = 1024,
	/* A queued key change's row for the RESTORE pulse, which is no position of the matrix. */
	C64_RESTORE_ROW = 0xFF,
	/* A pixel of the line no sprite has drawn, in sprite_collision. */
	C64_NO_SPRITE = 0xFF
};

/* The 6510's status flags. */
typedef enum c64_cpu_flag
{
	C64_FLAG_CARRY = 0x01,
	C64_FLAG_ZERO = 0x02,
	C64_FLAG_INTERRUPT = 0x04,
	C64_FLAG_DECIMAL = 0x08,
	C64_FLAG_BREAK = 0x10,
	C64_FLAG_CONSTANT = 0x20,
	C64_FLAG_OVERFLOW = 0x40,
	C64_FLAG_SIGN = 0x80
} c64_cpu_flag;

/* ---- The 6510's registers ------------------------------------------------------------------------------------ */

typedef struct c64_cpu
{
	uint16_t pc;
	uint8_t sp;
	uint8_t a;
	uint8_t x;
	uint8_t y;
	uint8_t status;
} c64_cpu;

static inline void c64_cpu_set_flag(c64_cpu* c, c64_cpu_flag flag, bool on)
{
	c->status = on ? (uint8_t)(c->status | (uint32_t)flag) : (uint8_t)(c->status & ~(uint32_t)flag);
}

static inline void c64_cpu_set_carry(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_CARRY, true);
}
static inline void c64_cpu_clear_carry(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_CARRY, false);
}
static inline void c64_cpu_set_zero(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_ZERO, true);
}
static inline void c64_cpu_clear_zero(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_ZERO, false);
}
static inline void c64_cpu_set_interrupt(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_INTERRUPT, true);
}
static inline void c64_cpu_clear_interrupt(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_INTERRUPT, false);
}
static inline void c64_cpu_set_decimal(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_DECIMAL, true);
}
static inline void c64_cpu_clear_decimal(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_DECIMAL, false);
}
static inline void c64_cpu_set_overflow(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_OVERFLOW, true);
}
static inline void c64_cpu_clear_overflow(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_OVERFLOW, false);
}
static inline void c64_cpu_set_sign(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_SIGN, true);
}
static inline void c64_cpu_clear_sign(c64_cpu* c)
{
	c64_cpu_set_flag(c, C64_FLAG_SIGN, false);
}

static inline void c64_cpu_calc_zero(c64_cpu* c, uint16_t n)
{
	c64_cpu_set_flag(c, C64_FLAG_ZERO, (n & 0x00FF) == 0);
}

static inline void c64_cpu_calc_sign(c64_cpu* c, uint16_t n)
{
	c64_cpu_set_flag(c, C64_FLAG_SIGN, (n & 0x0080) != 0);
}

static inline void c64_cpu_calc_carry(c64_cpu* c, uint16_t n)
{
	c64_cpu_set_flag(c, C64_FLAG_CARRY, (n & 0xFF00) != 0);
}

static inline void c64_cpu_calc_overflow(c64_cpu* c, uint16_t n, uint16_t m, uint16_t o)
{
	c64_cpu_set_flag(c, C64_FLAG_OVERFLOW, ((n ^ m) & (n ^ o) & 0x0080) != 0);
}

/* ---- The CIAs ------------------------------------------------------------------------------------------------- */

/* A MOS 6526 (CIA) timer and interrupt block. CIA1 (the IRQ source) and CIA2 (the NMI source) share this state; the only
   difference is which CPU line an underflow drives, which the owner picks in step_hardware. */
typedef struct c64_cia
{
	/* Timer A */
	uint16_t timer_a_latch;
	int32_t timer_a_counter; /* signed so underflow (<= 0) is detectable */
	bool timer_a_running;
	bool timer_a_int_enabled; /* ICR bit 0 (IRQ for CIA1, NMI for CIA2) */
	/* Timer B */
	uint16_t timer_b_latch;
	int32_t timer_b_counter;
	bool timer_b_running;
	bool timer_b_int_enabled; /* ICR bit 1 */
	/* Control registers (force-load strobe bit 4 is not stored) */
	uint8_t cra;
	uint8_t crb;
	/* Interrupt state */
	uint8_t icr_data; /* interrupt flags; bit 7 = "an enabled interrupt fired" */
	uint8_t icr_mask; /* interrupt enable mask */
	bool nmi_line;    /* CIA2 only: NMI line level (true = high/inactive) */
	/* The registers that are plain storage, as last written: the port latches and data direction registers at 0-3 and the
	   serial data register at $C. */
	uint8_t regs[16];
	/* Time of day, in BCD: tenths, seconds, minutes, hours (bit 7 = PM). It counts the 50 Hz mains, dividing by 5 or 6 as
	   CRA bit 7 says. Writing the hours stops it until the tenths are written; reading the hours freezes the read-out
	   until the tenths are read. It is stopped from reset. */
	uint8_t tod[4];
	uint8_t tod_alarm[4];
	uint8_t tod_latch[4];
	bool tod_latched;
	bool tod_running;
	int32_t tod_cycles; /* toward the next mains tick */
	uint8_t tod_ticks;  /* mains ticks toward the next tenth */
} c64_cia;

/* A CIA as it is after reset. */
c64_cia c64_cia_initial(void);

/* Whether a CIA's bytes, as a snapshot holds them, are a state its code can run: its bools 0 or 1, its timers within
   the 16 bits they count down from, and its time of day short of the next mains tick. */
bool c64_cia_fits(dd_view_u8 cia);

/* ---- The media ------------------------------------------------------------------------------------------------ */

/* The media a machine holds: each one's bytes a view in the header, which are the caller's, and its fingerprint in the
   state, which a snapshot carries. */
typedef enum c64_medium
{
	C64_MEDIUM_DISK,    /* a mounted D64, D71 or D81 image */
	C64_MEDIUM_CART,    /* an inserted CRT image, which the cartridge's chips refer into by offset */
	C64_MEDIUM_TUNE,    /* a playing SID tune's file, which the player restarts sub-tunes from */
	C64_MEDIUM_PROGRAM, /* a program waiting to be put in memory by LOAD"",8,1: its bytes, without the load address */
	C64_MEDIUM_TAPE     /* a TAP in the tape deck, which its deck state plays */
} c64_medium;

enum
{
	C64_MEDIUM_COUNT = 5
};

/* A medium's fingerprint: its length and its bytes' FNV-1a hash; zeros when none is held. */
typedef struct c64_media_print
{
	uint64_t len;
	uint64_t hash;
} c64_media_print;

/* The tape deck (tap.h): its tape is the machine's C64_MEDIUM_TAPE. */
typedef struct c64_tape_deck
{
	uint64_t pos;    /* the next pulse's place in the file */
	int32_t wait;    /* cycles to the pulse before it */
	uint32_t unread; /* rises with each pulse nothing had read the last of, and falls with the others */
	bool playing;    /* PLAY is down, which the processor port's bit 4 shows */
} c64_tape_deck;

/* ---- The VIC-II ------------------------------------------------------------------------------------------------- */

/* VIC-II register file plus raster and interrupt state. vic.c renders the picture; machine_clock.c's tick_vic steps the
   raster, the bad lines and the sprites' DMA through each line. */
typedef struct c64_vic_write
{
	int32_t delay;
	uint8_t reg;
	uint8_t value;
} c64_vic_write;

enum
{
	C64_VIC_PENDING_WRITES = 4
};

typedef struct c64_vic
{
	uint8_t regs[0x40];      /* $D000-$D03F as written; read_vic applies read semantics */
	uint16_t raster_compare; /* raster line that raises the raster IRQ */
	uint8_t irq_enable;      /* $D01A interrupt enable mask */
	uint8_t irq_status;      /* $D019 interrupt status (bit 7 = active) */
	int32_t raster_line;     /* current raster line (0 .. 311) */
	int32_t line_cycle;      /* cycle position within the current raster line */
	bool bad_lines;          /* DEN was set on raster $30, so this frame has bad lines */
	bool raster_matched;     /* the compare matches this line and has raised its interrupt */
	/* The character display: VC, VCBASE and RC count the video matrix and the pixel rows as the bad lines direct them. */
	bool bad_line; /* this line is one, as decided where the fetches begin */
	bool display;  /* display state; idle state draws the byte at $3FFF */
	uint16_t vc;
	uint16_t vcbase;
	uint8_t rc;
	uint8_t matrix[40];        /* screen codes */
	uint8_t matrix_colour[40]; /* colour RAM nybbles */
	/* The sprites, a bit each: DMA fetching their data, shown on the line being drawn, and the flip-flop that holds an
	   expanded sprite's row for two lines. */
	uint8_t sprite_dma;
	uint8_t sprite_shown;
	uint8_t sprite_advance;
	uint8_t sprite_mc[8];
	uint8_t sprite_mcbase[8];
	uint8_t sprite_data[8][3]; /* the row each one shows on the line being drawn */
	/* The sprites still to fetch their row for the next line, each in its own cycles, and the cycles their fetches still
	   take the bus for, bit k the k-th from where sprite DMA is decided (tick_vic). */
	uint8_t sprite_fetch;
	uint32_t sprite_bus;
	/* CPU writes made in an instruction's last cycle, which tick_vic applies as it reaches that cycle. */
	c64_vic_write pending[C64_VIC_PENDING_WRITES];
	int32_t pending_count;
} c64_vic;

/* ---- The SID player -------------------------------------------------------------------------------------------- */

/* The on-screen front end for a playing PSID or RSID tune: the metadata, the sub-tune list and the level meters are
   painted into the emulated text screen once per exec(), and the number keys and X are read from the keyboard matrix.
   The tune's file is the machine's C64_MEDIUM_TUNE. */
typedef struct c64_sid_player
{
	bool active;
	char title[C64_SID_TUNE_TEXT_CAP]; /* NUL-terminated, as the header's are read */
	char author[C64_SID_TUNE_TEXT_CAP];
	char released[C64_SID_TUNE_TEXT_CAP];
	bool chip_8580;    /* the SID model in use */
	bool timed_by_cia; /* play routine driven by a CIA timer, not the raster */
	uint32_t songs;
	uint32_t song; /* 1-based, the sub-tune now playing */
	uint16_t screen_base;
	int64_t start_ticks; /* clock_ticks when this sub-tune started */
	uint32_t clock_hz;
	uint8_t prev_keys[8];
	uint8_t peak[3]; /* decaying peak-hold marker per voice */
} c64_sid_player;

/* A player as it is when nothing plays. */
c64_sid_player c64_sid_player_initial(void);

/* ---- The debugger and profiler ------------------------------------------------------------------------------- */

/* The per-address profile: its counters, and the two tables of 65,536 counters in the block, which exist only where the
   config asks for a profiler (their dd_ref len is 0 otherwise). */
typedef struct c64_profile_state
{
	uint64_t total_cycles;
	uint64_t total_instructions;
	uint64_t irq_count;
	uint64_t irq_cycles;
	uint64_t max_irq_cycles;
	uint64_t nmi_count;
	c64_span_profile span;
	dd_ref pc_cycles; /* 65,536 uint64 counters, by PC */
	dd_ref pc_hits;   /* 65,536 uint64 counters, by PC */
} c64_profile_state;

/* The debugger, watchpoints, trace ring and cycle profiler. It is the last member of c64_machine_state, so a snapshot,
   which covers everything before it, leaves the traps, the trace and the profiler configuration as they are. */
typedef struct c64_debugger
{
	uint8_t bp_bits[8192];      /* 1 bit per 64 KiB address */
	uint64_t wp_read_pages[4];  /* 1 bit per 256-byte page */
	uint64_t wp_write_pages[4]; /* 1 bit per 256-byte page */
	bool has_breakpoints;
	bool has_read_watch;
	bool has_write_watch;
	bool break_on_brk;
	bool break_on_jam;
	bool trace_enabled;
	bool profiling;

	uint32_t next_id;
	uint32_t breakpoint_count;
	c64_breakpoint breakpoints[C64_MAX_BREAKPOINTS];
	uint32_t watchpoint_count;
	c64_watchpoint watchpoints[C64_MAX_WATCHPOINTS];

	/* The flight recorder: trace names the ring in the block (its length is the config's trace capacity); trace_size is
	   the entries in use, trace_head the next to write, trace_count the entries held. */
	dd_ref trace;
	size_t trace_size;
	size_t trace_head;
	size_t trace_count;

	c64_profile_state profile;
	int32_t irq_depth;
	int64_t irq_start_cycles;
	bool span_running;
	int64_t span_start_cycles;

	/* Per-instruction transient state during debug-enabled execution. */
	int32_t imm_addr;
	uint16_t current_pc;
	bool wp_triggered;
	c64_debug_event pending_event;
} c64_debugger;

/* ---- The machine's state ----------------------------------------------------------------------------------------- */

typedef struct c64_machine_state
{
	/* 6502 CPU registers */
	c64_cpu cpu;
	bool cpu_halted; /* set on an illegal JAM opcode; cleared on reset and set_registers */

	/* helper variables */
	int64_t instruction_count;
	int64_t clock_ticks;
	bool penalty_addr; /* set by indexed addressing when a page is crossed */
	int32_t bus_delay; /* cycles from the start of the instruction to its operand access; 0 between instructions */
	bool raw_ram;      /* a bare 6502 and flat 64K RAM: no banking, I/O or processor port (CPU test vectors) */

	uint8_t RAM[C64_RAM_SIZE];
	uint8_t color_ram[0x400]; /* $D800-$DBFF, 4-bit cells, apart from the RAM beneath */

	/* Memory banking, driven by the processor port at $0001. read_map: 0=RAM, 1=BASIC, 2=KERNAL, 3=CHAR ROM, 4=I/O,
	   5=cart ROML, 6=cart ROMH. write_map: 0=RAM, 1=I/O. */
	uint8_t read_map[256];
	uint8_t write_map[256];
	bool is_basic_on;
	bool is_kernal_on;
	bool is_io_on;
	bool is_char_on;
	uint32_t memory_map_key; /* the configuration the page tables were last built for */

	/* CPU interrupt lines */
	bool irq_pending; /* level-triggered: asserted while any IRQ source is active */
	bool nmi_pending; /* edge-triggered: set on the high->low NMI transition */
	bool ext_irq;     /* the expansion port's IRQ line (c64_machine_irq), released when taken */

	/* Chips */
	c64_cia cia1; /* keyboard, joysticks and the 60 Hz IRQ timer */
	c64_cia cia2; /* VIC bank select and the NMI timer */
	c64_vic vic;
	c64_sid_chip sid;   /* MOS 6581/8580 (sid.h) */
	c64_cartridge cart; /* a CRT cartridge: banks, ROML/ROMH and bank switching (cartridge.h) */

	/* The SID registers are write-only, so the last value written to each is kept for monitors, and counted. */
	uint8_t sid_regs[32];
	uint32_t sid_writes[32];

	/* The media held: each one's fingerprint (its bytes are the header's), and the pending program's load address. */
	c64_media_print media[C64_MEDIUM_COUNT];
	uint16_t program_load;
	c64_tape_deck deck;

	c64_sid_player sid_player;

	/* Autostart: typed text waits for the editor, and a program for the first of it. Text not taken by typing_deadline is
	   dropped. The entry autostart_disk starts is kept by its name as the directory stores it: a directory name is at most
	   16 bytes, and only a name an entry has exactly is kept. */
	int64_t typing_deadline;
	uint8_t autostart_entry[16];
	uint8_t autostart_entry_len;
	uint32_t typing_len;
	uint8_t typing[C64_TYPING_CAPACITY]; /* PETSCII waiting to be typed, from its start */

	/* Input */
	uint8_t joystick1;     /* CIA1 Port B ($DC01), bits active low */
	uint8_t joystick2;     /* CIA1 Port A ($DC00), bits active low */
	uint8_t key_matrix[8]; /* 8 rows (PA0-PA7) x 8 columns (PB0-PB7); a pressed key clears its column bit */

	/* Per-line scratch for drawing: the sprite drawn at each pixel, for sprite-sprite collisions (C64_NO_SPRITE where
	   none is), and foreground flags, for sprite-background collisions. */
	uint8_t sprite_collision[C64_FRAME_WIDTH];
	uint8_t fg_mask[C64_FRAME_WIDTH];

	/* Sound: when enabled, SID register writes are timestamped so generate_audio can replay them at cycle accuracy; when
	   disabled they apply at once and no sound is made. */
	bool audio_enabled;

	/* Not saved by a snapshot: the debugger, which must be the last member. */
	c64_debugger dbg;
} c64_machine_state;

/* A queued key change: a matrix position and whether it is pressed, or the RESTORE pulse (row C64_RESTORE_ROW). */
typedef struct c64_queued_key
{
	uint8_t row;
	uint8_t col;
	bool pressed;
} c64_queued_key;

enum
{
	C64_STOCK_KERNAL_LOAD = 0xF4A5,
	C64_STOCK_EDITOR_WAIT = 0xE5CD
};

/* The machine: one block. The header, then the state, whose prefix up to st.dbg a snapshot copies; then the scratch, the
   trace ring and the profile tables, which lie after this struct at the offsets the layout gave. */
struct c64_machine
{
	uint32_t magic;                     /* C64_MACHINE_MAGIC */
	uint16_t kernal_load;               /* default LOAD vector's target in this KERNAL */
	uint16_t editor_wait;               /* screen editor's keyboard wait in this KERNAL */
	c64_config config;                  /* as given to init: the ROMs the machine holds */
	size_t size;                        /* the whole block */
	dd_ref scratch;                     /* scratch memory for calls that read media (not saved) */
	dd_view_u8 media[C64_MEDIUM_COUNT]; /* the media held, the caller's bytes (not saved) */
	dd_image_slice picture;             /* where the VIC-II draws; pixels null: nowhere (not saved) */
	size_t key_count;                   /* the queued key changes (not saved) */
	c64_queued_key keys[C64_KEY_QUEUE_CAPACITY];
	c64_machine_state st;
};

/* The state of a block, and the block a state lies in. Both are positions within the block, not stored pointers. */
static inline c64_machine_state* c64_state_of(c64_machine* m)
{
	return &m->st;
}
static inline c64_machine* c64_machine_of(c64_machine_state* s)
{
	return (c64_machine*)(void*)((uint8_t*)s - offsetof(c64_machine, st));
}
static inline const c64_machine* c64_machine_of_const(const c64_machine_state* s)
{
	return (const c64_machine*)(const void*)((const uint8_t*)s - offsetof(c64_machine, st));
}

/* The bytes a ref names in the block: the scratch, the trace ring and the profile tables. */
static inline dd_view_u8 c64_block_view(const c64_machine* m, dd_ref r)
{
	C64_CHECK((size_t)r.off <= m->size && (size_t)r.len <= m->size - r.off);
	return dd_view_u8_make((const uint8_t*)m + r.off, r.len);
}

static inline dd_slice_u8 c64_block_slice(c64_machine* m, dd_ref r)
{
	C64_CHECK((size_t)r.off <= m->size && (size_t)r.len <= m->size - r.off);
	return dd_slice_u8_make((uint8_t*)m + r.off, r.len);
}

/* A medium's bytes, as the caller lent them: empty when none is held. */
static inline dd_view_u8 c64_medium_bytes(const c64_machine_state* s, c64_medium which)
{
	return c64_machine_of_const(s)->media[which];
}

static inline bool c64_medium_held(const c64_machine_state* s, c64_medium which)
{
	return s->media[which].len != 0;
}

/* The ROMs the machine runs. */
static inline const c64_roms* c64_state_roms(const c64_machine_state* s)
{
	return &c64_machine_of_const(s)->config.roms;
}

/* Whether the VIC-II has a picture to draw into. */
static inline bool c64_state_drawing(const c64_machine_state* s)
{
	return c64_machine_of_const(s)->picture.pixels != NULL;
}

/* ---- Functions the sources share ------------------------------------------------------------------------------- */

/* machine_bus.c: reset, banking, the memory bus, the I/O registers and the interrupt lines. */
void c64_state_reset(c64_machine_state* s);
void c64_state_update_memory_map(c64_machine_state* s);
uint8_t c64_state_ram_read_fetch(c64_machine_state* s, uint16_t address);
uint8_t c64_state_ram_read(c64_machine_state* s, uint16_t address);
void c64_state_ram_write(c64_machine_state* s, uint16_t address, uint8_t value);
uint8_t c64_state_read_vic(c64_machine_state* s, uint16_t address);
void c64_state_write_vic(c64_machine_state* s, uint16_t address, uint8_t value);
void c64_state_vic_bus_write(c64_machine_state* s, uint16_t address, uint8_t value);
uint8_t c64_state_read_cia1(c64_machine_state* s, uint16_t address);
void c64_state_write_cia1(c64_machine_state* s, uint16_t address, uint8_t value);
uint8_t c64_state_read_cia2(c64_machine_state* s, uint16_t address);
void c64_state_write_cia2(c64_machine_state* s, uint16_t address, uint8_t value);
uint8_t c64_state_read_tod(c64_cia* c, uint32_t reg);
void c64_state_write_tod(c64_cia* c, uint32_t reg, uint8_t value);
void c64_state_tick_cia(c64_machine_state* s, c64_cia* c, int32_t cycles, bool is_cia2);
void c64_state_tick_tod(c64_machine_state* s, c64_cia* c, int32_t cycles, bool is_cia2);
uint8_t c64_state_sid_read(c64_machine_state* s, uint16_t reg);
void c64_state_sid_write(c64_machine_state* s, uint16_t reg, uint8_t value);
void c64_state_update_vic_irq(c64_machine_state* s);
void c64_state_update_irq_line(c64_machine_state* s);
void c64_state_update_nmi(c64_machine_state* s);
/* The processor port's pins, as a read of $01 gives them: the latch's bits for outputs, and the pulled-up level for inputs,
   which PLAY on the tape deck holds down for bit 4. */
uint8_t c64_state_port_pins(const c64_machine_state* s);
/* A falling edge on CIA1's FLAG pin, which the tape deck reads onto. */
void c64_state_cia1_flag(c64_machine_state* s);
void c64_state_check_raster_compare(c64_machine_state* s);

/* machine_clock.c: the VIC's raster timing and the per-span hardware clock. */
int32_t c64_state_tick_vic(c64_machine_state* s, int32_t cycles);
void c64_state_step_hardware(c64_machine_state* s, int32_t cycles);
/* Whether a VIC-II's bytes, as a snapshot holds them, are a state its code can run: its bools 0 or 1, and its raster,
   pending writes and sprite DMA within what tick_vic steps them through. */
bool c64_vic_fits(dd_view_u8 vic);

/* machine_media.c: the media the machine holds, the KERNAL's LOAD served from the mounted disk, and the screen editor's
   typed input. c64_media_hold lends the machine a medium, fingerprinting it; c64_media_drop lets go of it. */
uint64_t c64_media_hash(dd_view_u8 bytes);
void c64_media_hold(c64_machine_state* s, c64_medium which, dd_view_u8 bytes);
void c64_media_drop(c64_machine_state* s, c64_medium which);
bool c64_state_autostart_pending(const c64_machine_state* s);
bool c64_state_kernal_load(c64_machine_state* s);
void c64_state_editor_waiting(c64_machine_state* s);

/* machine_sid.c: the SID tune player's step, run before each exec. */
void c64_sid_player_step(c64_machine* m);

/* disk.c: where a tape's file lies in it, chosen as c64_tape_file_size chooses one: the address it loads at, and its data,
   a view of tape. */
dd_status c64_tape_file_locate(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, uint16_t* load,
                               dd_view_u8* data);

/* debug.c: passive introspection, and the debugger's hooks on the bus. */
uint8_t c64_debug_peek(const c64_machine_state* s, uint16_t address);
uint8_t c64_debug_peek_space(const c64_machine_state* s, c64_memory_space space, uint16_t address);
void c64_debug_capture(const c64_machine_state* s, c64_debug_snapshot* out);
void c64_debug_rebuild_masks(c64_debugger* d);
void c64_debug_on_read(c64_machine_state* s, uint16_t addr, uint8_t value);
void c64_debug_on_write(c64_machine_state* s, uint16_t addr, uint8_t old_val, uint8_t new_val);
void c64_debug_record_trace(c64_machine* m, uint16_t pc);

#ifdef __cplusplus
}
#endif

#endif
