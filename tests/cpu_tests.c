/* lib64 by Zac Walker
 *
 * The 6510: its instructions, flags, addressing modes and cycle counts, the undocumented opcodes as the NMOS part runs
 * them, each case on a fresh machine with RAM everywhere.
 */

#include "c64_test.h"

#include <string.h>

enum
{
	CHECK_A = 0x01,
	CHECK_X = 0x02,
	CHECK_Y = 0x04,
	CHECK_SP = 0x08,
	CHECK_MEM = 0x10,
	CHECK_MEM2 = 0x20
};

typedef struct cpu_poke
{
	uint16_t at;
	uint8_t len;
	uint8_t bytes[3];
} cpu_poke;

/* A program run to its trap, what it finds in memory first, and what must hold after: the registers and memory its
   checks name, the flags set and the flags clear. */
typedef struct cpu_case
{
	const char* name;
	uint8_t code[12];
	uint8_t len;
	cpu_poke pokes[2];
	uint32_t checks;
	uint8_t a;
	uint8_t x;
	uint8_t y;
	uint8_t sp;
	uint16_t mem_at;
	uint8_t mem;
	uint16_t mem2_at;
	uint8_t mem2;
	uint8_t set;
	uint8_t clear;
} cpu_case;

/* The cycles one instruction at $0200 takes, from X, Y and the status given. */
typedef struct cpu_cycle_case
{
	const char* name;
	uint8_t code[3];
	uint8_t len;
	uint8_t x;
	uint8_t y;
	uint8_t status;
	int64_t cycles;
} cpu_cycle_case;

static bool case_holds(const cpu_case* c, const c64_machine_state* s)
{
	bool ok = (s->cpu.status & c->set) == c->set && (s->cpu.status & c->clear) == 0;
	if ((c->checks & CHECK_A) != 0)
	{
		ok = ok && s->cpu.a == c->a;
	}
	if ((c->checks & CHECK_X) != 0)
	{
		ok = ok && s->cpu.x == c->x;
	}
	if ((c->checks & CHECK_Y) != 0)
	{
		ok = ok && s->cpu.y == c->y;
	}
	if ((c->checks & CHECK_SP) != 0)
	{
		ok = ok && s->cpu.sp == c->sp;
	}
	if ((c->checks & CHECK_MEM) != 0)
	{
		ok = ok && s->RAM[c->mem_at] == c->mem;
	}
	if ((c->checks & CHECK_MEM2) != 0)
	{
		ok = ok && s->RAM[c->mem2_at] == c->mem2;
	}
	return ok;
}

typedef struct cpu_case_list
{
	const cpu_case* p;
	size_t len;
} cpu_case_list;

typedef struct cpu_cycle_case_list
{
	const cpu_cycle_case* p;
	size_t len;
} cpu_cycle_case_list;

static void run_cases(dd_test* t, cpu_case_list cases)
{
	for (size_t i = 0; i < cases.len; ++i)
	{
		const cpu_case* c = &cases.p[i];
		c64_machine* m = c64_test_cpu_machine(t);
		if (m == NULL)
		{
			return;
		}
		for (size_t p = 0; p < 2; ++p)
		{
			memcpy(m->st.RAM + c->pokes[p].at, c->pokes[p].bytes, c->pokes[p].len);
		}
		c64_test_cpu_run(m, dd_view_u8_make(c->code, c->len));
		(void)dd_test_expect(t, case_holds(c, &m->st), c->name, __FILE__, __LINE__);
		c64_test_free(t, m);
	}
}

static void run_cycle_cases(dd_test* t, cpu_cycle_case_list cases)
{
	for (size_t i = 0; i < cases.len; ++i)
	{
		const cpu_cycle_case* c = &cases.p[i];
		c64_machine* m = c64_test_cpu_machine(t);
		int64_t before;
		if (m == NULL)
		{
			return;
		}
		memcpy(m->st.RAM + 0x0200, c->code, c->len);
		m->st.cpu.x = c->x;
		m->st.cpu.y = c->y;
		m->st.cpu.pc = 0x0200;
		m->st.cpu.status = c->status;
		before = m->st.clock_ticks;
		c64_machine_exec(m, 1);
		(void)dd_test_expect(t, m->st.clock_ticks - before == c->cycles, c->name, __FILE__, __LINE__);
		c64_test_free(t, m);
	}
}

