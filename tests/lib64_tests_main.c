/* lib64 by Zac Walker
 *
 * The suites of lib64 and lib64::sid, run headless: lib64_tests [--data tests/data] [suite.case patterns].
 */

#include "c64_test.h"

int main(int argc, char** argv)
{
	static const dd_test_suite* const suites[] = {
		&c64_cpu_suite,   &c64_vic_suite,     &c64_cia_suite,     &c64_sid_audio_suite,
		&c64_sid_suite,   &c64_asm_suite,     &c64_listing_suite, &c64_machine_suite,
		&c64_media_suite, &c64_formats_suite, &c64_debug_suite,   &c64_sid_render_suite,
	};
	return dd_test_main(argc, argv, suites, sizeof suites / sizeof suites[0]);
}

/* The crash handlers, which need the system's headers. */
#define DD_TEST_MAIN 1
#include "dd_test.h"
