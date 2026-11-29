#pragma once

// lib64 by Zac Walker
//
// How lib64 says a call failed. Every call that can fail answers a result: what
// was asked for, or the error that says why there is none. Nothing in lib64
// throws, but for allocation failure.

#include <cstdint>
#include <utility>

namespace lib64
{
	// Why a call failed, for a host to act on or show.
	enum class error : std::uint8_t
	{
		none = 0,
		empty,        // no bytes at all
		unrecognised, // not what the call reads: no signature, or a size no such image has
		truncated,    // the right format, cut short of what its header says it holds
		malformed,    // the right format, holding what the format cannot: a field out of range
		not_found,    // no file by that name, or no program at all
		out_of_range, // an argument outside what the call takes, such as a sub-tune the tune lacks
		no_media,     // nothing loaded for the call to act on
		too_small,    // a buffer smaller than what the call writes
	};

	// A sentence in English saying what an error means, for a log or a message.
	const char* describe(error e) noexcept;

	// A value, or the error that says why there is none. value() of a failure is
	// a default T, so a caller that ignores the error still reads a valid object.
	template <class T = void> class [[nodiscard]] result
	{
	public:
		result(T value) : _value(std::move(value)) {}
		result(const lib64::error e) noexcept : _error(e) {}

		bool has_value() const noexcept { return _error == lib64::error::none; }
		explicit operator bool() const noexcept { return has_value(); }
		lib64::error error() const noexcept { return _error; }

		T& value() & noexcept { return _value; }
		const T& value() const& noexcept { return _value; }
		T&& value() && noexcept { return std::move(_value); }

		T& operator*() & noexcept { return _value; }
		const T& operator*() const& noexcept { return _value; }
		T&& operator*() && noexcept { return std::move(_value); }
		T* operator->() noexcept { return &_value; }
		const T* operator->() const noexcept { return &_value; }

	private:
		T _value{};
		lib64::error _error = lib64::error::none;
	};

	// What a call that only acts answers: success, or why it failed.
	template <> class [[nodiscard]] result<void>
	{
	public:
		result() noexcept = default;
		result(const lib64::error e) noexcept : _error(e) {}

		bool has_value() const noexcept { return _error == lib64::error::none; }
		explicit operator bool() const noexcept { return has_value(); }
		lib64::error error() const noexcept { return _error; }

	private:
		lib64::error _error = lib64::error::none;
	};
}