/* clang-format off */
static const cpu_case loads[] = {
	{.name = "LDA #0 sets Z", .code = {0xA9, 0x00}, .len = 2, .checks = CHECK_A, .a = 0x00,
	 .set = C64_FLAG_ZERO, .clear = C64_FLAG_SIGN},
	{.name = "LDA #$80 sets N", .code = {0xA9, 0x80}, .len = 2, .checks = CHECK_A, .a = 0x80,
	 .set = C64_FLAG_SIGN, .clear = C64_FLAG_ZERO},
	{.name = "TAX transfers A to X", .code = {0xA9, 0x42, 0xAA}, .len = 3, .checks = CHECK_X, .x = 0x42},
};

static const cpu_case arithmetic[] = {
	{.name = "ADC signed overflow", .code = {0x18, 0xA9, 0x50, 0x69, 0x50}, .len = 5, .checks = CHECK_A, .a = 0xA0,
	 .set = C64_FLAG_OVERFLOW | C64_FLAG_SIGN, .clear = C64_FLAG_CARRY},
	{.name = "ADC carry out", .code = {0x18, 0xA9, 0xFF, 0x69, 0x01}, .len = 5, .checks = CHECK_A, .a = 0x00,
	 .set = C64_FLAG_CARRY | C64_FLAG_ZERO},
	{.name = "ADC decimal 09+01=10", .code = {0xF8, 0x18, 0xA9, 0x09, 0x69, 0x01}, .len = 6, .checks = CHECK_A,
	 .a = 0x10},
	{.name = "ADC decimal 99+01 carries", .code = {0xF8, 0x18, 0xA9, 0x99, 0x69, 0x01}, .len = 6, .checks = CHECK_A,
	 .a = 0x00, .set = C64_FLAG_CARRY},
	{.name = "SBC borrowless", .code = {0x38, 0xA9, 0x50, 0xE9, 0x10}, .len = 5, .checks = CHECK_A, .a = 0x40,
	 .set = C64_FLAG_CARRY},
	{.name = "SBC with borrow", .code = {0x18, 0xA9, 0x50, 0xE9, 0x10}, .len = 5, .checks = CHECK_A, .a = 0x3F},
	{.name = "SBC decimal 50-25=25", .code = {0xF8, 0x38, 0xA9, 0x50, 0xE9, 0x25}, .len = 6, .checks = CHECK_A,
	 .a = 0x25, .set = C64_FLAG_CARRY},
};

/* Value and carry are deterministic on the NMOS 6502: cases drawn from Bruce Clark's decimal-mode reference. */
static const cpu_case decimal[] = {
	{.name = "ADC decimal 24+56=80", .code = {0xF8, 0x18, 0xA9, 0x24, 0x69, 0x56}, .len = 6, .checks = CHECK_A,
	 .a = 0x80, .clear = C64_FLAG_CARRY},
	{.name = "ADC decimal 93+82=175 carries", .code = {0xF8, 0x18, 0xA9, 0x93, 0x69, 0x82}, .len = 6,
	 .checks = CHECK_A, .a = 0x75, .set = C64_FLAG_CARRY},
	{.name = "ADC decimal 50+50=100 carries", .code = {0xF8, 0x18, 0xA9, 0x50, 0x69, 0x50}, .len = 6,
	 .checks = CHECK_A, .a = 0x00, .set = C64_FLAG_CARRY},
	{.name = "SBC decimal 00-01 borrows to 99", .code = {0xF8, 0x38, 0xA9, 0x00, 0xE9, 0x01}, .len = 6,
	 .checks = CHECK_A, .a = 0x99, .clear = C64_FLAG_CARRY},
	{.name = "SBC decimal 46-12=34", .code = {0xF8, 0x38, 0xA9, 0x46, 0xE9, 0x12}, .len = 6, .checks = CHECK_A,
	 .a = 0x34, .set = C64_FLAG_CARRY},
	{.name = "SBC decimal 32-02 with borrow-in = 29", .code = {0xF8, 0x18, 0xA9, 0x32, 0xE9, 0x02}, .len = 6,
	 .checks = CHECK_A, .a = 0x29},
};

