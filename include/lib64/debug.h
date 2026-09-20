#ifndef LIB64_DEBUG_H
#define LIB64_DEBUG_H

/* lib64 by Zac Walker
 *
 * What a monitor, debugger or profiler sees of a running machine: passive chip snapshots (CPU, banking, VIC-II with
 * sprites, CIA, SID, vectors and disassembly), execution traps (breakpoints, memory watchpoints, BRK and JAM), an
 * instruction trace ring, and a cycle profiler.
 *
 * Taking a debug snapshot perturbs nothing. Registers that latch or clear on a real read, such as CIA $DC0D and VIC
 * $D019, $D01E and $D01F, are taken from the emulated chips rather than read through the bus.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	C64_DISASSEMBLY_LINES = 12
};

typedef struct c64_disassembly_line
{
	uint16_t address;
	uint8_t length; /* 1-3 */
	uint8_t bytes[3];
	char text[20]; /* such as "LDA ($FB),Y", NUL-terminated */
} c64_disassembly_line;

typedef struct c64_sprite_snapshot
{
	uint16_t x;      /* 9-bit X ($D000+2i plus bit i of $D010) */
	uint8_t y;       /* $D001+2i */
	uint8_t pointer; /* byte at screen_base + $03F8 + i (in VIC RAM) */
	uint8_t color;   /* $D027+i (low 4 bits) */
	bool enabled;
	bool multicolor;
	bool expand_x;
	bool expand_y;
	bool behind_bg;
} c64_sprite_snapshot;

typedef struct c64_debug_snapshot
{
	/* --- CPU ------------------------------------------------------------------------------------------------ */
	uint16_t pc;
	uint8_t a, x, y, sp, status;
	int64_t cycles, instructions;
	bool irq_pending, nmi_pending;
	bool halted; /* true after executing an illegal JAM opcode */

	/* --- Banking (the processor port at $01) ---------------------------------------------------------------- */
	uint8_t port;
	bool basic_on, kernal_on, io_on, char_on;
	bool cart_inserted;

	/* --- Interrupt vectors (passive peek of RAM) ------------------------------------------------------------ */
	uint16_t irq_vector;    /* KERNAL IRQ vector at $0314/$0315 */
	uint16_t nmi_vector;    /* KERNAL NMI vector at $0318/$0319 */
	uint16_t hw_irq_vector; /* hardware IRQ vector in RAM at $FFFE/$FFFF */
	uint16_t hw_nmi_vector; /* hardware NMI vector in RAM at $FFFA/$FFFB */

	/* --- VIC-II --------------------------------------------------------------------------------------------- */
	uint8_t ctrl1, ctrl2, mem_ptr; /* $D011, $D016, $D018 */
	uint8_t border, background;    /* $D020, $D021 */
	uint8_t bg_colors[3];          /* $D022-$D024 (low 4 bits) */
	uint8_t sprite_mc[2];          /* $D025-$D026 (low 4 bits) */
	uint16_t raster, raster_compare;
	uint8_t vic_irq_enable, vic_irq_status;
	uint8_t sprite_enable, sprite_sprite_hit, sprite_bg_hit;
	uint16_t vic_bank, screen_base, char_base, bitmap_base;
	dd_string mode; /* the graphics mode's name, static text */
	c64_sprite_snapshot sprites[8];

	/* --- CIA1 and CIA2 -------------------------------------------------------------------------------------- */
	/* Index 0 is CIA1's timer A, 1 its timer B, 2 CIA2's timer A, 3 its timer B. */
	uint16_t timer[4];
	uint8_t timer_ctrl[4];
	bool timer_running[4];
	uint8_t cia_icr[2], cia_mask[2];

	/* --- SID ------------------------------------------------------------------------------------------------ */
	/* The last value written to each write-only register ($D400-$D41E), and each voice's live envelope level, which is
	   what says whether it sounds. */
	uint8_t sid[32];
	uint8_t sid_env[3];

	/* --- Disassembly window --------------------------------------------------------------------------------- */
	c64_disassembly_line disassembly[C64_DISASSEMBLY_LINES];
	uint32_t disassembly_count;
	uint32_t current; /* the index in disassembly of the line at pc */
} c64_debug_snapshot;

/* Which address space peek and poke target. */
typedef enum c64_memory_space
{
	C64_MEMORY_CPU,   /* through current $01 banking (I/O returns RAM beneath on peek, side-effect free) */
	C64_MEMORY_RAM,   /* raw 64 KiB physical RAM (sees RAM beneath ROMs and I/O) */
	C64_MEMORY_COLOR, /* 1 KiB VIC-II colour RAM ($0000-$03FF or $D800-$DBFF) */
	C64_MEMORY_VIC,   /* 64 VIC-II registers ($00-$3F, passive on peek without clearing latches) */
	C64_MEMORY_CIA1,  /* 16 CIA1 registers ($00-$0F, passive on peek without clearing ICR) */
	C64_MEMORY_CIA2,  /* 16 CIA2 registers ($00-$0F, passive on peek without clearing ICR) */
	C64_MEMORY_SID    /* 32 SID write-shadow registers ($00-$1F) */
} c64_memory_space;

