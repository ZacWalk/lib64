/* lib64 by Zac Walker
 *
 * The trap a broken invariant stops in (c64_base.h): its report, then the end of the program.
 */

#include "c64_base.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void c64_trap(const char* what, const char* file, int line)
{
	(void)fprintf(stderr, "c64: check failed: %s at %s:%d\n", what, file, line);
	(void)fflush(stderr);
	abort();
}