static const cpu_case logic[] = {
	{.name = "AND immediate", .code = {0xA9, 0xCC, 0x29, 0x0F}, .len = 4, .checks = CHECK_A, .a = 0x0C},
	{.name = "ORA immediate", .code = {0xA9, 0xC0, 0x09, 0x0F}, .len = 4, .checks = CHECK_A, .a = 0xCF},
	{.name = "EOR immediate", .code = {0xA9, 0xFF, 0x49, 0x0F}, .len = 4, .checks = CHECK_A, .a = 0xF0},
	{.name = "ASL A", .code = {0xA9, 0x81, 0x0A}, .len = 3, .checks = CHECK_A, .a = 0x02, .set = C64_FLAG_CARRY},
	{.name = "LSR A", .code = {0xA9, 0x03, 0x4A}, .len = 3, .checks = CHECK_A, .a = 0x01, .set = C64_FLAG_CARRY},
	{.name = "ROL A through carry", .code = {0x38, 0xA9, 0x80, 0x2A}, .len = 4, .checks = CHECK_A, .a = 0x01,
	 .set = C64_FLAG_CARRY},
	{.name = "ROR A through carry", .code = {0x38, 0xA9, 0x01, 0x6A}, .len = 4, .checks = CHECK_A, .a = 0x80,
	 .set = C64_FLAG_CARRY | C64_FLAG_SIGN},
};

static const cpu_case inc_dec[] = {
	{.name = "INX wraps to 0", .code = {0xA2, 0xFF, 0xE8}, .len = 3, .checks = CHECK_X, .x = 0x00,
	 .set = C64_FLAG_ZERO},
	{.name = "DEX wraps to $FF", .code = {0xA2, 0x00, 0xCA}, .len = 3, .checks = CHECK_X, .x = 0xFF,
	 .set = C64_FLAG_SIGN},
	{.name = "INC memory", .code = {0xA9, 0x7F, 0x8D, 0x00, 0x03, 0xEE, 0x00, 0x03}, .len = 8, .checks = CHECK_MEM,
	 .mem_at = 0x0300, .mem = 0x80},
	{.name = "DEC memory", .code = {0xA9, 0x01, 0x8D, 0x00, 0x03, 0xCE, 0x00, 0x03}, .len = 8, .checks = CHECK_MEM,
	 .mem_at = 0x0300, .mem = 0x00},
};

static const cpu_case addressing[] = {
	{.name = "STA zero-page,X", .code = {0xA2, 0x05, 0xA9, 0xAA, 0x95, 0x80}, .len = 6, .checks = CHECK_MEM,
	 .mem_at = 0x85, .mem = 0xAA},
	{.name = "LDA absolute,X", .code = {0xA2, 0x03, 0xBD, 0x10, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0313, .len = 1, .bytes = {0x77}}}, .checks = CHECK_A, .a = 0x77},
	{.name = "LDA (indirect),Y", .code = {0xA0, 0x02, 0xB1, 0x10}, .len = 4,
	 .pokes = {{.at = 0x0010, .len = 2, .bytes = {0x00, 0x04}}, {.at = 0x0402, .len = 1, .bytes = {0x99}}},
	 .checks = CHECK_A, .a = 0x99},
};

static const cpu_case compares[] = {
	{.name = "CMP equal", .code = {0xA9, 0x50, 0xC9, 0x50}, .len = 4, .set = C64_FLAG_ZERO | C64_FLAG_CARRY},
	{.name = "CMP greater", .code = {0xA9, 0x50, 0xC9, 0x40}, .len = 4, .set = C64_FLAG_CARRY,
	 .clear = C64_FLAG_ZERO},
	{.name = "CMP less", .code = {0xA9, 0x40, 0xC9, 0x50}, .len = 4, .set = C64_FLAG_SIGN, .clear = C64_FLAG_CARRY},
	{.name = "BIT sets N/V from memory", .code = {0xA9, 0x00, 0x2C, 0x00, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0xC0}}},
	 .set = C64_FLAG_SIGN | C64_FLAG_OVERFLOW | C64_FLAG_ZERO},
};

