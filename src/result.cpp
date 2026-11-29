// lib64 by Zac Walker
//
// The sentences lib64::describe gives each error (lib64/result.h).

#include "lib64/result.h"

const char* lib64::describe(const error e) noexcept
{
	switch (e)
	{
	case error::none: return "No error.";
	case error::empty: return "There is nothing to read.";
	case error::unrecognised: return "The file is not in a format this reads.";
	case error::truncated: return "The file is cut short.";
	case error::malformed: return "The file is damaged: a value in it is out of range.";
	case error::not_found: return "There is no such file.";
	case error::out_of_range: return "A value asked for is out of range.";
	case error::no_media: return "Nothing is loaded.";
	case error::too_small: return "The buffer is too small.";
	}
	return "Unknown error.";
}
