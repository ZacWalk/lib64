/* lib64 by Zac Walker
 *
 * 6502 CPU core: instruction execution, addressing modes, arithmetic and flag handling, the stack, and IRQ/NMI
 * interrupt servicing. The execution loop is one static inline body, which the fast and the debug entry points call
 * with `debug` false and true; every debugger action in it is gated by that flag.
 */

#include "cpu.h"
#include "machine_state.h"
#include "opcodes.h"

#include <string.h>

enum
{
	BASE_STACK = 0x100,
	UNSTABLE_MAGIC = 0xEE,
};

/* The interrupt taken at an instruction boundary. */
typedef enum cpu_interrupt
{
	INTERRUPT_NONE,
	INTERRUPT_IRQ,
	INTERRUPT_NMI
} cpu_interrupt;

/* The stack page is BASE_STACK + sp, so pushes and pulls wrap within it. */
static void push16(c64_machine_state* s, uint16_t pushval)
{
	c64_state_ram_write(s, (uint16_t)(BASE_STACK + s->cpu.sp), (uint8_t)((pushval >> 8) & 0xFF));
	c64_state_ram_write(s, (uint16_t)(BASE_STACK + ((s->cpu.sp - 1) & 0xFF)), (uint8_t)(pushval & 0xFF));
	s->cpu.sp -= 2;
}

static void push8(c64_machine_state* s, uint8_t pushval)
{
	const uint8_t sp = s->cpu.sp--;
	c64_state_ram_write(s, (uint16_t)(BASE_STACK + sp), pushval);
}

static uint16_t pull16(c64_machine_state* s)
{
	const uint8_t lo = c64_state_ram_read(s, (uint16_t)(BASE_STACK + ((s->cpu.sp + 1) & 0xFF)));
	const uint8_t hi = c64_state_ram_read(s, (uint16_t)(BASE_STACK + ((s->cpu.sp + 2) & 0xFF)));
	s->cpu.sp += 2;
	return (uint16_t)(lo | (hi << 8));
}

static uint8_t pull8(c64_machine_state* s)
{
	++s->cpu.sp;
	return c64_state_ram_read(s, (uint16_t)(BASE_STACK + s->cpu.sp));
}

/* The little-endian word at the program counter, fetched as instruction bytes. The program counter does not move. */
static uint16_t fetch_word(c64_machine_state* s)
{
	const uint8_t lo = c64_state_ram_read_fetch(s, s->cpu.pc);
	const uint8_t hi = c64_state_ram_read_fetch(s, (uint16_t)(s->cpu.pc + 1));
	return (uint16_t)(lo | (hi << 8));
}

/* The little-endian word at address, as the KERNAL vectors are read. */
static uint16_t read_vector(c64_machine_state* s, uint16_t address)
{
	const uint8_t lo = c64_state_ram_read(s, address);
	const uint8_t hi = c64_state_ram_read(s, (uint16_t)(address + 1));
	return (uint16_t)(lo | (hi << 8));
}

/* Addressing modes: each works out the effective address of its operand and moves the program counter past it. */

/* Only debug execution notes the operand's address, so that a read watchpoint does not fire on the operand byte. */
static uint16_t imm(c64_machine_state* s, bool debug)
{
	if (debug)
	{
		s->dbg.imm_addr = s->cpu.pc;
	}
	return s->cpu.pc++;
}

static uint16_t zp(c64_machine_state* s)
{
	return c64_state_ram_read_fetch(s, s->cpu.pc++);
}

static uint16_t zpx(c64_machine_state* s)
{
	/* zero-page wraparound */
	return (uint16_t)((c64_state_ram_read_fetch(s, s->cpu.pc++) + s->cpu.x) & 0xFF);
}

static uint16_t zpy(c64_machine_state* s)
{
	/* zero-page wraparound */
	return (uint16_t)((c64_state_ram_read_fetch(s, s->cpu.pc++) + s->cpu.y) & 0xFF);
}

static uint16_t rel(c64_machine_state* s)
{
	/* the 8-bit operand, sign-extended */
	uint16_t reladdr = c64_state_ram_read_fetch(s, s->cpu.pc++);
	if ((reladdr & 0x80) != 0)
	{
		reladdr = (uint16_t)(reladdr | 0xFF00);
	}
	return reladdr;
}

static uint16_t abso(c64_machine_state* s)
{
	const uint16_t ea = fetch_word(s);
	s->cpu.pc += 2;
	return ea;
}

static uint16_t absx(c64_machine_state* s)
{
	const uint16_t base = fetch_word(s);
	const uint16_t ea = (uint16_t)(base + s->cpu.x);
	if ((ea & 0xFF00) != (base & 0xFF00))
	{
		s->penalty_addr = true; /* page crossed */
	}
	s->cpu.pc += 2;
	return ea;
}

static uint16_t absy(c64_machine_state* s)
{
	const uint16_t base = fetch_word(s);
	const uint16_t ea = (uint16_t)(base + s->cpu.y);
	if ((ea & 0xFF00) != (base & 0xFF00))
	{
		s->penalty_addr = true; /* page crossed */
	}
	s->cpu.pc += 2;
	return ea;
}

static uint16_t ind(c64_machine_state* s)
{
	const uint16_t eahelp = fetch_word(s);
	/* replicate 6502 page-boundary wraparound bug */
	const uint16_t eahelp2 = (uint16_t)((eahelp & 0xFF00) | ((eahelp + 1) & 0x00FF));
	const uint8_t lo = c64_state_ram_read(s, eahelp);
	const uint8_t hi = c64_state_ram_read(s, eahelp2);
	s->cpu.pc += 2;
	return (uint16_t)(lo | (hi << 8));
}

static uint16_t indx(c64_machine_state* s)
{
	/* zero-page wraparound for table pointer */
	const uint16_t eahelp = (uint16_t)((c64_state_ram_read_fetch(s, s->cpu.pc++) + s->cpu.x) & 0xFF);
	const uint8_t lo = c64_state_ram_read(s, eahelp & 0x00FF);
	const uint8_t hi = c64_state_ram_read(s, (eahelp + 1) & 0x00FF);
	return (uint16_t)(lo | (hi << 8));
}

static uint16_t indy(c64_machine_state* s)
{
	const uint16_t ea1 = c64_state_ram_read_fetch(s, s->cpu.pc++);
	const uint16_t ea2 = (uint16_t)((ea1 & 0xFF00) | ((ea1 + 1) & 0x00FF)); /* zero-page wraparound */
	const uint8_t lo = c64_state_ram_read(s, ea1);
	const uint8_t hi = c64_state_ram_read(s, ea2);
	const uint16_t base = (uint16_t)(lo | (hi << 8));
	const uint16_t ea = (uint16_t)(base + s->cpu.y);
	if ((ea & 0xFF00) != (base & 0xFF00))
	{
		s->penalty_addr = true; /* page crossed */
	}
	return ea;
}

static uint16_t get_ea(c64_machine_state* s, uint16_t ea)
{
	return c64_state_ram_read(s, ea);
}

/* A read that crosses a page spends a cycle fixing the address's high byte, so its operand is read a cycle later. */
static uint16_t paged(c64_machine_state* s, uint16_t ea)
{
	if (s->penalty_addr)
	{
		s->bus_delay += 1;
	}
	return ea;
}

static uint16_t get_a(const c64_machine_state* s)
{
	return s->cpu.a;
}

static void put_ea(c64_machine_state* s, uint16_t saveval, uint16_t ea)
{
	c64_state_ram_write(s, ea, (uint8_t)(saveval & 0x00FF));
}