static const cpu_case flow[] = {
	{.name = "PHA/PLA round-trip", .code = {0xA9, 0x33, 0x48, 0xA9, 0x00, 0x68}, .len = 6, .checks = CHECK_A,
	 .a = 0x33},
	{.name = "JSR/RTS", .code = {0x20, 0x20, 0x02, 0x8D, 0x00, 0x03}, .len = 6,
	 .pokes = {{.at = 0x0220, .len = 3, .bytes = {0xA9, 0x5A, 0x60}}}, .checks = CHECK_A | CHECK_MEM, .a = 0x5A,
	 .mem_at = 0x0300, .mem = 0x5A},
	{.name = "BEQ taken skips code", .code = {0xA9, 0x00, 0xF0, 0x02, 0xA9, 0xFF}, .len = 6, .checks = CHECK_A,
	 .a = 0x00},
	{.name = "BNE not taken falls through", .code = {0xA9, 0x00, 0xD0, 0x02, 0xA9, 0xFF}, .len = 6,
	 .checks = CHECK_A, .a = 0xFF},
};

static const cpu_case undocumented[] = {
	{.name = "LAX loads A and X", .code = {0xAF, 0x00, 0x03}, .len = 3,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x5A}}}, .checks = CHECK_A | CHECK_X, .a = 0x5A, .x = 0x5A},
	{.name = "SAX stores A AND X", .code = {0xA9, 0xF0, 0xA2, 0x3C, 0x8F, 0x00, 0x03}, .len = 7,
	 .checks = CHECK_MEM, .mem_at = 0x0300, .mem = 0x30},
	{.name = "DCP decrements then compares", .code = {0xA9, 0x40, 0xCF, 0x00, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x41}}}, .checks = CHECK_MEM, .mem_at = 0x0300, .mem = 0x40,
	 .set = C64_FLAG_ZERO | C64_FLAG_CARRY},
	{.name = "ISC increments then subtracts", .code = {0x38, 0xA9, 0x20, 0xEF, 0x00, 0x03}, .len = 6,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x0F}}}, .checks = CHECK_A | CHECK_MEM, .a = 0x10,
	 .mem_at = 0x0300, .mem = 0x10, .set = C64_FLAG_CARRY},
	{.name = "SLO shifts then ORs", .code = {0xA9, 0x01, 0x0F, 0x00, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x81}}}, .checks = CHECK_A | CHECK_MEM, .a = 0x03,
	 .mem_at = 0x0300, .mem = 0x02, .set = C64_FLAG_CARRY},
	{.name = "RLA rotates then ANDs", .code = {0x38, 0xA9, 0x0F, 0x2F, 0x00, 0x03}, .len = 6,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x81}}}, .checks = CHECK_A | CHECK_MEM, .a = 0x03,
	 .mem_at = 0x0300, .mem = 0x03, .set = C64_FLAG_CARRY},
	{.name = "SRE shifts then EORs", .code = {0xA9, 0xFF, 0x4F, 0x00, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x03}}}, .checks = CHECK_A | CHECK_MEM, .a = 0xFE,
	 .mem_at = 0x0300, .mem = 0x01, .set = C64_FLAG_CARRY},
	{.name = "RRA rotates then adds the carry it shifted out", .code = {0x18, 0xA9, 0x10, 0x6F, 0x00, 0x03},
	 .len = 6, .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x03}}}, .checks = CHECK_A | CHECK_MEM, .a = 0x12,
	 .mem_at = 0x0300, .mem = 0x01},
	{.name = "ANC copies N into C", .code = {0xA9, 0xF0, 0x0B, 0x80}, .len = 4, .checks = CHECK_A, .a = 0x80,
	 .set = C64_FLAG_CARRY | C64_FLAG_SIGN},
	{.name = "ALR ANDs then shifts right", .code = {0xA9, 0xFF, 0x4B, 0x03}, .len = 4, .checks = CHECK_A, .a = 0x01,
	 .set = C64_FLAG_CARRY},
	{.name = "ARR rotates and sets C from bit 6", .code = {0x38, 0xA9, 0xFF, 0x6B, 0xC0}, .len = 5,
	 .checks = CHECK_A, .a = 0xE0, .set = C64_FLAG_CARRY, .clear = C64_FLAG_OVERFLOW},
	{.name = "SBX subtracts from A AND X", .code = {0xA9, 0xF0, 0xA2, 0x3C, 0xCB, 0x10}, .len = 6,
	 .checks = CHECK_X, .x = 0x20, .set = C64_FLAG_CARRY},
	{.name = "LAS ANDs memory with SP into A, X and SP", .code = {0xA0, 0x00, 0xBB, 0x00, 0x03}, .len = 5,
	 .pokes = {{.at = 0x0300, .len = 1, .bytes = {0x0F}}}, .checks = CHECK_A | CHECK_X | CHECK_SP, .a = 0x0D,
	 .x = 0x0D, .sp = 0x0D},
	{.name = "SHX stores X AND the high byte plus one", .code = {0xA2, 0xFF, 0xA0, 0x01, 0x9E, 0x00, 0x03}, .len = 7,
	 .checks = CHECK_MEM, .mem_at = 0x0301, .mem = 0x04},
};

