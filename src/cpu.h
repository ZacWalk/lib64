#ifndef C64_SRC_CPU_H
#define C64_SRC_CPU_H

/* lib64 by Zac Walker
 *
 * 6502 CPU core interface: instruction execution, debug-trapped execution, and the IRQ and NMI entry points.
 */

#include "lib64/debug.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct c64_machine c64_machine;
typedef struct c64_machine_state c64_machine_state;

#ifdef __cplusplus
extern "C"
{
#endif

/* How a debug-trapped run stops and how far it goes. The caller sets every field: there are no defaults. */
typedef struct c64_cpu_run_options
{
	int32_t max_cycles;       /* cycle budget; 0 means no cycle limit (debug execution) */
	int64_t max_instructions; /* instruction limit (0 = unlimited) */
	bool stop_on_traps;       /* honour breakpoints, watchpoints, break_on_brk, break_on_jam */
	bool skip_first_bp;       /* skip breakpoint/BRK on instruction 0 so stepping off a trap advances */
	int32_t initial_depth;
	int32_t stop_depth;    /* if >= 0, stop once JSR/IRQ (+1) / RTS/RTI (-1) depth <= stop_depth */
	bool wait_for_call;    /* for step_over: wait until the JSR itself has executed before checking stop_depth */
	int32_t target_raster; /* if >= 0, stop when VIC raster reaches this line (0..311) */
} c64_cpu_run_options;

void c64_cpu_exec(c64_machine_state* s, int32_t tick_count);
/* Takes the block, as the trace ring and the profile tables lie in it. */
c64_debug_event c64_cpu_exec_debug(c64_machine* m, const c64_cpu_run_options* opts);
void c64_cpu_irq(c64_machine_state* s);
void c64_cpu_nmi(c64_machine_state* s);

#ifdef __cplusplus
}
#endif

#endif