static void put_a(c64_machine_state* s, uint16_t saveval)
{
	s->cpu.a = (uint8_t)(saveval & 0x00FF);
}

static uint16_t adc(c64_machine_state* s, uint16_t value)
{
	c64_cpu* c = &s->cpu;
	const uint16_t operand = (uint16_t)(value & 0x00FF);
	const uint16_t carry_in = (uint16_t)(c->status & C64_FLAG_CARRY);
	const uint16_t result = (uint16_t)(c->a + operand + carry_in);

	/* N, Z, V, C come from the binary sum on the NMOS 6502/6510. */
	c64_cpu_calc_carry(c, result);
	c64_cpu_calc_zero(c, result);
	c64_cpu_calc_overflow(c, result, c->a, operand);
	c64_cpu_calc_sign(c, result);

	if ((c->status & C64_FLAG_DECIMAL) != 0)
	{
		/* Proper BCD addition with carry propagation between nybbles. On the NMOS 6502 Z comes from the binary sum
		   above, but N and V are taken from the intermediate result after the low-nybble fixup and before the high
		   one. */
		const uint32_t a = c->a;
		const uint32_t b = operand;
		uint32_t al = (a & 0x0Fu) + (b & 0x0Fu) + carry_in;
		if (al > 0x09)
		{
			al = ((al + 0x06) & 0x0F) + 0x10;
		}
		uint32_t bcd = (a & 0xF0u) + (b & 0xF0u) + al;

		c64_cpu_calc_sign(c, (uint16_t)bcd);
		if ((~(a ^ b) & (a ^ bcd) & 0x80u) != 0)
		{
			c64_cpu_set_overflow(c);
		}
		else
		{
			c64_cpu_clear_overflow(c);
		}

		if (bcd >= 0xA0)
		{
			bcd += 0x60;
		}
		if (bcd > 0xFF)
		{
			c64_cpu_set_carry(c);
		}
		else
		{
			c64_cpu_clear_carry(c);
		}

		return (uint16_t)(bcd & 0xFF);
	}

	return result;
}

static uint16_t op_and(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(s->cpu.a & value);

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static uint16_t asl(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(value << 1);

	c64_cpu_calc_carry(&s->cpu, result);
	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

/* A taken branch costs one more cycle, or two when it crosses a page boundary. */
static void branch(c64_machine_state* s, uint16_t reladdr)
{
	const uint16_t old_pc = s->cpu.pc;
	s->cpu.pc += reladdr;
	if ((old_pc & 0xFF00) != (s->cpu.pc & 0xFF00))
	{
		s->clock_ticks += 2; /* the jump crossed a page boundary */
	}
	else
	{
		s->clock_ticks++;
	}
}

static void bcc(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_CARRY) == 0)
	{
		branch(s, reladdr);
	}
}

static void bcs(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_CARRY) != 0)
	{
		branch(s, reladdr);
	}
}

static void beq(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_ZERO) != 0)
	{
		branch(s, reladdr);
	}
}

static void op_bit(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(s->cpu.a & value);

	c64_cpu_calc_zero(&s->cpu, result);
	s->cpu.status = (uint8_t)((s->cpu.status & 0x3F) | (value & 0xC0));
}

static void bmi(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_SIGN) != 0)
	{
		branch(s, reladdr);
	}
}

static void bne(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_ZERO) == 0)
	{
		branch(s, reladdr);
	}
}

static void bpl(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_SIGN) == 0)
	{
		branch(s, reladdr);
	}
}

static void brk(c64_machine_state* s)
{
	s->cpu.pc++;
	push16(s, s->cpu.pc);                                /* push next instruction address onto stack */
	push8(s, (uint8_t)(s->cpu.status | C64_FLAG_BREAK)); /* push CPU status to stack */
	c64_cpu_set_interrupt(&s->cpu);                      /* set interrupt flag */
	s->cpu.pc = read_vector(s, 0xFFFE);
}

static void bvc(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_OVERFLOW) == 0)
	{
		branch(s, reladdr);
	}
}

static void bvs(c64_machine_state* s, uint16_t reladdr)
{
	if ((s->cpu.status & C64_FLAG_OVERFLOW) != 0)
	{
		branch(s, reladdr);
	}
}

static void clc(c64_machine_state* s)
{
	c64_cpu_clear_carry(&s->cpu);
}

static void cld(c64_machine_state* s)
{
	c64_cpu_clear_decimal(&s->cpu);
}

static void cli(c64_machine_state* s)
{
	c64_cpu_clear_interrupt(&s->cpu);
}

static void clv(c64_machine_state* s)
{
	c64_cpu_clear_overflow(&s->cpu);
}

/* CMP, CPX and CPY: the register less the operand, setting C, Z and N. */
static void compare_reg(c64_cpu* c, uint8_t reg, uint16_t value)
{
	const uint16_t result = (uint16_t)(reg - value);

	if (reg >= (uint8_t)(value & 0x00FF))
	{
		c64_cpu_set_carry(c);
	}
	else
	{
		c64_cpu_clear_carry(c);
	}

	if (reg == (uint8_t)(value & 0x00FF))
	{
		c64_cpu_set_zero(c);
	}
	else
	{
		c64_cpu_clear_zero(c);
	}

	c64_cpu_calc_sign(c, result);
}

static void cmp(c64_machine_state* s, uint16_t value)
{
	compare_reg(&s->cpu, s->cpu.a, value);
}

static void cpx(c64_machine_state* s, uint16_t value)
{
	compare_reg(&s->cpu, s->cpu.x, value);
}

static void cpy(c64_machine_state* s, uint16_t value)
{
	compare_reg(&s->cpu, s->cpu.y, value);
}