/* Base timings and the 6502's page-cross penalty. */
static const cpu_cycle_case cycles[] = {
	{.name = "cycles: NOP = 2", .code = {0xEA}, .len = 1, .status = C64_FLAG_CONSTANT, .cycles = 2},
	{.name = "cycles: LDA # = 2", .code = {0xA9, 0x00}, .len = 2, .status = C64_FLAG_CONSTANT, .cycles = 2},
	{.name = "cycles: LDA zp = 3", .code = {0xA5, 0x00}, .len = 2, .status = C64_FLAG_CONSTANT, .cycles = 3},
	{.name = "cycles: LDA abs = 4", .code = {0xAD, 0x00, 0x02}, .len = 3, .status = C64_FLAG_CONSTANT, .cycles = 4},
	{.name = "cycles: LDA abs,X no page cross = 4", .code = {0xBD, 0x00, 0x02}, .len = 3, .x = 1,
	 .status = C64_FLAG_CONSTANT, .cycles = 4},
	{.name = "cycles: LDA abs,X page cross = 5", .code = {0xBD, 0xFF, 0x02}, .len = 3, .x = 1,
	 .status = C64_FLAG_CONSTANT, .cycles = 5},
	{.name = "cycles: LDA abs,Y page cross = 5", .code = {0xB9, 0xFF, 0x02}, .len = 3, .y = 1,
	 .status = C64_FLAG_CONSTANT, .cycles = 5},
	{.name = "cycles: JMP abs = 3", .code = {0x4C, 0x00, 0x02}, .len = 3, .status = C64_FLAG_CONSTANT, .cycles = 3},
	{.name = "cycles: JSR = 6", .code = {0x20, 0x00, 0x02}, .len = 3, .status = C64_FLAG_CONSTANT, .cycles = 6},
	{.name = "cycles: branch not taken = 2", .code = {0xF0, 0x02}, .len = 2, .status = C64_FLAG_CONSTANT,
	 .cycles = 2},
	{.name = "cycles: branch taken same page = 3", .code = {0xF0, 0x02}, .len = 2,
	 .status = C64_FLAG_CONSTANT | C64_FLAG_ZERO, .cycles = 3},
	{.name = "cycles: branch taken page cross = 4", .code = {0xF0, 0xFD}, .len = 2,
	 .status = C64_FLAG_CONSTANT | C64_FLAG_ZERO, .cycles = 4},
};

static const cpu_cycle_case undocumented_cycles[] = {
	{.name = "cycles: LAX abs,Y page cross = 5", .code = {0xBF, 0xFF, 0x02}, .len = 3, .y = 1,
	 .status = C64_FLAG_CONSTANT, .cycles = 5},
	{.name = "cycles: DCP abs,Y = 7", .code = {0xDB, 0x00, 0x03}, .len = 3, .status = C64_FLAG_CONSTANT, .cycles = 7},
	{.name = "cycles: NOP abs,X page cross = 5", .code = {0x1C, 0xFF, 0x02}, .len = 3, .x = 1,
	 .status = C64_FLAG_CONSTANT, .cycles = 5},
};
/* clang-format on */

static void test_loads(dd_test* t)
{
	run_cases(t, (cpu_case_list){loads, sizeof loads / sizeof loads[0]});
}

