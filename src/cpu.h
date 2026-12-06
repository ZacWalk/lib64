#pragma once

#include <cstdint>

#include "lib64/debug.h"

// lib64 by Zac Walker
//
// 6502 CPU core interface: instruction execution, debug-trapped execution, and
// IRQ/NMI entry points.

namespace lib64
{
	struct machine_state;

	struct cpu_run_options
	{
		int32_t max_cycles = 0;       // cycle budget (0 = unlimited when max_instructions > 0)
		int64_t max_instructions = 0; // instruction limit (0 = unlimited)
		bool stop_on_traps = true;    // honour breakpoints, watchpoints, break_on_brk, break_on_jam
		bool skip_first_bp = false;   // skip breakpoint/BRK on instruction 0 so stepping off a trap advances
		int initial_depth = 0;
		int stop_depth = -1;        // if >= 0, stop once JSR/IRQ (+1) / RTS/RTI (-1) depth <= stop_depth
		bool wait_for_call = false; // for step_over: wait until the JSR itself has executed before checking stop_depth
		int target_raster = -1;     // if >= 0, stop when VIC raster reaches this line (0..311)
	};

	void cpu_exec(machine_state* s, int32_t tick_count);
	debug_event cpu_exec_debug(machine_state* s, const cpu_run_options& opts);
	void cpu_irq(machine_state* s);
	void nmi6502(machine_state* s);
}
