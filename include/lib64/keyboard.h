#pragma once

// lib64 by Zac Walker
//
// The C64's keyboard: its keys by name, where each one sits in the keyboard
// matrix machine::set_key and queue_key press (machine.h), and the key that
// types a character. Which host key stands for which C64 key is the host's
// choice; this is the C64's half of that mapping.

#include <array>
#include <cstdint>
#include <optional>

namespace lib64
{
	// A place in the keyboard matrix: row 0-7 CIA1's port A line, column 0-7 its
	// port B line.
	struct key_position
	{
		int row = 0;
		int col = 0;

		friend constexpr bool operator==(const key_position&, const key_position&) = default;
	};

	// The C64's keys, by their legends. The 64 keys of the matrix come a row at a
	// time, so each one's value is its row * 8 + its column. Then come the keys a
	// host keyboard has that the C64 types with its left shift held: cursor up and
	// left, F2, F4, F6, F8 and INST. RESTORE is no key of the matrix but a line of
	// its own, which machine::press_restore pulses.
	enum class key : std::uint8_t
	{
		// clang-format off
		inst_del,  return_,    cursor_right, f7,       f1,          f3,        f5,       cursor_down,
		digit_3,   w,          a,            digit_4,  z,           s,         e,        left_shift,
		digit_5,   r,          d,            digit_6,  c,           f,         t,        x,
		digit_7,   y,          g,            digit_8,  b,           h,         u,        v,
		digit_9,   i,          j,            digit_0,  m,           k,         o,        n,
		plus,      p,          l,            minus,    period,      colon,     at,       comma,
		pound,     asterisk,   semicolon,    clr_home, right_shift, equals,    up_arrow, slash,
		digit_1,   left_arrow, ctrl,         digit_2,  space,       commodore, q,        run_stop,
		// Typed with the left shift held.
		cursor_up, cursor_left, f2, f4, f6, f8, insert,
		// clang-format on
	};

	// The positions pressing a key holds down: one, or for a key the C64 types
	// with shift held, the left shift's and then its own key's. A range of
	// key_position, to press or let go in turn.
	struct key_chord
	{
		std::array<key_position, 2> positions{};
		int count = 0;

		constexpr const key_position* begin() const noexcept { return positions.data(); }
		constexpr const key_position* end() const noexcept { return positions.data() + count; }
	};

	// Where a key is in the matrix: empty for a value that names no key.
	constexpr key_chord key_positions(const key k) noexcept
	{
		const auto at = [](const key matrix_key)
		{
			const auto value = static_cast<int>(matrix_key);
			return key_position{value / 8, value % 8};
		};
		const auto shifted = [&at](const key base)
		{
			return key_chord{{at(key::left_shift), at(base)}, 2};
		};

		switch (k)
		{
		case key::cursor_up: return shifted(key::cursor_down);
		case key::cursor_left: return shifted(key::cursor_right);
		case key::f2: return shifted(key::f1);
		case key::f4: return shifted(key::f3);
		case key::f6: return shifted(key::f5);
		case key::f8: return shifted(key::f7);
		case key::insert: return shifted(key::inst_del);
		default: return static_cast<int>(k) < 64 ? key_chord{{at(k)}, 1} : key_chord{};
		}
	}

	// The key that types a character with no shift held: a letter in either case
	// - the C64 starts in upper case - a digit, space, return ('\r' or '\n'), or
	// one of + - * / = @ : ; , . and the C64's own £ (U+00A3), up arrow (U+2191)
	// and left arrow (U+2190). None for any other character, a shifted one such
	// as ! or ? among them. A character, not a host's key code.
	constexpr std::optional<key> key_for_character(const char32_t c) noexcept
	{
		constexpr std::array letters = {key::a, key::b, key::c, key::d, key::e, key::f, key::g, key::h, key::i,
		                                key::j, key::k, key::l, key::m, key::n, key::o, key::p, key::q, key::r,
		                                key::s, key::t, key::u, key::v, key::w, key::x, key::y, key::z};
		constexpr std::array digits = {key::digit_0, key::digit_1, key::digit_2, key::digit_3, key::digit_4,
		                               key::digit_5, key::digit_6, key::digit_7, key::digit_8, key::digit_9};

		if (c >= U'a' && c <= U'z') return letters[c - U'a'];
		if (c >= U'A' && c <= U'Z') return letters[c - U'A'];
		if (c >= U'0' && c <= U'9') return digits[c - U'0'];

		switch (c)
		{
		case U' ': return key::space;
		case U'\r':
		case U'\n': return key::return_;
		case U'+': return key::plus;
		case U'-': return key::minus;
		case U'*': return key::asterisk;
		case U'/': return key::slash;
		case U'=': return key::equals;
		case U'@': return key::at;
		case U':': return key::colon;
		case U';': return key::semicolon;
		case U',': return key::comma;
		case U'.': return key::period;
		case U'\u00A3': return key::pound;
		case U'\u2191': return key::up_arrow;
		case U'\u2190': return key::left_arrow;
		default: return std::nullopt;
		}
	}
}
