/* lib64 by Zac Walker
 *
 * The suite of lib64::host, run headless: lib64_host_tests --data tests/data [suite.case patterns]. It is a program of
 * its own because the host links libdesktop's platform, which the emulator's suites never need. The files its tests make
 * lie in a folder of the run's own, removed after the last test.
 */

#include "host_tests.h"

int main(int argc, char** argv)
{
	static const dd_test_suite* const suites[] = {&c64_host_suite};
	const int result = dd_test_main(argc, argv, suites, sizeof suites / sizeof suites[0]);
	return c64_host_tests_end() ? result : 1;
}

/* The crash handlers, which need the system's headers. */
#define DD_TEST_MAIN 1
#include "dd_test.h"