static void test_arithmetic(dd_test* t)
{
	run_cases(t, (cpu_case_list){arithmetic, sizeof arithmetic / sizeof arithmetic[0]});
}

static void test_decimal(dd_test* t)
{
	run_cases(t, (cpu_case_list){decimal, sizeof decimal / sizeof decimal[0]});
}

static void test_logic(dd_test* t)
{
	run_cases(t, (cpu_case_list){logic, sizeof logic / sizeof logic[0]});
}

static void test_inc_dec(dd_test* t)
{
	run_cases(t, (cpu_case_list){inc_dec, sizeof inc_dec / sizeof inc_dec[0]});
}

static void test_addressing(dd_test* t)
{
	run_cases(t, (cpu_case_list){addressing, sizeof addressing / sizeof addressing[0]});
}

static void test_compares(dd_test* t)
{
	run_cases(t, (cpu_case_list){compares, sizeof compares / sizeof compares[0]});
}

static void test_flow(dd_test* t)
{
	run_cases(t, (cpu_case_list){flow, sizeof flow / sizeof flow[0]});
}

static void test_cycles(dd_test* t)
{
	run_cycle_cases(t, (cpu_cycle_case_list){cycles, sizeof cycles / sizeof cycles[0]});
}

static void test_undocumented(dd_test* t)
{
	run_cases(t, (cpu_case_list){undocumented, sizeof undocumented / sizeof undocumented[0]});
	run_cycle_cases(t, (cpu_cycle_case_list){undocumented_cycles,
	                                         sizeof undocumented_cycles / sizeof undocumented_cycles[0]});
}

/* A jammed 6510 answers neither IRQ nor NMI: it stays on the JAM until a reset. */
static void test_jam_ignores_interrupts(dd_test* t)
{
	c64_machine* m = c64_test_cpu_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->RAM[0x0200] = 0x02; /* JAM */
	s->RAM[0xFFFA] = 0x00; /* both vectors at $0300 */
	s->RAM[0xFFFB] = 0x03;
	s->RAM[0xFFFE] = 0x00;
	s->RAM[0xFFFF] = 0x03;
	s->cpu.pc = 0x0200;
	s->cpu.sp = 0xFD;
	s->cpu.status = C64_FLAG_CONSTANT;
	c64_machine_exec(m, 10);
	s->ext_irq = true;
	s->irq_pending = true;
	s->nmi_pending = true;
	c64_machine_exec(m, 100);
	(void)dd_test_expect(t, s->cpu_halted && s->cpu.pc == 0x0200 && s->cpu.sp == 0xFD,
	                     "a jammed CPU takes neither IRQ nor NMI", __FILE__, __LINE__);
	c64_test_free(t, m);
}

/* An undocumented NOP #imm reads its operand, as the NMOS part does: one at $DC0C reads $DC0D and so clears the CIA's
   latched interrupts. */
static void test_nop_immediate_reads_operand(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->cia1.regs[0x0C] = 0x80; /* the serial data register holds the opcode, NOP #imm */
	s->cia1.icr_data = 0x01;
	s->cpu.status = C64_FLAG_CONSTANT | C64_FLAG_INTERRUPT;
	s->cpu.pc = 0xDC0C;
	c64_machine_exec(m, 1);
	(void)dd_test_expect(t, s->cpu.pc == 0xDC0E && (s->cia1.icr_data & 0x01) == 0,
	                     "NOP #imm reads its operand, with the read's side effects", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static const dd_test_case cases[] = {
	{"loads_and_transfers", test_loads},
	{"adc_sbc", test_arithmetic},
	{"decimal_mode", test_decimal},
	{"logic_shifts_rotates", test_logic},
	{"inc_dec", test_inc_dec},
	{"addressing_modes", test_addressing},
	{"compares_and_bit", test_compares},
	{"stack_subroutines_branches", test_flow},
	{"cycle_counts", test_cycles},
	{"undocumented_opcodes", test_undocumented},
	{"jam_ignores_interrupts", test_jam_ignores_interrupts},
	{"nop_immediate_reads_operand", test_nop_immediate_reads_operand},
};

const dd_test_suite c64_cpu_suite = {"cpu", cases, sizeof cases / sizeof cases[0]};
