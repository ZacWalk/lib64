/* lib64 by Zac Walker
 *
 * The CIAs: timer A's count, underflow and reload, one-shot and continuous modes, force-load, interrupt masking, timer
 * B's cascade, the CNT pin, and the time-of-day clock with its latch and alarm. Each case drives CIA1 directly.
 */

#include "c64_test.h"

/* Timer A of CIA1 from a known latch, its control register cra written last, with the CIA as reset leaves it. */
static void arm_timer_a(c64_machine* m, uint16_t latch, uint8_t cra)
{
	c64_machine_state* s = &m->st;
	s->cia1 = c64_cia_initial();
	s->irq_pending = false;
	c64_state_write_cia1(s, 0xDC04, (uint8_t)(latch & 0xFF));
	c64_state_write_cia1(s, 0xDC05, (uint8_t)(latch >> 8)); /* loads the counter, the timer stopped */
	c64_state_write_cia1(s, 0xDC0E, cra);
}

static void tick(c64_machine* m, int32_t cycles)
{
	c64_state_tick_cia(&m->st, &m->st.cia1, cycles, false);
}

static void test_counts_down(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 100, 0x01);
	tick(m, 40);
	(void)dd_test_expect(t, c64_state_read_cia1(&m->st, 0xDC04) == 60, "CIA: Timer A counts down with the system clock",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_underflow_reloads(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 10, 0x01);
	tick(m, 11); /* 10 - 11 underflows, and the latch makes it 9 */
	(void)dd_test_expect(t, c64_state_read_cia1(&m->st, 0xDC04) == 9,
	                     "CIA: Timer A reloads from the latch after underflow", __FILE__, __LINE__);
	(void)dd_test_expect(t, (m->st.cia1.icr_data & 0x01) != 0, "CIA: Timer A underflow sets ICR bit 0", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_icr_read_clears(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	uint8_t first;
	uint8_t second;
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 10, 0x01);
	tick(m, 11);
	first = c64_state_read_cia1(&m->st, 0xDC0D);
	second = c64_state_read_cia1(&m->st, 0xDC0D);
	(void)dd_test_expect(t, (first & 0x01) != 0, "CIA: reading $DC0D reports the Timer A flag", __FILE__, __LINE__);
	(void)dd_test_expect(t, second == 0x00, "CIA: reading $DC0D clears the pending flags", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_one_shot(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 5, 0x09); /* bit 3 one-shot, bit 0 start */
	tick(m, 5);
	(void)dd_test_expect(t, !m->st.cia1.timer_a_running, "CIA: one-shot Timer A stops after underflow", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, (m->st.cia1.cra & 0x01) == 0, "CIA: one-shot clears the start bit in $DC0E", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_continuous(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 5, 0x01);
	tick(m, 6);
	(void)dd_test_expect(t, m->st.cia1.timer_a_running, "CIA: continuous Timer A keeps running after underflow",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_force_load(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 100, 0x01);
	tick(m, 40);                                /* the counter at 60 */
	c64_state_write_cia1(&m->st, 0xDC0E, 0x11); /* start and force-load */
	(void)dd_test_expect(t, c64_state_read_cia1(&m->st, 0xDC04) == 100,
	                     "CIA: writing $DC0E bit 4 force-loads the latch", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_enabled_interrupt(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 5, 0x01);
	c64_state_write_cia1(&m->st, 0xDC0D, 0x81); /* set the mask: timer A */
	tick(m, 6);
	(void)dd_test_expect(t, (m->st.cia1.icr_data & 0x80) != 0, "CIA: enabled Timer A underflow sets ICR bit 7",
	                     __FILE__, __LINE__);
	(void)dd_test_expect(t, m->st.irq_pending, "CIA: enabled Timer A underflow raises the CPU IRQ line", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_disabled_interrupt(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 5, 0x01); /* interrupts left disabled */
	tick(m, 6);
	(void)dd_test_expect(t, (m->st.cia1.icr_data & 0x01) != 0, "CIA: disabled Timer A still latches its flag", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, (m->st.cia1.icr_data & 0x80) == 0 && !m->st.irq_pending,
	                     "CIA: disabled Timer A does not interrupt", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_timer_b_cascade(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->cia1 = c64_cia_initial();
	s->irq_pending = false;
	c64_state_write_cia1(s, 0xDC06, 2);
	c64_state_write_cia1(s, 0xDC07, 0); /* timer B's latch 2 */
	c64_state_write_cia1(s, 0xDC04, 2);
	c64_state_write_cia1(s, 0xDC05, 0);    /* timer A's latch 2 */
	c64_state_write_cia1(s, 0xDC0F, 0x41); /* timer B counts timer A's underflows, and starts */
	c64_state_write_cia1(s, 0xDC0E, 0x01); /* timer A starts */
	for (int i = 0; i < 3; ++i)
	{
		tick(m, 2); /* three underflows of timer A */
	}
	(void)dd_test_expect(t, (s->cia1.icr_data & 0x02) != 0, "CIA: Timer B underflows after counting Timer A underflows",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_timer_b_cascade_period(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	bool early;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->cia1 = c64_cia_initial();
	s->irq_pending = false;
	c64_state_write_cia1(s, 0xDC06, 2);
	c64_state_write_cia1(s, 0xDC07, 0); /* timer B's latch 2 */
	c64_state_write_cia1(s, 0xDC04, 4);
	c64_state_write_cia1(s, 0xDC05, 0); /* timer A's latch 4 */
	c64_state_write_cia1(s, 0xDC0D, 0x82);
	c64_state_write_cia1(s, 0xDC0F, 0x41);
	c64_state_write_cia1(s, 0xDC0E, 0x01);
	tick(m, 4); /* one underflow of timer A */
	early = (s->cia1.icr_data & 0x02) != 0;
	tick(m, 4); /* the second: timer B reaches zero */
	(void)dd_test_expect(t, !early && (s->cia1.icr_data & 0x82) == 0x82 && s->irq_pending,
	                     "CIA: a cascaded Timer B underflows on the Timer A underflow that brings it to zero", __FILE__,
	                     __LINE__);
	(void)dd_test_expect(t, c64_state_read_cia1(s, 0xDC06) == 2, "CIA: a cascaded Timer B reloads its latch", __FILE__,
	                     __LINE__);
	c64_test_free(t, m);
}

static void test_cia2_mask_after_flag(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	uint8_t icr;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	s->cia2 = c64_cia_initial();
	s->nmi_pending = false;
	c64_state_write_cia2(s, 0xDD04, 5);
	c64_state_write_cia2(s, 0xDD05, 0);
	c64_state_write_cia2(s, 0xDD0E, 0x01);
	c64_state_tick_cia(s, &s->cia2, 6, true); /* the flag latches, its source masked */
	c64_state_write_cia2(s, 0xDD0D, 0x81);    /* and now enabled */
	icr = c64_state_read_cia2(s, 0xDD0D);
	(void)dd_test_expect(t, s->nmi_pending && (icr & 0x81) == 0x81,
	                     "CIA: enabling a latched CIA2 source raises NMI and sets $DD0D bit 7", __FILE__, __LINE__);
	c64_state_tick_cia(s, &s->cia2, 5, true);
	c64_state_write_cia2(s, 0xDD0D, 0x01); /* masked again before $DD0D is read */
	(void)dd_test_expect(t, (c64_state_read_cia2(s, 0xDD0D) & 0x81) == 0x01,
	                     "CIA: masking a latched CIA2 source clears $DD0D bit 7", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_cnt_stands_still(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	if (m == NULL)
	{
		return;
	}
	arm_timer_a(m, 100, 0x21);
	tick(m, 40);
	(void)dd_test_expect(t, c64_state_read_cia1(&m->st, 0xDC04) == 100, "CIA: Timer A counting CNT stands still",
	                     __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_tod_latch(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	uint8_t hours;
	uint8_t minutes;
	uint8_t seconds;
	uint8_t tenths;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	c64_state_write_cia1(s, 0xDC0E, 0x80); /* 50 Hz mains */
	c64_state_write_cia1(s, 0xDC0B, 0x11); /* 11 o'clock: stops the clock */
	c64_state_write_cia1(s, 0xDC0A, 0x59);
	c64_state_write_cia1(s, 0xDC09, 0x59);
	tick(m, 985248);
	(void)dd_test_expect(t, c64_state_read_cia1(s, 0xDC09) == 0x59, "CIA: writing the TOD hours stops the clock",
	                     __FILE__, __LINE__);
	c64_state_write_cia1(s, 0xDC08, 0x08); /* .8 seconds: starts it */
	tick(m, 985248 / 2);                   /* half a second */
	hours = c64_state_read_cia1(s, 0xDC0B);
	tick(m, 985248);
	minutes = c64_state_read_cia1(s, 0xDC0A);
	seconds = c64_state_read_cia1(s, 0xDC09);
	tenths = c64_state_read_cia1(s, 0xDC08);
	(void)dd_test_expect(t, hours == 0x92 && minutes == 0x00 && seconds == 0x00 && tenths == 0x03,
	                     "CIA: reading the TOD hours latches the time until the tenths are read", __FILE__, __LINE__);
	(void)dd_test_expect(t, c64_state_read_cia1(s, 0xDC09) == 0x01,
	                     "CIA: the TOD clock runs on once the tenths are read", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static void test_tod_alarm(dd_test* t)
{
	c64_machine* m = c64_test_machine(t);
	c64_machine_state* s;
	bool early;
	if (m == NULL)
	{
		return;
	}
	s = &m->st;
	c64_state_write_cia1(s, 0xDC0E, 0x80);
	c64_state_write_cia1(s, 0xDC0F, 0x80); /* writes set the alarm */
	c64_state_write_cia1(s, 0xDC0B, 0x01);
	c64_state_write_cia1(s, 0xDC0A, 0x00);
	c64_state_write_cia1(s, 0xDC09, 0x00);
	c64_state_write_cia1(s, 0xDC08, 0x05);
	c64_state_write_cia1(s, 0xDC0F, 0x00); /* and now the clock */
	c64_state_write_cia1(s, 0xDC0B, 0x01);
	c64_state_write_cia1(s, 0xDC0A, 0x00);
	c64_state_write_cia1(s, 0xDC09, 0x00);
	c64_state_write_cia1(s, 0xDC08, 0x00);
	c64_state_write_cia1(s, 0xDC0D, 0x84); /* the alarm interrupt */
	s->irq_pending = false;
	tick(m, 985248 / 10 * 4);
	early = s->irq_pending;
	tick(m, 985248 / 10 * 2);
	(void)dd_test_expect(t, !early && s->irq_pending && (s->cia1.icr_data & 0x84) == 0x84,
	                     "CIA: the TOD alarm raises an interrupt when the time reaches it", __FILE__, __LINE__);
	c64_test_free(t, m);
}

static const dd_test_case cases[] = {
	{"counts_down", test_counts_down},
	{"underflow_reloads", test_underflow_reloads},
	{"icr_read_clears", test_icr_read_clears},
	{"one_shot", test_one_shot},
	{"continuous", test_continuous},
	{"force_load", test_force_load},
	{"enabled_interrupt", test_enabled_interrupt},
	{"disabled_interrupt", test_disabled_interrupt},
	{"timer_b_cascade", test_timer_b_cascade},
	{"timer_b_cascade_period", test_timer_b_cascade_period},
	{"cia2_mask_after_flag", test_cia2_mask_after_flag},
	{"cnt_stands_still", test_cnt_stands_still},
	{"tod_latch", test_tod_latch},
	{"tod_alarm", test_tod_alarm},
};

const dd_test_suite c64_cia_suite = {"cia", cases, sizeof cases / sizeof cases[0]};