static uint16_t dec(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(value - 1);

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static void dex(c64_machine_state* s)
{
	s->cpu.x--;

	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void dey(c64_machine_state* s)
{
	s->cpu.y--;

	c64_cpu_calc_zero(&s->cpu, s->cpu.y);
	c64_cpu_calc_sign(&s->cpu, s->cpu.y);
}

static uint16_t eor(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(s->cpu.a ^ value);

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static uint16_t inc(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(value + 1);

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static void inx(c64_machine_state* s)
{
	s->cpu.x++;

	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void iny(c64_machine_state* s)
{
	s->cpu.y++;

	c64_cpu_calc_zero(&s->cpu, s->cpu.y);
	c64_cpu_calc_sign(&s->cpu, s->cpu.y);
}

static void jmp(c64_machine_state* s, uint16_t ea)
{
	s->cpu.pc = ea;
}

static void jsr(c64_machine_state* s, uint16_t ea)
{
	push16(s, (uint16_t)(s->cpu.pc - 1));
	s->cpu.pc = ea;
}

static void lda(c64_machine_state* s, uint16_t value)
{
	s->cpu.a = (uint8_t)(value & 0x00FF);

	c64_cpu_calc_zero(&s->cpu, s->cpu.a);
	c64_cpu_calc_sign(&s->cpu, s->cpu.a);
}

static void ldx(c64_machine_state* s, uint16_t value)
{
	s->cpu.x = (uint8_t)(value & 0x00FF);

	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void ldy(c64_machine_state* s, uint16_t value)
{
	s->cpu.y = (uint8_t)(value & 0x00FF);

	c64_cpu_calc_zero(&s->cpu, s->cpu.y);
	c64_cpu_calc_sign(&s->cpu, s->cpu.y);
}

static uint16_t lsr(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(value >> 1);

	if ((value & 1) != 0)
	{
		c64_cpu_set_carry(&s->cpu);
	}
	else
	{
		c64_cpu_clear_carry(&s->cpu);
	}

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static uint16_t ora(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)(s->cpu.a | value);

	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static void pha(c64_machine_state* s)
{
	push8(s, s->cpu.a);
}

static void php(c64_machine_state* s)
{
	push8(s, (uint8_t)(s->cpu.status | C64_FLAG_BREAK));
}

static void pla(c64_machine_state* s)
{
	s->cpu.a = pull8(s);

	c64_cpu_calc_zero(&s->cpu, s->cpu.a);
	c64_cpu_calc_sign(&s->cpu, s->cpu.a);
}

static void plp(c64_machine_state* s)
{
	s->cpu.status = (uint8_t)(pull8(s) | C64_FLAG_CONSTANT);
}

static uint16_t rol(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)((value << 1) | (s->cpu.status & C64_FLAG_CARRY));

	c64_cpu_calc_carry(&s->cpu, result);
	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static uint16_t ror(c64_machine_state* s, uint16_t value)
{
	const uint16_t result = (uint16_t)((value >> 1) | ((s->cpu.status & C64_FLAG_CARRY) << 7));

	if ((value & 1) != 0)
	{
		c64_cpu_set_carry(&s->cpu);
	}
	else
	{
		c64_cpu_clear_carry(&s->cpu);
	}
	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);

	return result;
}

static void rti(c64_machine_state* s)
{
	/* On RTI the BREAK flag must be cleared and the unused CONSTANT bit forced on. */
	s->cpu.status = (uint8_t)((pull8(s) & ~C64_FLAG_BREAK) | C64_FLAG_CONSTANT);
	s->cpu.pc = pull16(s);
}

static void rts(c64_machine_state* s)
{
	const uint16_t value = pull16(s);
	s->cpu.pc = (uint16_t)(value + 1);
}

static uint16_t sbc(c64_machine_state* s, uint16_t value)
{
	c64_cpu* c = &s->cpu;
	const uint16_t operand = (uint16_t)(value & 0x00FF);
	const uint16_t inv = (uint16_t)(operand ^ 0x00FF);
	const uint16_t carry_in = (uint16_t)(c->status & C64_FLAG_CARRY);
	const uint16_t result = (uint16_t)(c->a + inv + carry_in);

	/* N, Z, V, C are computed from the binary result on both NMOS 6502/6510. */
	c64_cpu_calc_carry(c, result);
	c64_cpu_calc_zero(c, result);
	c64_cpu_calc_overflow(c, result, c->a, inv);
	c64_cpu_calc_sign(c, result);

	if ((c->status & C64_FLAG_DECIMAL) != 0)
	{
		/* Standard NMOS BCD subtract with borrow. A negative high nybble is shifted as unsigned, which keeps
		   the bits a signed shift would. */
		int32_t al = (c->a & 0x0F) - (operand & 0x0F) - (carry_in != 0 ? 0 : 1);
		int32_t ah = (c->a >> 4) - (operand >> 4);
		if (al < 0)
		{
			al -= 0x06;
			ah--;
		}
		if (ah < 0)
		{
			ah -= 0x06;
		}
		return (uint16_t)((((uint32_t)ah << 4) | (uint32_t)(al & 0x0F)) & 0xFF);
	}

	return result;
}

static void sec(c64_machine_state* s)
{
	c64_cpu_set_carry(&s->cpu);
}

static void sed(c64_machine_state* s)
{
	c64_cpu_set_decimal(&s->cpu);
}

static void sei(c64_machine_state* s)
{
	c64_cpu_set_interrupt(&s->cpu);
}

static void tax(c64_machine_state* s)
{
	s->cpu.x = s->cpu.a;

	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void tay(c64_machine_state* s)
{
	s->cpu.y = s->cpu.a;

	c64_cpu_calc_zero(&s->cpu, s->cpu.y);
	c64_cpu_calc_sign(&s->cpu, s->cpu.y);
}

static void tsx(c64_machine_state* s)
{
	s->cpu.x = s->cpu.sp;

	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void txa(c64_machine_state* s)
{
	s->cpu.a = s->cpu.x;

	c64_cpu_calc_zero(&s->cpu, s->cpu.a);
	c64_cpu_calc_sign(&s->cpu, s->cpu.a);
}

static void txs(c64_machine_state* s)
{
	s->cpu.sp = s->cpu.x;
}

static void tya(c64_machine_state* s)
{
	s->cpu.a = s->cpu.y;

	c64_cpu_calc_zero(&s->cpu, s->cpu.a);
	c64_cpu_calc_sign(&s->cpu, s->cpu.a);
}

void c64_cpu_nmi(c64_machine_state* s)
{
	push16(s, s->cpu.pc);
	/* Hardware interrupts push status with BREAK cleared and CONSTANT set. */
	push8(s, (uint8_t)((s->cpu.status | C64_FLAG_CONSTANT) & ~C64_FLAG_BREAK));
	c64_cpu_set_interrupt(&s->cpu);
	s->cpu.pc = read_vector(s, 0xFFFA);
}

void c64_cpu_irq(c64_machine_state* s)
{
	push16(s, s->cpu.pc);
	/* A hardware IRQ pushes only PC and status with BREAK cleared and CONSTANT set. */
	push8(s, (uint8_t)((s->cpu.status | C64_FLAG_CONSTANT) & ~C64_FLAG_BREAK));
	c64_cpu_set_interrupt(&s->cpu);
	/* Vector through the real 6502 IRQ vector at $FFFE, which on the C64 points at the kernal entry ($FF48). That entry
	   saves A/X/Y on the stack before doing JMP ($0314) to the user handler at $EA31; the handler restores A/X/Y and
	   RTIs. Jumping straight to $0314 here would skip the register save, so the handler's closing PLA/PLA/PLA would
	   unbalance the stack and RTI to a garbage address. */
	s->cpu.pc = read_vector(s, 0xFFFE);
}

/* Read instructions using abs,X / abs,Y / (ind),Y that pay the page-cross penalty (one extra cycle when the effective
   address crosses a page). */
static bool penalty_op(uint8_t opcode)
{
	/* clang-format off */
	switch (opcode)
	{
	case 0x1D: case 0x19: case 0x11: /* ORA */
	case 0x3D: case 0x39: case 0x31: /* AND */
	case 0x5D: case 0x59: case 0x51: /* EOR */
	case 0x7D: case 0x79: case 0x71: /* ADC */
	case 0xBD: case 0xB9: case 0xB1: /* LDA */
	case 0xBE:                       /* LDX abs,Y */
	case 0xBC:                       /* LDY abs,X */
	case 0xDD: case 0xD9: case 0xD1: /* CMP */
	case 0xFD: case 0xF9: case 0xF1: /* SBC */
	case 0xBF: case 0xB3:            /* LAX abs,Y / (ind),Y */
	case 0xBB:                       /* LAS abs,Y */
	case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: /* NOP abs,X */
		return true;
	default:
		return false;
	}
	/* clang-format on */
}

/* clang-format off */
static const uint8_t ticktable[256] = {
	7, 6, 2, 8, 3, 3, 5, 5, 3, 2, 2, 2, 4, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7,
	6, 6, 2, 8, 3, 3, 5, 5, 4, 2, 2, 2, 4, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7,
	6, 6, 2, 8, 3, 3, 5, 5, 3, 2, 2, 2, 3, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7,
	6, 6, 2, 8, 3, 3, 5, 5, 4, 2, 2, 2, 5, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7,
	2, 6, 2, 6, 3, 3, 3, 3, 2, 2, 2, 2, 4, 4, 4, 4,
	2, 6, 2, 6, 4, 4, 4, 4, 2, 5, 2, 5, 5, 5, 5, 5,
	2, 6, 2, 6, 3, 3, 3, 3, 2, 2, 2, 2, 4, 4, 4, 4,
	2, 5, 2, 5, 4, 4, 4, 4, 2, 4, 2, 4, 4, 4, 4, 4,
	2, 6, 2, 8, 3, 3, 5, 5, 2, 2, 2, 2, 4, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7,
	2, 6, 2, 8, 3, 3, 5, 5, 2, 2, 2, 2, 4, 4, 6, 6,
	2, 5, 2, 8, 4, 4, 6, 6, 2, 4, 2, 7, 4, 4, 7, 7
};
/* clang-format on */

typedef uint16_t (*rmw_op)(c64_machine_state* s, uint16_t value);

/* A 6502 read-modify-write instruction writes the unmodified byte back before the modified one. C64 code depends on
   that dummy write reaching I/O, which is what makes INC $D019 / LSR $D019 / DEC $DC0D acknowledge an interrupt. */
static void rmw(c64_machine_state* s, uint16_t ea, rmw_op op)
{
	const uint16_t value = get_ea(s, ea);
	put_ea(s, value, ea);
	put_ea(s, op(s, value), ea);
}

/* The read-modify-write combinations: the shift, rotate or step on memory, with its dummy write, then the result
   combined with A. */
static uint8_t rmw_result(c64_machine_state* s, uint16_t ea, rmw_op op)
{
	const uint16_t value = get_ea(s, ea);
	put_ea(s, value, ea);
	const uint8_t result = (uint8_t)op(s, value);
	put_ea(s, result, ea);
	return result;
}

/* Undocumented opcodes. The stable ones are what the NMOS 6510 does every time, and crunchers, loaders and games
   use them. The unstable ones (ANE, LXA and the SHx stores) use the "magic" constant and address behaviour most C64s
   show. */

/* clang-format off */
static void slo(c64_machine_state* s, uint16_t ea) { put_a(s, ora(s, rmw_result(s, ea, asl))); }
static void rla(c64_machine_state* s, uint16_t ea) { put_a(s, op_and(s, rmw_result(s, ea, rol))); }
static void sre(c64_machine_state* s, uint16_t ea) { put_a(s, eor(s, rmw_result(s, ea, lsr))); }
static void rra(c64_machine_state* s, uint16_t ea) { put_a(s, adc(s, rmw_result(s, ea, ror))); }
static void dcp(c64_machine_state* s, uint16_t ea) { cmp(s, rmw_result(s, ea, dec)); }
static void isc(c64_machine_state* s, uint16_t ea) { put_a(s, sbc(s, rmw_result(s, ea, inc))); }
/* clang-format on */

static void lax(c64_machine_state* s, uint16_t value)
{
	lda(s, value);
	s->cpu.x = s->cpu.a;
}

static void sax(c64_machine_state* s, uint16_t ea)
{
	put_ea(s, (uint16_t)(s->cpu.a & s->cpu.x), ea);
}

static void anc(c64_machine_state* s, uint16_t value)
{
	put_a(s, op_and(s, value));
	if ((s->cpu.a & 0x80) != 0)
	{
		c64_cpu_set_carry(&s->cpu);
	}
	else
	{
		c64_cpu_clear_carry(&s->cpu);
	}
}

static void alr(c64_machine_state* s, uint16_t value)
{
	put_a(s, lsr(s, op_and(s, value)));
}

/* AND then ROR, with the flags taken from the adder the ROR shares: in binary mode C is bit 6 and V is bit 6 XOR bit 5;
   in decimal mode each nybble of the AND is corrected as ADC would correct it. */
static void arr(c64_machine_state* s, uint16_t value)
{
	c64_cpu* c = &s->cpu;
	const uint8_t anded = (uint8_t)(c->a & (uint8_t)value);
	uint8_t result = (uint8_t)((anded >> 1) | ((c->status & C64_FLAG_CARRY) << 7));

	if ((c->status & C64_FLAG_DECIMAL) != 0)
	{
		if ((c->status & C64_FLAG_CARRY) != 0)
		{
			c64_cpu_set_sign(c);
		}
		else
		{
			c64_cpu_clear_sign(c);
		}
		c64_cpu_calc_zero(c, result);
		if (((anded ^ result) & 0x40) != 0)
		{
			c64_cpu_set_overflow(c);
		}
		else
		{
			c64_cpu_clear_overflow(c);
		}
		if ((anded & 0x0F) + (anded & 0x01) > 0x05)
		{
			result = (uint8_t)((result & 0xF0) | ((result + 0x06) & 0x0F));
		}
		if ((anded & 0xF0) + (anded & 0x10) > 0x50)
		{
			result = (uint8_t)((result & 0x0F) | ((result + 0x60) & 0xF0));
			c64_cpu_set_carry(c);
		}
		else
		{
			c64_cpu_clear_carry(c);
		}
	}
	else
	{
		c64_cpu_calc_zero(c, result);
		c64_cpu_calc_sign(c, result);
		if ((result & 0x40) != 0)
		{
			c64_cpu_set_carry(c);
		}
		else
		{
			c64_cpu_clear_carry(c);
		}
		if ((((result >> 6) ^ (result >> 5)) & 0x01) != 0)
		{
			c64_cpu_set_overflow(c);
		}
		else
		{
			c64_cpu_clear_overflow(c);
		}
	}
	c->a = result;
}

/* X = (A AND X) - operand, setting N, Z and C as CMP would and leaving V and decimal mode alone. */
static void sbx(c64_machine_state* s, uint16_t value)
{
	const uint8_t ax = (uint8_t)(s->cpu.a & s->cpu.x);
	const uint8_t operand = (uint8_t)value;
	if (ax >= operand)
	{
		c64_cpu_set_carry(&s->cpu);
	}
	else
	{
		c64_cpu_clear_carry(&s->cpu);
	}
	s->cpu.x = (uint8_t)(ax - operand);
	c64_cpu_calc_zero(&s->cpu, s->cpu.x);
	c64_cpu_calc_sign(&s->cpu, s->cpu.x);
}

static void las(c64_machine_state* s, uint16_t value)
{
	const uint8_t result = (uint8_t)((uint8_t)value & s->cpu.sp);
	s->cpu.a = s->cpu.x = s->cpu.sp = result;
	c64_cpu_calc_zero(&s->cpu, result);
	c64_cpu_calc_sign(&s->cpu, result);
}

static void ane(c64_machine_state* s, uint16_t value)
{
	lda(s, (uint16_t)((s->cpu.a | UNSTABLE_MAGIC) & s->cpu.x & (uint8_t)value));
}

static void lxa(c64_machine_state* s, uint16_t value)
{
	lax(s, (uint16_t)((s->cpu.a | UNSTABLE_MAGIC) & (uint8_t)value));
}

/* SHA, SHX, SHY and TAS store a register ANDed with the high byte of the base address plus one; when the index
   crosses a page, that value also becomes the high byte of the address written. */
static void sh_store(c64_machine_state* s, uint16_t base, uint8_t index, uint8_t reg)
{
	const uint8_t value = (uint8_t)(reg & ((base >> 8) + 1));
	uint16_t ea = (uint16_t)(base + index);
	if (((ea ^ base) & 0xFF00) != 0)
	{
		ea = (uint16_t)((ea & 0x00FF) | (value << 8));
	}
	put_ea(s, value, ea);
}

static uint16_t abs_base(c64_machine_state* s)
{
	const uint16_t base = fetch_word(s);
	s->cpu.pc += 2;
	return base;
}

static uint16_t indy_base(c64_machine_state* s)
{
	const uint8_t zp_addr = c64_state_ram_read_fetch(s, s->cpu.pc++);
	const uint8_t lo = c64_state_ram_read(s, zp_addr);
	const uint8_t hi = c64_state_ram_read(s, (uint8_t)(zp_addr + 1));
	return (uint16_t)(lo | (hi << 8));
}

/* Service a pending interrupt at an instruction boundary, mirroring the 6510's behaviour: NMI is edge-triggered and
   always taken; IRQ is level-triggered and taken only while the interrupt-disable flag is clear. Either takes 7
   cycles. */
static cpu_interrupt service_interrupts(c64_machine_state* s)
{
	if (s->nmi_pending)
	{
		s->nmi_pending = false;
		c64_cpu_nmi(s);
		s->clock_ticks += 7;
		return INTERRUPT_NMI;
	}

	if (s->irq_pending && (s->cpu.status & C64_FLAG_INTERRUPT) == 0)
	{
		s->ext_irq = false; /* a host-raised IRQ is a pulse, not a held line */
		c64_state_update_irq_line(s);
		c64_cpu_irq(s);
		s->clock_ticks += 7;
		return INTERRUPT_IRQ;
	}

	return INTERRUPT_NONE;
}

/* Checks whether a breakpoint at pc triggers; returns its id (0 if none/ignored). */
static uint32_t check_breakpoint(c64_machine_state* s, uint16_t pc)
{
	c64_debugger* d = &s->dbg;
	uint32_t i;

	if (!d->has_breakpoints)
	{
		return 0;
	}
	if ((d->bp_bits[pc >> 3] & (1u << (pc & 7))) == 0)
	{
		return 0;
	}

	for (i = 0; i < d->breakpoint_count; ++i)
	{
		c64_breakpoint* bp = &d->breakpoints[i];
		if (!bp->enabled || bp->address != pc)
		{
			continue;
		}
		++bp->hits;
		if (bp->ignore_count > 0)
		{
			--bp->ignore_count;
			return 0;
		}
		const uint32_t id = bp->id;
		if (bp->temporary)
		{
			/* Removing a breakpoint keeps the others in the order they were added. */
			for (uint32_t j = i + 1; j < d->breakpoint_count; ++j)
			{
				d->breakpoints[j - 1] = d->breakpoints[j];
			}
			--d->breakpoint_count;
			c64_debug_rebuild_masks(d);
		}
		return id;
	}
	return 0;
}

static bool raster_crossed(int32_t prev, int32_t cur, int32_t target)
{
	if (cur == target)
	{
		return true;
	}
	if (cur > prev)
	{
		return target > prev && target < cur;
	}
	if (cur < prev)
	{
		return target > prev || target < cur;
	}
	return false;
}

/* Records a span that took dur cycles; one longer than a PAL frame is over budget. */
static void span_record(c64_span_profile* sp, uint64_t dur)
{
	if (sp->count == 0 || dur < sp->min_cycles)
	{
		sp->min_cycles = dur;
	}
	if (dur > sp->max_cycles)
	{
		sp->max_cycles = dur;
	}
	sp->total_cycles += dur;
	++sp->count;
	if (dur > (uint64_t)C64_PAL_CYCLES_PER_FRAME)
	{
		++sp->over_budget;
	}
}

/* The 8-byte counter for a PC in a profile table, which lies in the block at the table's offset. */
static dd_slice_u8 profile_counter(c64_machine* m, dd_ref table, uint16_t pc)
{
	dd_ref at;
	at.off = table.off + (uint32_t)pc * 8u;
	at.len = 8;
	return c64_block_slice(m, at);
}

static uint64_t counter_get(dd_slice_u8 counter)
{
	uint64_t value;
	memcpy(&value, counter.p, sizeof value);
	return value;
}

static void counter_set(dd_slice_u8 counter, uint64_t value)
{
	memcpy(counter.p, &value, sizeof value);
}

/* Adds cycles to a PC's cycle count, and one to its hit count. */
static void profile_pc(c64_machine* m, const c64_profile_state* profile, uint16_t pc, uint64_t cycles)
{
	const dd_slice_u8 cycle_count = profile_counter(m, profile->pc_cycles, pc);
	const dd_slice_u8 hit_count = profile_counter(m, profile->pc_hits, pc);
	counter_set(cycle_count, counter_get(cycle_count) + cycles);
	counter_set(hit_count, counter_get(hit_count) + 1);
}

static c64_debug_event stop_event(c64_stop_reason reason, uint32_t id, uint16_t pc, uint16_t raster, int64_t cycles)
{
	const c64_debug_event event = {.reason = reason, .id = id, .pc = pc, .raster = raster, .cycles = cycles};
	return event;
}

/* The execution loop: instructions run until the cycle budget is spent or, in debug execution, a trap, a step target
   or a raster target stops it. Interrupts, the KERNAL traps and the debug hooks are handled at each instruction
   boundary. */
static inline c64_debug_event cpu_exec_body(c64_machine_state* s, const c64_cpu_run_options* opts, const bool debug)
{
	const c64_machine* machine = c64_machine_of_const(s);
	const uint16_t kernal_load = machine->kernal_load;
	const uint16_t editor_wait = machine->editor_wait;
	uint16_t ea = 0;
	/* Debug execution with no cycle budget runs until a trap or a stop; the fast path always has its budget. */
	const int64_t clock_limit = debug && opts->max_cycles <= 0 ? INT64_MAX : s->clock_ticks + opts->max_cycles;
	const int64_t instr_limit = debug && opts->max_instructions > 0 ? opts->max_instructions : INT64_MAX;
	int64_t instructions_run = 0;
	int32_t depth = opts->initial_depth;
	bool saw_call = !opts->wait_for_call;
	bool left_target_raster = opts->target_raster < 0 || s->vic.raster_line != opts->target_raster;

	for (;;)
	{
		if (s->clock_ticks >= clock_limit)
		{
			if (debug && (opts->stop_depth >= 0 || opts->target_raster >= 0))
			{
				return stop_event(C64_STOP_CYCLE_LIMIT, 0, s->cpu.pc, (uint16_t)s->vic.raster_line, s->clock_ticks);
			}
			break;
		}
		if (instructions_run >= instr_limit)
		{
			break;
		}

		const int64_t cycles_before = s->clock_ticks;
		const int32_t raster_before = s->vic.raster_line;

		/* A jammed 6510 answers neither IRQ nor NMI; only a reset frees it. */
		const cpu_interrupt intr = !s->cpu_halted && (s->nmi_pending || s->irq_pending) ? service_interrupts(s)
		                                                                                : INTERRUPT_NONE;
		if (intr != INTERRUPT_NONE)
		{
			if (debug)
			{
				++depth;
				if (s->dbg.profiling)
				{
					if (intr == INTERRUPT_IRQ)
					{
						if (s->dbg.irq_depth == 0)
						{
							s->dbg.irq_start_cycles = cycles_before;
						}
						++s->dbg.irq_depth;
						++s->dbg.profile.irq_count;
					}
					else
					{
						++s->dbg.profile.nmi_count;
					}
				}
			}
			c64_state_step_hardware(s, (int32_t)(s->clock_ticks - cycles_before));
			if (debug && s->dbg.profiling)
			{
				s->dbg.profile.total_cycles += (uint64_t)(s->clock_ticks - cycles_before);
			}
			continue;
		}

		/* A program that revectors $0330 to its own loader does not reach the default ROM routine. */
		if (!s->cpu_halted && s->cpu.pc == kernal_load && c64_medium_held(s, C64_MEDIUM_DISK) && !s->raw_ram &&
		    s->read_map[kernal_load >> 8] == 2 && c64_state_kernal_load(s))
		{
			continue;
		}

		if (!s->cpu_halted && s->cpu.pc == editor_wait && c64_state_autostart_pending(s) && !s->raw_ram &&
		    s->read_map[s->cpu.pc >> 8] == 2)
		{
			c64_state_editor_waiting(s);
		}

		const uint16_t instr_pc = s->cpu.pc;

		if (debug)
		{
			const bool check_traps_now = opts->stop_on_traps && !(opts->skip_first_bp && instructions_run == 0);
			if (check_traps_now)
			{
				const uint32_t bp_id = check_breakpoint(s, instr_pc);
				if (bp_id != 0)
				{
					return stop_event(C64_STOP_BREAKPOINT, bp_id, instr_pc, (uint16_t)s->vic.raster_line,
					                  s->clock_ticks);
				}
				if (s->dbg.break_on_brk && c64_state_ram_read_fetch(s, instr_pc) == 0x00)
				{
					return stop_event(C64_STOP_BRK, 0, instr_pc, (uint16_t)s->vic.raster_line, s->clock_ticks);
				}
			}

			s->dbg.current_pc = instr_pc;
			s->dbg.imm_addr = -1;
			s->dbg.wp_triggered = false;
			if (s->dbg.trace_enabled)
			{
				c64_debug_record_trace(c64_machine_of(s), instr_pc);
			}
			if (s->dbg.profiling && s->dbg.profile.span.active)
			{
				c64_span_profile* sp = &s->dbg.profile.span;
				if (sp->start_pc == sp->end_pc)
				{
					if (instr_pc == sp->start_pc)
					{
						if (s->dbg.span_running)
						{
							span_record(sp, (uint64_t)(cycles_before - s->dbg.span_start_cycles));
						}
						s->dbg.span_running = true;
						s->dbg.span_start_cycles = cycles_before;
					}
				}
				else if (!s->dbg.span_running && instr_pc == sp->start_pc)
				{
					s->dbg.span_running = true;
					s->dbg.span_start_cycles = cycles_before;
				}
				else if (s->dbg.span_running && instr_pc == sp->end_pc)
				{
					span_record(sp, (uint64_t)(cycles_before - s->dbg.span_start_cycles));
					s->dbg.span_running = false;
				}
			}
		}

		const uint8_t opcode = c64_state_ram_read_fetch(s, s->cpu.pc++);
		s->cpu.status |= C64_FLAG_CONSTANT;
		s->penalty_addr = false;
		/* An instruction reads or writes its operand in its last cycle. */
		s->bus_delay = ticktable[opcode] - 1;
		bool jammed = false;

		switch (opcode)
		{
		case 0x0: brk(s); break;
		case 0x1:
			ea = indx(s);
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x5:
			ea = zp(s);
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x6:
			ea = zp(s);
			rmw(s, ea, asl);
			break;
		case 0x8: php(s); break;
		case 0x9:
			ea = imm(s, debug);
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0xA: put_a(s, asl(s, get_a(s))); break;
		case 0xD:
			ea = abso(s);
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0xE:
			ea = abso(s);
			rmw(s, ea, asl);
			break;
		case 0x10: bpl(s, rel(s)); break;
		case 0x11:
			ea = paged(s, indy(s));
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x15:
			ea = zpx(s);
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x16:
			ea = zpx(s);
			rmw(s, ea, asl);
			break;
		case 0x18: clc(s); break;
		case 0x19:
			ea = paged(s, absy(s));
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x1D:
			ea = paged(s, absx(s));
			put_a(s, ora(s, get_ea(s, ea)));
			break;
		case 0x1E:
			ea = absx(s);
			rmw(s, ea, asl);
			break;
		case 0x20:
			ea = abso(s);
			jsr(s, ea);
			break;
		case 0x21:
			ea = indx(s);
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x24:
			ea = zp(s);
			op_bit(s, get_ea(s, ea));
			break;
		case 0x25:
			ea = zp(s);
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x26:
			ea = zp(s);
			rmw(s, ea, rol);
			break;
		case 0x28: plp(s); break;
		case 0x29:
			ea = imm(s, debug);
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x2A: put_a(s, rol(s, get_a(s))); break;
		case 0x2C:
			ea = abso(s);
			op_bit(s, get_ea(s, ea));
			break;
		case 0x2D:
			ea = abso(s);
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x2E:
			ea = abso(s);
			rmw(s, ea, rol);
			break;
		case 0x30: bmi(s, rel(s)); break;
		case 0x31:
			ea = paged(s, indy(s));
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x35:
			ea = zpx(s);
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x36:
			ea = zpx(s);
			rmw(s, ea, rol);
			break;
		case 0x38: sec(s); break;
		case 0x39:
			ea = paged(s, absy(s));
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x3D:
			ea = paged(s, absx(s));
			put_a(s, op_and(s, get_ea(s, ea)));
			break;
		case 0x3E:
			ea = absx(s);
			rmw(s, ea, rol);
			break;
		case 0x40: rti(s); break;
		case 0x41:
			ea = indx(s);
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x45:
			ea = zp(s);
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x46:
			ea = zp(s);
			rmw(s, ea, lsr);
			break;
		case 0x48: pha(s); break;
		case 0x49:
			ea = imm(s, debug);
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x4A: put_a(s, lsr(s, get_a(s))); break;
		case 0x4C:
			ea = abso(s);
			jmp(s, ea);
			break;
		case 0x4D:
			ea = abso(s);
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x4E:
			ea = abso(s);
			rmw(s, ea, lsr);
			break;
		case 0x50: bvc(s, rel(s)); break;
		case 0x51:
			ea = paged(s, indy(s));
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x55:
			ea = zpx(s);
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x56:
			ea = zpx(s);
			rmw(s, ea, lsr);
			break;
		case 0x58: cli(s); break;
		case 0x59:
			ea = paged(s, absy(s));
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x5D:
			ea = paged(s, absx(s));
			put_a(s, eor(s, get_ea(s, ea)));
			break;
		case 0x5E:
			ea = absx(s);
			rmw(s, ea, lsr);
			break;
		case 0x60: rts(s); break;
		case 0x61:
			ea = indx(s);
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x65:
			ea = zp(s);
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x66:
			ea = zp(s);
			rmw(s, ea, ror);
			break;
		case 0x68: pla(s); break;
		case 0x69:
			ea = imm(s, debug);
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x6A: put_a(s, ror(s, get_a(s))); break;
		case 0x6C:
			ea = ind(s);
			jmp(s, ea);
			break;
		case 0x6D:
			ea = abso(s);
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x6E:
			ea = abso(s);
			rmw(s, ea, ror);
			break;
		case 0x70: bvs(s, rel(s)); break;
		case 0x71:
			ea = paged(s, indy(s));
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x75:
			ea = zpx(s);
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x76:
			ea = zpx(s);
			rmw(s, ea, ror);
			break;
		case 0x78: sei(s); break;
		case 0x79:
			ea = paged(s, absy(s));
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x7D:
			ea = paged(s, absx(s));
			put_a(s, adc(s, get_ea(s, ea)));
			break;
		case 0x7E:
			ea = absx(s);
			rmw(s, ea, ror);
			break;
		case 0x81:
			ea = indx(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x84:
			ea = zp(s);
			put_ea(s, s->cpu.y, ea); /* sty */
			break;
		case 0x85:
			ea = zp(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x86:
			ea = zp(s);
			put_ea(s, s->cpu.x, ea); /* stx */
			break;
		case 0x88: dey(s); break;
		case 0x8A: txa(s); break;
		case 0x8C:
			ea = abso(s);
			put_ea(s, s->cpu.y, ea); /* sty */
			break;
		case 0x8D:
			ea = abso(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x8E:
			ea = abso(s);
			put_ea(s, s->cpu.x, ea); /* stx */
			break;
		case 0x90: bcc(s, rel(s)); break;
		case 0x91:
			ea = indy(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x94:
			ea = zpx(s);
			put_ea(s, s->cpu.y, ea); /* sty */
			break;
		case 0x95:
			ea = zpx(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x96:
			ea = zpy(s);
			put_ea(s, s->cpu.x, ea); /* stx */
			break;
		case 0x98: tya(s); break;
		case 0x99:
			ea = absy(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0x9A: txs(s); break;
		case 0x9D:
			ea = absx(s);
			put_ea(s, s->cpu.a, ea); /* sta */
			break;
		case 0xA0:
			ea = imm(s, debug);
			ldy(s, get_ea(s, ea));
			break;
		case 0xA1:
			ea = indx(s);
			lda(s, get_ea(s, ea));
			break;
		case 0xA2:
			ea = imm(s, debug);
			ldx(s, get_ea(s, ea));
			break;
		case 0xA4:
			ea = zp(s);
			ldy(s, get_ea(s, ea));
			break;
		case 0xA5:
			ea = zp(s);
			lda(s, get_ea(s, ea));
			break;
		case 0xA6:
			ea = zp(s);
			ldx(s, get_ea(s, ea));
			break;
		case 0xA8: tay(s); break;
		case 0xA9:
			ea = imm(s, debug);
			lda(s, get_ea(s, ea));
			break;
		case 0xAA: tax(s); break;
		case 0xAC:
			ea = abso(s);
			ldy(s, get_ea(s, ea));
			break;
		case 0xAD:
			ea = abso(s);
			lda(s, get_ea(s, ea));
			break;
		case 0xAE:
			ea = abso(s);
			ldx(s, get_ea(s, ea));
			break;
		case 0xB0: bcs(s, rel(s)); break;
		case 0xB1:
			ea = paged(s, indy(s));
			lda(s, get_ea(s, ea));
			break;
		case 0xB4:
			ea = zpx(s);
			ldy(s, get_ea(s, ea));
			break;
		case 0xB5:
			ea = zpx(s);
			lda(s, get_ea(s, ea));
			break;
		case 0xB6:
			ea = zpy(s);
			ldx(s, get_ea(s, ea));
			break;
		case 0xB8: clv(s); break;
		case 0xB9:
			ea = paged(s, absy(s));
			lda(s, get_ea(s, ea));
			break;
		case 0xBA: tsx(s); break;
		case 0xBC:
			ea = paged(s, absx(s));
			ldy(s, get_ea(s, ea));
			break;
		case 0xBD:
			ea = paged(s, absx(s));
			lda(s, get_ea(s, ea));
			break;
		case 0xBE:
			ea = paged(s, absy(s));
			ldx(s, get_ea(s, ea));
			break;
		case 0xC0:
			ea = imm(s, debug);
			cpy(s, get_ea(s, ea));
			break;
		case 0xC1:
			ea = indx(s);
			cmp(s, get_ea(s, ea));
			break;
		case 0xC4:
			ea = zp(s);
			cpy(s, get_ea(s, ea));
			break;
		case 0xC5:
			ea = zp(s);
			cmp(s, get_ea(s, ea));
			break;
		case 0xC6:
			ea = zp(s);
			rmw(s, ea, dec);
			break;
		case 0xC8: iny(s); break;
		case 0xC9:
			ea = imm(s, debug);
			cmp(s, get_ea(s, ea));
			break;
		case 0xCA: dex(s); break;
		case 0xCC:
			ea = abso(s);
			cpy(s, get_ea(s, ea));
			break;
		case 0xCD:
			ea = abso(s);
			cmp(s, get_ea(s, ea));
			break;
		case 0xCE:
			ea = abso(s);
			rmw(s, ea, dec);
			break;
		case 0xD0: bne(s, rel(s)); break;
		case 0xD1:
			ea = paged(s, indy(s));
			cmp(s, get_ea(s, ea));
			break;
		case 0xD5:
			ea = zpx(s);
			cmp(s, get_ea(s, ea));
			break;
		case 0xD6:
			ea = zpx(s);
			rmw(s, ea, dec);
			break;
		case 0xD8: cld(s); break;
		case 0xD9:
			ea = paged(s, absy(s));
			cmp(s, get_ea(s, ea));
			break;
		case 0xDD:
			ea = paged(s, absx(s));
			cmp(s, get_ea(s, ea));
			break;
		case 0xDE:
			ea = absx(s);
			rmw(s, ea, dec);
			break;
		case 0xE0:
			ea = imm(s, debug);
			cpx(s, get_ea(s, ea));
			break;
		case 0xE1:
			ea = indx(s);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xE4:
			ea = zp(s);
			cpx(s, get_ea(s, ea));
			break;
		case 0xE5:
			ea = zp(s);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xE6:
			ea = zp(s);
			rmw(s, ea, inc);
			break;
		case 0xE8: inx(s); break;
		case 0xE9:
			ea = imm(s, debug);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xEB:
			ea = imm(s, debug);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xEC:
			ea = abso(s);
			cpx(s, get_ea(s, ea));
			break;
		case 0xED:
			ea = abso(s);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xEE:
			ea = abso(s);
			rmw(s, ea, inc);
			break;
		case 0xF0: beq(s, rel(s)); break;
		case 0xF1:
			ea = paged(s, indy(s));
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xF5:
			ea = zpx(s);
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xF6:
			ea = zpx(s);
			rmw(s, ea, inc);
			break;
		case 0xF8: sed(s); break;
		case 0xF9:
			ea = paged(s, absy(s));
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xFD:
			ea = paged(s, absx(s));
			put_a(s, sbc(s, get_ea(s, ea)));
			break;
		case 0xFE:
			ea = absx(s);
			rmw(s, ea, inc);
			break;

		/* Undocumented opcodes. */
		case 0x03: slo(s, indx(s)); break;
		case 0x07: slo(s, zp(s)); break;
		case 0x0F: slo(s, abso(s)); break;
		case 0x13: slo(s, indy(s)); break;
		case 0x17: slo(s, zpx(s)); break;
		case 0x1B: slo(s, absy(s)); break;
		case 0x1F: slo(s, absx(s)); break;

		case 0x23: rla(s, indx(s)); break;
		case 0x27: rla(s, zp(s)); break;
		case 0x2F: rla(s, abso(s)); break;
		case 0x33: rla(s, indy(s)); break;
		case 0x37: rla(s, zpx(s)); break;
		case 0x3B: rla(s, absy(s)); break;
		case 0x3F: rla(s, absx(s)); break;

		case 0x43: sre(s, indx(s)); break;
		case 0x47: sre(s, zp(s)); break;
		case 0x4F: sre(s, abso(s)); break;
		case 0x53: sre(s, indy(s)); break;
		case 0x57: sre(s, zpx(s)); break;
		case 0x5B: sre(s, absy(s)); break;
		case 0x5F: sre(s, absx(s)); break;

		case 0x63: rra(s, indx(s)); break;
		case 0x67: rra(s, zp(s)); break;
		case 0x6F: rra(s, abso(s)); break;
		case 0x73: rra(s, indy(s)); break;
		case 0x77: rra(s, zpx(s)); break;
		case 0x7B: rra(s, absy(s)); break;
		case 0x7F: rra(s, absx(s)); break;

		case 0x83: sax(s, indx(s)); break;
		case 0x87: sax(s, zp(s)); break;
		case 0x8F: sax(s, abso(s)); break;
		case 0x97: sax(s, zpy(s)); break;

		case 0xA3: lax(s, get_ea(s, indx(s))); break;
		case 0xA7: lax(s, get_ea(s, zp(s))); break;
		case 0xAF: lax(s, get_ea(s, abso(s))); break;
		case 0xB3: lax(s, get_ea(s, paged(s, indy(s)))); break;
		case 0xB7: lax(s, get_ea(s, zpy(s))); break;
		case 0xBF: lax(s, get_ea(s, paged(s, absy(s)))); break;

		case 0xC3: dcp(s, indx(s)); break;
		case 0xC7: dcp(s, zp(s)); break;
		case 0xCF: dcp(s, abso(s)); break;
		case 0xD3: dcp(s, indy(s)); break;
		case 0xD7: dcp(s, zpx(s)); break;
		case 0xDB: dcp(s, absy(s)); break;
		case 0xDF: dcp(s, absx(s)); break;

		case 0xE3: isc(s, indx(s)); break;
		case 0xE7: isc(s, zp(s)); break;
		case 0xEF: isc(s, abso(s)); break;
		case 0xF3: isc(s, indy(s)); break;
		case 0xF7: isc(s, zpx(s)); break;
		case 0xFB: isc(s, absy(s)); break;
		case 0xFF: isc(s, absx(s)); break;

		case 0x0B:
		case 0x2B: anc(s, get_ea(s, imm(s, debug))); break;
		case 0x4B: alr(s, get_ea(s, imm(s, debug))); break;
		case 0x6B: arr(s, get_ea(s, imm(s, debug))); break;
		case 0x8B: ane(s, get_ea(s, imm(s, debug))); break;
		case 0xAB: lxa(s, get_ea(s, imm(s, debug))); break;
		case 0xCB: sbx(s, get_ea(s, imm(s, debug))); break;
		case 0xBB: las(s, get_ea(s, paged(s, absy(s)))); break;

		case 0x93: sh_store(s, indy_base(s), s->cpu.y, (uint8_t)(s->cpu.a & s->cpu.x)); break; /* SHA (ind),Y */
		case 0x9F: sh_store(s, abs_base(s), s->cpu.y, (uint8_t)(s->cpu.a & s->cpu.x)); break;  /* SHA abs,Y */
		case 0x9E: sh_store(s, abs_base(s), s->cpu.y, s->cpu.x); break;                        /* SHX abs,Y */
		case 0x9C: sh_store(s, abs_base(s), s->cpu.x, s->cpu.y); break;                        /* SHY abs,X */
		case 0x9B:                                                                             /* TAS abs,Y */
			s->cpu.sp = (uint8_t)(s->cpu.a & s->cpu.x);
			sh_store(s, abs_base(s), s->cpu.y, s->cpu.sp);
			break;

			/* clang-format off */
		/* NOPs that still read their operand, and so can touch I/O. */
		case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA: break;
		case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2: get_ea(s, imm(s, debug)); break;
		case 0x04: case 0x44: case 0x64: get_ea(s, zp(s)); break;
		case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4: get_ea(s, zpx(s)); break;
		case 0x0C: get_ea(s, abso(s)); break;
		case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: get_ea(s, paged(s, absx(s))); break;
		/* clang-format on */
		default:
		{
			/* What is left is JAM: the CPU stops. Leave the PC on the opcode so it spins there, as the opcode table's
			   zero length says. */
			const int32_t len = c64_opcodes[opcode].length;
			if (len == 0)
			{
				s->cpu_halted = true;
				jammed = true;
			}
			s->cpu.pc = (uint16_t)(s->cpu.pc + (len == 0 ? -1 : len - 1));
			break;
		}
		}

		s->bus_delay = 0;
		s->clock_ticks += ticktable[opcode];
		/* 6502 read instructions with abs,X / abs,Y / (ind),Y addressing take one extra cycle when the effective
		   address crosses a page boundary. */
		if (s->penalty_addr && penalty_op(opcode))
		{
			s->clock_ticks += 1;
		}
		s->instruction_count++;
		c64_state_step_hardware(s, (int32_t)(s->clock_ticks - cycles_before));

		if (debug)
		{
			++instructions_run;
			s->dbg.imm_addr = -1;

			if (s->dbg.profiling)
			{
				const uint64_t delta = (uint64_t)(s->clock_ticks - cycles_before);
				s->dbg.profile.total_cycles += delta;
				++s->dbg.profile.total_instructions;
				if (s->dbg.profile.pc_cycles.len != 0)
				{
					profile_pc(c64_machine_of(s), &s->dbg.profile, instr_pc, delta);
				}
				if (opcode == 0x40 && s->dbg.irq_depth > 0) /* RTI */
				{
					if (--s->dbg.irq_depth == 0)
					{
						const uint64_t dur = (uint64_t)(s->clock_ticks - s->dbg.irq_start_cycles);
						s->dbg.profile.irq_cycles += dur;
						if (dur > s->dbg.profile.max_irq_cycles)
						{
							s->dbg.profile.max_irq_cycles = dur;
						}
					}
				}
			}

			if (opcode == 0x20)
			{
				++depth;
				saw_call = true;
			}
			else if (opcode == 0x00)
			{
				++depth;
			}
			else if (opcode == 0x60 || opcode == 0x40)
			{
				--depth;
			}

			if (opts->stop_on_traps)
			{
				if (jammed && s->dbg.break_on_jam)
				{
					return stop_event(C64_STOP_JAM, 0, instr_pc, (uint16_t)s->vic.raster_line, s->clock_ticks);
				}
				if (s->dbg.wp_triggered)
				{
					s->dbg.wp_triggered = false;
					return s->dbg.pending_event;
				}
			}

			if (opts->stop_depth >= 0 && saw_call && depth <= opts->stop_depth)
			{
				return stop_event(C64_STOP_STEP_DONE, 0, s->cpu.pc, (uint16_t)s->vic.raster_line, s->clock_ticks);
			}

			if (opts->target_raster >= 0)
			{
				const int32_t cur_raster = s->vic.raster_line;
				if (!left_target_raster && cur_raster != opts->target_raster)
				{
					left_target_raster = true;
				}
				if (left_target_raster && raster_crossed(raster_before, cur_raster, opts->target_raster))
				{
					return stop_event(C64_STOP_RASTER, 0, s->cpu.pc, (uint16_t)cur_raster, s->clock_ticks);
				}
			}
		}
	}

	return stop_event(C64_STOP_NONE, 0, 0, 0, 0);
}

void c64_cpu_exec(c64_machine_state* s, int32_t tick_count)
{
	const c64_cpu_run_options opts = {.max_cycles = tick_count,
	                                  .max_instructions = 0,
	                                  .stop_on_traps = false,
	                                  .skip_first_bp = false,
	                                  .initial_depth = 0,
	                                  .stop_depth = -1,
	                                  .wait_for_call = false,
	                                  .target_raster = -1};
	(void)cpu_exec_body(s, &opts, false);
}

c64_debug_event c64_cpu_exec_debug(c64_machine* m, const c64_cpu_run_options* opts)
{
	return cpu_exec_body(c64_state_of(m), opts, true);
}
