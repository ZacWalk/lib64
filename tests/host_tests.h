#ifndef C64_HOST_TESTS_H
#define C64_HOST_TESTS_H

/* lib64 by Zac Walker
 *
 * What the host library's suite and its program share: the suite, and the end of a run, which removes the folder of the
 * run's own that the suite's files lie in.
 */

#include "dd_test.h"

#ifdef __cplusplus
extern "C"
{
#endif

extern const dd_test_suite c64_host_suite;

/* Removes the run's folder, with whatever its tests left in it, after the last test: false when it cannot. */
bool c64_host_tests_end(void);

#ifdef __cplusplus
}
#endif

#endif