typedef struct c64_cpu_registers
{
	uint16_t pc;
	uint8_t a, x, y, sp, status;
} c64_cpu_registers;

/* The accesses that trip a memory watchpoint: a bit each. */
typedef enum c64_watch_kind
{
	C64_WATCH_READ = 0x01,
	C64_WATCH_WRITE = 0x02,
	C64_WATCH_CHANGE = 0x04 /* fires on a write only when the new value differs from the old */
} c64_watch_kind;

typedef enum c64_stop_reason
{
	C64_STOP_NONE = 0,   /* completed the requested step, frames or cycles */
	C64_STOP_BREAKPOINT, /* PC hit an execution breakpoint */
	C64_STOP_WATCHPOINT, /* memory access hit a watchpoint */
	C64_STOP_BRK,        /* reached BRK ($00) with break_on_brk enabled */
	C64_STOP_JAM,        /* executed an illegal JAM opcode (CPU halted) */
	C64_STOP_RASTER,     /* reached the requested raster line */
	C64_STOP_STEP_DONE,  /* step_over or step_out reached its target */
	C64_STOP_CYCLE_LIMIT /* hit the safety cycle cap during step_over, step_out or run_to_raster */
} c64_stop_reason;

typedef struct c64_debug_event
{
	c64_stop_reason reason;
	uint32_t id; /* the breakpoint's or watchpoint's id, where one stopped it */
	uint16_t pc;
	uint16_t address; /* the address a watchpoint saw accessed */
	uint8_t old_value;
	uint8_t new_value;
	bool is_write;
	uint16_t raster;
	int64_t cycles;
} c64_debug_event;

/* Whether an event stopped the machine: its reason is not C64_STOP_NONE. */
bool c64_debug_event_stopped(c64_debug_event event);

typedef struct c64_breakpoint
{
	uint32_t id;
	uint16_t address;
	bool enabled;
	bool temporary;        /* removed when hit */
	uint32_t ignore_count; /* skip this many hits before stopping */
	uint32_t hits;
} c64_breakpoint;

typedef struct c64_watchpoint
{
	uint32_t id;
	uint16_t start; /* inclusive */
	uint16_t end;   /* inclusive */
	uint8_t kind;   /* c64_watch_kind bits */
	bool enabled;
	bool has_match; /* fire only when the value equals match_value */
	uint8_t match_value;
	uint32_t hits;
} c64_watchpoint;

typedef struct c64_trace_entry
{
	uint16_t pc;
	uint8_t bytes[3];
	uint8_t length;
	uint8_t a, x, y, sp, status;
	uint16_t raster;
	int64_t cycles;
} c64_trace_entry;

typedef struct c64_span_profile
{
	bool active;
	uint16_t start_pc;
	uint16_t end_pc;
	uint64_t count;
	uint64_t total_cycles;
	uint64_t min_cycles;
	uint64_t max_cycles;
	uint64_t over_budget; /* spans exceeding one PAL frame (19656 cycles) */
} c64_span_profile;

/* A profile's totals and span. Its per-address counts - 65536 cycle counts and 65536 hit counts, indexed by PC - are
   written into the slices a caller passes to c64_machine_stop_profile, which are large uniform data and so the caller's
   own memory. */
typedef struct c64_profile_data
{
	uint64_t total_cycles;
	uint64_t total_instructions;
	uint64_t irq_count;
	uint64_t irq_cycles;
	uint64_t max_irq_cycles;
	uint64_t nmi_count;
	c64_span_profile span;
} c64_profile_data;

typedef struct c64_slice_breakpoint
{
	c64_breakpoint* p;
	size_t len;
} c64_slice_breakpoint;

typedef struct c64_slice_watchpoint
{
	c64_watchpoint* p;
	size_t len;
} c64_slice_watchpoint;

typedef struct c64_slice_trace_entry
{
	c64_trace_entry* p;
	size_t len;
} c64_slice_trace_entry;

/* Disassembles the 6502 instruction at address from up to its first three bytes (bytes shorter than three read as zero)
   into out as text, NUL-terminated where it fits. Answers its length in bytes: 1-3, and 1 for a JAM opcode. */
size_t c64_disassemble(uint16_t address, dd_view_u8 bytes, dd_slice_u8 out);

#ifdef __cplusplus
}
#endif

#endif
