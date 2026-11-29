#pragma once

// lib64 by Zac Walker
//
// What the suite's files share: the runner that counts its checks, and the way
// into a machine's state, which the suite drives directly where a host cannot.

#include "lib64/machine.h"
#include "machine_state.h"

#include <iostream>
#include <string_view>

struct test_runner
{
	int failures = 0;
	int checks = 0;

	void check(const bool result, const std::string_view name)
	{
		++checks;
		std::cout << (result ? "PASS " : "FAIL ") << name << '\n';
		if (!result) ++failures;
	}
};

inline lib64::machine_state& state(lib64::machine& m)
{
	return lib64::detail::machine_access::state(m);
}

inline const lib64::machine_state& state(const lib64::machine& m)
{
	return lib64::detail::machine_access::state(m);
}

// The Commodore 64 listing: disk, tape, cartridge and program images listed as
// the C64 lists them, and drawn in its characters (listing-tests.cpp).
void run_listing_tests(test_runner& tests);
