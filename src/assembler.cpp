// lib64 by Zac Walker
//
// A two-pass 6502 assembler built on the opcode table in opcodes.cpp.
// Pre-pass resolves constant equates (so zero-page equates select 2-byte
// zero-page addressing), pass 1 collects labels and freezes instruction sizes,
// and pass 2 emits machine code, segments and source-line mappings.

#include "lib64/assembler.h"
#include "opcodes.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace lib64;

namespace
{
	enum addr_mode_idx
	{
		AM_IMP,
		AM_ACC,
		AM_IMM,
		AM_ZP,
		AM_ZPX,
		AM_ZPY,
		AM_ABS,
		AM_ABSX,
		AM_ABSY,
		AM_IND,
		AM_INDX,
		AM_INDY,
		AM_REL,
		AM_COUNT
	};

	int mode_index(const std::string_view s)
	{
		if (s == "implied") return AM_IMP;
		if (s == "accumulator") return AM_ACC;
		if (s == "#immediate") return AM_IMM;
		if (s == "$zero page") return AM_ZP;
		if (s == "$zero page,X") return AM_ZPX;
		if (s == "$zero page,Y") return AM_ZPY;
		if (s == "$absolute") return AM_ABS;
		if (s == "$absolute,X") return AM_ABSX;
		if (s == "$absolute,Y") return AM_ABSY;
		if (s == "($indirect)") return AM_IND;
		if (s == "($indirect,X)") return AM_INDX;
		if (s == "($indirect),Y") return AM_INDY;
		if (s == "relative") return AM_REL;
		return -1;
	}

	int mode_size(const int mode, const std::string_view mnemonic)
	{
		switch (mode)
		{
		case AM_IMP: return mnemonic == "BRK" ? 2 : 1;
		case AM_ACC: return 1;
		case AM_IMM:
		case AM_ZP:
		case AM_ZPX:
		case AM_ZPY:
		case AM_INDX:
		case AM_INDY:
		case AM_REL: return 2;
		case AM_ABS:
		case AM_ABSX:
		case AM_ABSY:
		case AM_IND: return 3;
		default: return 1;
		}
	}

	struct mnemonic_ops
	{
		int op[AM_COUNT];
		mnemonic_ops()
		{
			for (int& o : op) o = -1;
		}
	};

	// Reverse map built once from the opcode table: mnemonic -> opcode per mode.
	const std::unordered_map<std::string, mnemonic_ops>& mnemonic_table()
	{
		static const std::unordered_map<std::string, mnemonic_ops> table = []
		{
			std::unordered_map<std::string, mnemonic_ops> t;
			for (int b = 0; b < 256; ++b)
			{
				const std::string name = opcodes[b].name;
				if (name == "UNDEFINED" || name == "JAM") continue;
				const int m = mode_index(opcodes[b].addressing_mode);
				if (m < 0) continue;
				int& slot = t[name].op[m];
				if (slot < 0) slot = b; // documented encoding wins over an undocumented alias
			}
			return t;
		}();
		return table;
	}

	enum class dir_kind
	{
		none,
		org,
		equ,
		byte,
		word,
		text,
		asciiz,
		fill,
		incbin,
		include,
	};

	std::string to_upper(std::string_view s)
	{
		std::string r(s);
		for (char& c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		return r;
	}

	std::string_view trim_sv(std::string_view s)
	{
		const auto a = s.find_first_not_of(" \t\r\n");
		if (a == std::string_view::npos) return {};
		const auto b = s.find_last_not_of(" \t\r\n");
		return s.substr(a, b - a + 1);
	}

	bool is_ident_start(const char c)
	{
		return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
	}

	bool is_ident_char(const char c)
	{
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	}

	dir_kind directive_of(std::string_view word)
	{
		if (!word.empty() && (word.front() == '.' || word.front() == '!')) word.remove_prefix(1);
		const std::string u = to_upper(word);
		if (u == "ORG") return dir_kind::org;
		if (u == "EQU") return dir_kind::equ;
		if (u == "BYTE" || u == "BYT" || u == "DB" || u == "DFB") return dir_kind::byte;
		if (u == "WORD" || u == "DW") return dir_kind::word;
		if (u == "TEXT" || u == "ASC" || u == "ASCII") return dir_kind::text;
		if (u == "ASCIIZ") return dir_kind::asciiz;
		if (u == "FILL" || u == "DS" || u == "RES") return dir_kind::fill;
		if (u == "INCBIN" || u == "BINARY") return dir_kind::incbin;
		if (u == "INCLUDE") return dir_kind::include;
		return dir_kind::none;
	}

	bool is_reserved_word(const std::string_view word)
	{
		if (directive_of(word) != dir_kind::none) return true;
		return mnemonic_table().find(to_upper(word)) != mnemonic_table().end();
	}

	std::string strip_comment(const std::string_view s)
	{
		char quote = 0;
		for (size_t i = 0; i < s.size(); ++i)
		{
			const char ch = s[i];
			if (quote)
			{
				if (ch == quote) quote = 0;
			}
			else if (ch == '"' || ch == '\'')
			{
				quote = ch;
			}
			else if (ch == ';')
			{
				return std::string(s.substr(0, i));
			}
		}
		return std::string(s);
	}

	// Decode one UTF-8 code point at s[pos], advancing pos.
	bool next_codepoint(const std::string_view s, size_t& pos, uint32_t& cp)
	{
		if (pos >= s.size()) return false;
		const auto b0 = static_cast<uint8_t>(s[pos]);
		if (b0 < 0x80)
		{
			cp = b0;
			++pos;
			return true;
		}
		if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size())
		{
			cp = ((b0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[pos + 1]) & 0x3Fu);
			pos += 2;
			return true;
		}
		if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size())
		{
			cp = ((b0 & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[pos + 1]) & 0x3Fu) << 6) |
			     (static_cast<uint8_t>(s[pos + 2]) & 0x3Fu);
			pos += 3;
			return true;
		}
		if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size())
		{
			cp = ((b0 & 0x07u) << 18) | ((static_cast<uint8_t>(s[pos + 1]) & 0x3Fu) << 12) |
			     ((static_cast<uint8_t>(s[pos + 2]) & 0x3Fu) << 6) | (static_cast<uint8_t>(s[pos + 3]) & 0x3Fu);
			pos += 4;
			return true;
		}
		cp = b0;
		++pos;
		return true;
	}

	// Store text the way it is typed on a C64 in its default mode: lower-case ASCII
	// becomes unshifted (upper-case) PETSCII, plus the few C64 symbols outside ASCII.
	bool codepoint_to_petscii(const uint32_t cp, uint8_t& out)
	{
		if (cp >= 'a' && cp <= 'z')
		{
			out = static_cast<uint8_t>(cp - 0x20);
			return true;
		}
		switch (cp)
		{
		case 0x00A3: out = 0x5C; return true; // £
		case 0x2191: out = 0x5E; return true; // ↑
		case 0x2190: out = 0x5F; return true; // ←
		case 0x03C0: out = 0xFF; return true; // π
		default: break;
		}
		if (cp <= 0xFF)
		{
			out = static_cast<uint8_t>(cp);
			return true;
		}
		return false;
	}

	bool encode_petscii_string(const std::string_view text, std::vector<uint8_t>& out, std::string& err)
	{
		size_t pos = 0;
		uint32_t cp = 0;
		while (next_codepoint(text, pos, cp))
		{
			uint8_t b = 0;
			if (!codepoint_to_petscii(cp, b))
			{
				err = "character has no PETSCII code";
				return false;
			}
			out.push_back(b);
		}
		return true;
	}

	// Returns inner text for "string" (or multi-character 'string'); nullopt for single 'c' or non-strings.
	std::optional<std::string_view> string_literal(std::string_view item)
	{
		item = trim_sv(item);
		if (item.size() >= 2 && item.front() == '"' && item.back() == '"') return item.substr(1, item.size() - 2);
		if (item.size() >= 2 && item.front() == '\'' && item.back() == '\'')
		{
			const std::string_view inner = item.substr(1, item.size() - 2);
			size_t pos = 0;
			uint32_t cp = 0;
			int count = 0;
			while (next_codepoint(inner, pos, cp)) ++count;
			if (count >= 2) return inner;
		}
		return std::nullopt;
	}

	std::vector<std::string> split_list(const std::string_view text)
	{
		std::vector<std::string> items;
		size_t start = 0;
		char quote = 0;
		int depth = 0;
		for (size_t i = 0; i < text.size(); ++i)
		{
			const char ch = text[i];
			if (quote)
			{
				if (ch == quote) quote = 0;
			}
			else if (ch == '"' || ch == '\'')
			{
				quote = ch;
			}
			else if (ch == '(')
			{
				++depth;
			}
			else if (ch == ')' && depth > 0)
			{
				--depth;
			}
			else if (ch == ',' && depth == 0)
			{
				items.emplace_back(trim_sv(text.substr(start, i - start)));
				start = i + 1;
			}
		}
		items.emplace_back(trim_sv(text.substr(start)));
		return items;
	}

	constexpr size_t max_output = 0x10000;
	constexpr size_t max_errors = 64;
	constexpr int max_include_depth = 16;

	struct source_line
	{
		std::string file;
		int line_num = 0;
		std::string trimmed;
		bool label_col = false;
	};

	struct parsed_line
	{
		std::string label;
		std::string mnemonic;
		dir_kind directive = dir_kind::none;
		std::string operand;
		std::string parse_error;
	};

	parsed_line parse_line(const std::string_view text, const bool label_col)
	{
		parsed_line r;
		if (text.empty()) return r;

		// Origin: * = expr
		if (text[0] == '*')
		{
			size_t p = 1;
			while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) ++p;
			if (p < text.size() && text[p] == '=')
			{
				r.directive = dir_kind::org;
				r.operand = std::string(trim_sv(text.substr(p + 1)));
				return r;
			}
			r.parse_error = "expected '=' after '*'";
			return r;
		}

		// Equates: NAME = expr  or  NAME[:] [.!]EQU expr
		if (is_ident_start(text[0]))
		{
			size_t p = 1;
			while (p < text.size() && is_ident_char(text[p])) ++p;
			size_t q = p;
			while (q < text.size() && (text[q] == ' ' || text[q] == '\t')) ++q;
			if (q < text.size() && text[q] == '=' && (q + 1 >= text.size() || text[q + 1] != '='))
			{
				r.directive = dir_kind::equ;
				r.label = to_upper(text.substr(0, p));
				r.operand = std::string(trim_sv(text.substr(q + 1)));
				return r;
			}
			size_t after_colon = p;
			if (after_colon < text.size() && text[after_colon] == ':') ++after_colon;
			if (after_colon < text.size() && (text[after_colon] == ' ' || text[after_colon] == '\t'))
			{
				size_t kw_start = after_colon;
				while (kw_start < text.size() && (text[kw_start] == ' ' || text[kw_start] == '\t')) ++kw_start;
				size_t kw_end = kw_start;
				while (kw_end < text.size() && text[kw_end] != ' ' && text[kw_end] != '\t') ++kw_end;
				if (kw_end > kw_start && directive_of(text.substr(kw_start, kw_end - kw_start)) == dir_kind::equ)
				{
					r.directive = dir_kind::equ;
					r.label = to_upper(text.substr(0, p));
					r.operand = std::string(trim_sv(text.substr(kw_end)));
					return r;
				}
			}
		}

		std::string_view remaining = text;
		if (is_ident_start(remaining[0]))
		{
			size_t p = 1;
			while (p < remaining.size() && is_ident_char(remaining[p])) ++p;
			if (p < remaining.size() && remaining[p] == ':')
			{
				r.label = to_upper(remaining.substr(0, p));
				remaining = trim_sv(remaining.substr(p + 1));
			}
			else if (label_col && (p == remaining.size() || remaining[p] == ' ' || remaining[p] == '\t'))
			{
				const std::string_view word = remaining.substr(0, p);
				if (!is_reserved_word(word))
				{
					r.label = to_upper(word);
					remaining = trim_sv(remaining.substr(p));
				}
			}
		}

		if (remaining.empty()) return r;

		const size_t sp = remaining.find_first_of(" \t");
		const std::string_view first = sp == std::string_view::npos ? remaining : remaining.substr(0, sp);
		const std::string_view operand = sp == std::string_view::npos ? std::string_view{}
		                                                              : trim_sv(remaining.substr(sp + 1));

		const dir_kind dir = directive_of(first);
		if (dir != dir_kind::none)
		{
			r.directive = dir;
			r.operand = std::string(operand);
			return r;
		}
		if (first[0] == '.' || first[0] == '!')
		{
			r.parse_error = "unknown directive '" + std::string(first) + "'";
			return r;
		}

		const std::string mnem = to_upper(first);
		if (mnemonic_table().find(mnem) == mnemonic_table().end())
		{
			r.parse_error = "unknown instruction '" + std::string(first) + "'";
			return r;
		}
		r.mnemonic = mnem;
		r.operand = std::string(operand);
		return r;
	}

	struct sym_entry
	{
		int64_t value = 0;
		bool is_equate = false;
		int line = 0;
		std::string file;
	};

	struct eval_result
	{
		bool ok = true;
		bool resolved = true;
		int64_t value = 0;
		std::string unresolved;
		std::string error;
	};

	// Recursive-descent expression evaluator:
	//   leading < or > applies to the entire expression (standard 6502 #<label+1)
	//   precedence: () -> unary (+ - ~ < >) -> * / % -> + - -> << >> -> & -> ^ -> |
	class expr_parser
	{
	public:
		expr_parser(const std::string_view text, const std::unordered_map<std::string, sym_entry>& syms,
		            const std::optional<int64_t> line_addr, const bool strict) :
			_s(trim_sv(text)), _syms(syms), _line_addr(line_addr), _strict(strict)
		{
		}

		eval_result run()
		{
			if (_s.empty()) return fail("missing value");

			char byte_sel = 0;
			skip_space();
			if (_pos < _s.size() && (_s[_pos] == '<' || _s[_pos] == '>'))
			{
				byte_sel = _s[_pos++];
			}

			eval_result r = parse_or();
			if (!r.ok) return r;
			skip_space();
			if (_pos < _s.size()) return fail("invalid expression '" + std::string(_s) + "'");

			if (!r.resolved)
			{
				if (_strict) return fail("undefined symbol '" + r.unresolved + "'");
				return r;
			}
			if (byte_sel == '<') r.value &= 0xFF;
			else if (byte_sel == '>') r.value = (r.value >> 8) & 0xFF;
			return r;
		}

	private:
		void skip_space()
		{
			while (_pos < _s.size() && (_s[_pos] == ' ' || _s[_pos] == '\t')) ++_pos;
		}

		eval_result fail(std::string msg)
		{
			eval_result r;
			r.ok = false;
			r.resolved = false;
			r.error = std::move(msg);
			return r;
		}

		eval_result unresolved(std::string name)
		{
			eval_result r;
			r.ok = true;
			r.resolved = false;
			r.unresolved = std::move(name);
			return r;
		}

		eval_result parse_or()
		{
			auto lhs = parse_xor();
			while (lhs.ok)
			{
				skip_space();
				if (_pos >= _s.size() || _s[_pos] != '|') break;
				++_pos;
				auto rhs = parse_xor();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else lhs.value |= rhs.value;
			}
			return lhs;
		}

		eval_result parse_xor()
		{
			auto lhs = parse_and();
			while (lhs.ok)
			{
				skip_space();
				if (_pos >= _s.size() || _s[_pos] != '^') break;
				++_pos;
				auto rhs = parse_and();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else lhs.value ^= rhs.value;
			}
			return lhs;
		}

		eval_result parse_and()
		{
			auto lhs = parse_shift();
			while (lhs.ok)
			{
				skip_space();
				if (_pos >= _s.size() || _s[_pos] != '&') break;
				++_pos;
				auto rhs = parse_shift();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else lhs.value &= rhs.value;
			}
			return lhs;
		}

		eval_result parse_shift()
		{
			auto lhs = parse_sum();
			while (lhs.ok)
			{
				skip_space();
				if (_pos + 1 >= _s.size()) break;
				const bool shl = _s[_pos] == '<' && _s[_pos + 1] == '<';
				const bool shr = _s[_pos] == '>' && _s[_pos + 1] == '>';
				if (!shl && !shr) break;
				_pos += 2;
				auto rhs = parse_sum();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else if (rhs.value < 0 || rhs.value >= 63)
				{
					return fail("shift count out of range");
				}
				else
				{
					lhs.value = shl ? (lhs.value << rhs.value) : (lhs.value >> rhs.value);
				}
			}
			return lhs;
		}

		eval_result parse_sum()
		{
			auto lhs = parse_product();
			while (lhs.ok)
			{
				skip_space();
				if (_pos >= _s.size() || (_s[_pos] != '+' && _s[_pos] != '-')) break;
				const char op = _s[_pos++];
				auto rhs = parse_product();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else
				{
					lhs.value = op == '+' ? (lhs.value + rhs.value) : (lhs.value - rhs.value);
				}
			}
			return lhs;
		}

		eval_result parse_product()
		{
			auto lhs = parse_primary();
			while (lhs.ok)
			{
				skip_space();
				if (_pos >= _s.size() || (_s[_pos] != '*' && _s[_pos] != '/' && _s[_pos] != '%')) break;
				const char op = _s[_pos++];
				auto rhs = parse_primary();
				if (!rhs.ok) return rhs;
				if (!lhs.resolved || !rhs.resolved)
				{
					lhs.resolved = false;
					if (lhs.unresolved.empty()) lhs.unresolved = rhs.unresolved;
				}
				else if (op == '*')
				{
					lhs.value *= rhs.value;
				}
				else if (rhs.value == 0)
				{
					return fail("division by zero");
				}
				else if (op == '/')
				{
					lhs.value /= rhs.value;
				}
				else
				{
					lhs.value %= rhs.value;
				}
			}
			return lhs;
		}

		eval_result parse_primary()
		{
			skip_space();
			if (_pos >= _s.size()) return fail("unexpected end of expression");

			const char ch = _s[_pos];
			if (ch == '+')
			{
				++_pos;
				return parse_primary();
			}
			if (ch == '-')
			{
				++_pos;
				auto v = parse_primary();
				if (v.ok && v.resolved) v.value = -v.value;
				return v;
			}
			if (ch == '~')
			{
				++_pos;
				auto v = parse_primary();
				if (v.ok && v.resolved) v.value = ~v.value;
				return v;
			}
			if (ch == '<' || ch == '>')
			{
				++_pos;
				auto v = parse_primary();
				if (v.ok && v.resolved) v.value = ch == '<' ? (v.value & 0xFF) : ((v.value >> 8) & 0xFF);
				return v;
			}
			if (ch == '(')
			{
				++_pos;
				auto v = parse_or();
				if (!v.ok) return v;
				skip_space();
				if (_pos >= _s.size() || _s[_pos] != ')') return fail("missing closing ')'");
				++_pos;
				return v;
			}
			if (ch == '*')
			{
				++_pos;
				if (!_line_addr) return unresolved("*");
				eval_result r;
				r.value = *_line_addr;
				return r;
			}
			if (ch == '\'')
			{
				++_pos;
				uint32_t cp = 0;
				if (!next_codepoint(_s, _pos, cp)) return fail("empty character literal");
				if (_pos >= _s.size() || _s[_pos] != '\'') return fail("unterminated character literal");
				++_pos;
				uint8_t b = 0;
				if (!codepoint_to_petscii(cp, b)) return fail("character has no PETSCII code");
				eval_result r;
				r.value = b;
				return r;
			}
			if (ch == '$')
			{
				++_pos;
				const size_t start = _pos;
				while (_pos < _s.size() && std::isxdigit(static_cast<unsigned char>(_s[_pos]))) ++_pos;
				if (_pos == start || (_pos < _s.size() && (is_ident_char(_s[_pos]) || _s[_pos] == '$')))
					return fail("invalid hexadecimal number");
				return parse_uint(_s.substr(start, _pos - start), 16);
			}
			if (ch == '0' && _pos + 1 < _s.size() && (_s[_pos + 1] == 'x' || _s[_pos + 1] == 'X'))
			{
				_pos += 2;
				const size_t start = _pos;
				while (_pos < _s.size() && std::isxdigit(static_cast<unsigned char>(_s[_pos]))) ++_pos;
				if (_pos == start || (_pos < _s.size() && (is_ident_char(_s[_pos]) || _s[_pos] == '$')))
					return fail("invalid hexadecimal number");
				return parse_uint(_s.substr(start, _pos - start), 16);
			}
			if (ch == '%')
			{
				++_pos;
				const size_t start = _pos;
				while (_pos < _s.size() && (_s[_pos] == '0' || _s[_pos] == '1')) ++_pos;
				if (_pos == start || (_pos < _s.size() && (is_ident_char(_s[_pos]) || _s[_pos] == '$')))
					return fail("invalid binary number");
				return parse_uint(_s.substr(start, _pos - start), 2);
			}
			if (std::isdigit(static_cast<unsigned char>(ch)))
			{
				const size_t start = _pos;
				while (_pos < _s.size() && std::isdigit(static_cast<unsigned char>(_s[_pos]))) ++_pos;
				if (_pos < _s.size() && (is_ident_char(_s[_pos]) || _s[_pos] == '$'))
					return fail("invalid decimal number");
				return parse_uint(_s.substr(start, _pos - start), 10);
			}
			if (is_ident_start(ch))
			{
				const size_t start = _pos;
				++_pos;
				while (_pos < _s.size() && is_ident_char(_s[_pos])) ++_pos;
				const std::string_view raw = _s.substr(start, _pos - start);
				const auto it = _syms.find(to_upper(raw));
				if (it != _syms.end())
				{
					eval_result r;
					r.value = it->second.value;
					return r;
				}
				return unresolved(std::string(raw));
			}
			return fail("invalid expression '" + std::string(_s) + "'");
		}

		eval_result parse_uint(const std::string_view digits, const int base)
		{
			unsigned long long v = 0;
			const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), v, base);
			if (res.ec != std::errc{} || res.ptr != digits.data() + digits.size() || v > 0xFFFFFFFFULL)
				return fail("number out of range");
			eval_result r;
			r.value = static_cast<int64_t>(v);
			return r;
		}

		std::string_view _s;
		size_t _pos = 0;
		const std::unordered_map<std::string, sym_entry>& _syms;
		std::optional<int64_t> _line_addr;
		bool _strict = false;
	};

	// Find index of matching ')' for '(' at start, respecting quotes; npos if unmatched.
	size_t match_paren(const std::string_view s, const size_t start)
	{
		int depth = 0;
		char quote = 0;
		for (size_t i = start; i < s.size(); ++i)
		{
			const char ch = s[i];
			if (quote)
			{
				if (ch == quote) quote = 0;
			}
			else if (ch == '"' || ch == '\'')
			{
				quote = ch;
			}
			else if (ch == '(')
			{
				++depth;
			}
			else if (ch == ')')
			{
				--depth;
				if (depth == 0) return i;
			}
		}
		return std::string_view::npos;
	}

	// Find a trailing ",X" or ",Y" at top-level parentheses depth 0.
	bool split_trailing_index(const std::string_view s, std::string_view& base, char& reg)
	{
		int depth = 0;
		char quote = 0;
		size_t comma = std::string_view::npos;
		for (size_t i = 0; i < s.size(); ++i)
		{
			const char ch = s[i];
			if (quote)
			{
				if (ch == quote) quote = 0;
			}
			else if (ch == '"' || ch == '\'')
			{
				quote = ch;
			}
			else if (ch == '(')
			{
				++depth;
			}
			else if (ch == ')' && depth > 0)
			{
				--depth;
			}
			else if (ch == ',' && depth == 0)
			{
				comma = i;
			}
		}
		if (comma == std::string_view::npos) return false;
		const std::string_view tail = trim_sv(s.substr(comma + 1));
		if (tail.size() == 1 && (tail[0] == 'X' || tail[0] == 'x' || tail[0] == 'Y' || tail[0] == 'y'))
		{
			base = trim_sv(s.substr(0, comma));
			reg = static_cast<char>(std::toupper(static_cast<unsigned char>(tail[0])));
			return true;
		}
		return false;
	}

	struct classified_operand
	{
		int mode = -1;
		std::string expr;
	};

	classified_operand classify_operand(const std::string_view operand, const mnemonic_ops& ops,
	                                    const std::unordered_map<std::string, sym_entry>& syms, const int64_t line_addr)
	{
		const auto has = [&](const int m)
		{
			return ops.op[m] >= 0;
		};
		const std::string_view op = trim_sv(operand);

		if (op.empty())
		{
			if (has(AM_IMP)) return {AM_IMP, {}};
			if (has(AM_ACC)) return {AM_ACC, {}};
			return {-1, {}};
		}
		if ((op == "A" || op == "a") && has(AM_ACC)) return {AM_ACC, {}};
		if (op[0] == '#') return {AM_IMM, std::string(trim_sv(op.substr(1)))};
		if (has(AM_REL)) return {AM_REL, std::string(op)};

		if (op[0] == '(')
		{
			const size_t close = match_paren(op, 0);
			if (close != std::string_view::npos)
			{
				const std::string_view inside = trim_sv(op.substr(1, close - 1));
				const std::string_view after = trim_sv(op.substr(close + 1));
				if (after.empty())
				{
					std::string_view base;
					char reg = 0;
					if (split_trailing_index(inside, base, reg) && reg == 'X' && has(AM_INDX))
						return {AM_INDX, std::string(base)};
					if (has(AM_IND)) return {AM_IND, std::string(inside)};
				}
				else if (after[0] == ',')
				{
					const std::string_view tail = trim_sv(after.substr(1));
					if (tail.size() == 1 && (tail[0] == 'Y' || tail[0] == 'y') && has(AM_INDY))
						return {AM_INDY, std::string(inside)};
				}
			}
		}

		std::string_view base;
		char reg = 0;
		if (split_trailing_index(op, base, reg))
		{
			const int zp = reg == 'X' ? AM_ZPX : AM_ZPY;
			const int abs = reg == 'X' ? AM_ABSX : AM_ABSY;
			const auto ev = expr_parser(base, syms, line_addr, false).run();
			if (ev.ok && ev.resolved && ev.value >= 0 && ev.value <= 0xFF && has(zp)) return {zp, std::string(base)};
			return {abs, std::string(base)};
		}

		const auto ev = expr_parser(op, syms, line_addr, false).run();
		if (ev.ok && ev.resolved && ev.value >= 0 && ev.value <= 0xFF && has(AM_ZP)) return {AM_ZP, std::string(op)};
		return {AM_ABS, std::string(op)};
	}

	struct asm_ctx
	{
		const assembler_options* options = nullptr;
		std::unordered_map<std::string, sym_entry> symbols;
		std::vector<std::string> symbol_order;
		std::unordered_map<std::string, std::vector<uint8_t>> bin_cache;
		assembler_result r;

		int64_t addr = 0xC000;
		uint16_t origin = 0xC000;
		bool started = false;
		bool final = false;
		size_t emitted = 0;

		void record_error(const std::string& file, const int line, const std::string& msg)
		{
			if (r.errors.size() >= max_errors) return;
			r.errors.push_back({line, file, msg});
			if (r.error.empty())
			{
				r.error = msg;
				r.error_line = line;
			}
		}

		bool define_symbol(const std::string& name, const int64_t value, const bool is_equate, const std::string& file,
		                   const int line)
		{
			if (symbols.find(name) != symbols.end())
			{
				record_error(file, line, "duplicate symbol '" + name + "'");
				return false;
			}
			symbols.emplace(name, sym_entry{value, is_equate, line, file});
			symbol_order.push_back(name);
			return true;
		}

		const std::vector<uint8_t>* load_binary(const std::string& name, const std::string& file, const int line)
		{
			if (const auto it = bin_cache.find(name); it != bin_cache.end()) return &it->second;
			if (!options || !options->read_file)
			{
				record_error(file, line, "INCBIN unavailable: no file reader configured for '" + name + "'");
				return nullptr;
			}
			auto data = options->read_file(name);
			if (!data)
			{
				record_error(file, line, "file not found: '" + name + "'");
				return nullptr;
			}
			auto [it, _] = bin_cache.emplace(name, std::move(*data));
			return &it->second;
		}

		bool set_origin(const int64_t target, const std::string& file, const int line)
		{
			if (target < 0 || target > 0xFFFF)
			{
				record_error(file, line, "origin address out of range ($0000-$FFFF)");
				return false;
			}
			if (!started)
			{
				addr = target;
				return true;
			}
			if (target < addr)
			{
				record_error(file, line, "ORG cannot move backwards after emitting code or data");
				return false;
			}
			if (final)
			{
				// Pad contiguous output with zeroes while leaving segments distinct.
				const size_t gap = static_cast<size_t>(target - addr);
				if (emitted + gap > max_output)
				{
					record_error(file, line, "program exceeds 64K of output");
					return false;
				}
				r.bytes.insert(r.bytes.end(), gap, 0);
				emitted += gap;
			}
			addr = target;
			return true;
		}

		bool emit(const uint8_t b, const std::string& file, const int line)
		{
			if (addr < 0 || addr > 0xFFFF)
			{
				record_error(file, line, "address wrapped past $FFFF");
				return false;
			}
			if (!started)
			{
				origin = static_cast<uint16_t>(addr);
				started = true;
			}
			if (emitted >= max_output)
			{
				record_error(file, line, "program exceeds 64K of output");
				return false;
			}
			if (final)
			{
				r.bytes.push_back(b);
				if (r.segments.empty() || static_cast<int64_t>(r.segments.back().origin) +
				                                  static_cast<int64_t>(r.segments.back().bytes.size()) !=
				                              addr)
				{
					r.segments.push_back({static_cast<uint16_t>(addr), {}});
				}
				r.segments.back().bytes.push_back(b);
			}
			++emitted;
			++addr;
			return true;
		}
	};

	void expand_source(asm_ctx& ctx, const std::string_view source, const std::string& filename,
	                   std::vector<source_line>& out, std::vector<std::string>& stack)
	{
		if (static_cast<int>(stack.size()) > max_include_depth)
		{
			ctx.record_error(filename, 1, "INCLUDE depth exceeded");
			return;
		}
		stack.push_back(filename);

		int line_num = 1;
		size_t pos = 0;
		while (pos <= source.size())
		{
			const size_t nl = source.find('\n', pos);
			std::string_view raw = nl == std::string_view::npos ? source.substr(pos) : source.substr(pos, nl - pos);
			if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);

			const std::string code = strip_comment(raw);
			const std::string_view trimmed = trim_sv(code);
			const bool label_col = !code.empty() && is_ident_start(code[0]);

			if (!trimmed.empty())
			{
				const parsed_line p = parse_line(trimmed, label_col);
				if (p.directive == dir_kind::include)
				{
					const auto lit = string_literal(p.operand);
					const std::string inc_name(lit ? *lit : trim_sv(p.operand));
					if (inc_name.empty())
					{
						ctx.record_error(filename, line_num, "INCLUDE requires a filename");
					}
					else if (std::find(stack.begin(), stack.end(), inc_name) != stack.end())
					{
						ctx.record_error(filename, line_num, "circular INCLUDE '" + inc_name + "'");
					}
					else if (!ctx.options || !ctx.options->read_file)
					{
						ctx.record_error(filename, line_num,
						                 "INCLUDE unavailable: no file reader configured for '" + inc_name + "'");
					}
					else if (const auto data = ctx.options->read_file(inc_name))
					{
						const std::string inc_text(reinterpret_cast<const char*>(data->data()), data->size());
						expand_source(ctx, inc_text, inc_name, out, stack);
					}
					else
					{
						ctx.record_error(filename, line_num, "included file not found: '" + inc_name + "'");
					}
				}
				else
				{
					out.push_back({filename, line_num, std::string(trimmed), label_col});
				}
			}

			if (nl == std::string_view::npos) break;
			pos = nl + 1;
			++line_num;
		}
		stack.pop_back();
	}

	bool eval_data_bytes(asm_ctx& ctx, const parsed_line& p, const int64_t line_addr, const bool strict,
	                     const std::string& file, const int line, std::vector<uint8_t>& out)
	{
		if (p.operand.empty())
		{
			ctx.record_error(file, line, "data directive requires at least one operand");
			return false;
		}
		const auto items = split_list(p.operand);
		for (const auto& item : items)
		{
			if (item.empty())
			{
				ctx.record_error(file, line, "empty operand in data directive");
				return false;
			}
			if (const auto text = string_literal(item))
			{
				std::string err;
				if (!encode_petscii_string(*text, out, err))
				{
					ctx.record_error(file, line, err);
					return false;
				}
				continue;
			}
			const auto ev = expr_parser(item, ctx.symbols, line_addr, strict).run();
			if (!ev.ok)
			{
				ctx.record_error(file, line, ev.error);
				return false;
			}
			if (!ev.resolved)
			{
				out.push_back(0);
			}
			else if (ev.value < -128 || ev.value > 0xFF)
			{
				ctx.record_error(file, line, "value " + std::to_string(ev.value) + " does not fit in a byte");
				return false;
			}
			else
			{
				out.push_back(static_cast<uint8_t>(ev.value & 0xFF));
			}
		}
		if (p.directive == dir_kind::asciiz) out.push_back(0);
		return true;
	}
} // namespace

assembler_result lib64::assemble(const std::string_view source, const assembler_options& options)
{
	asm_ctx ctx;
	ctx.options = &options;

	std::vector<source_line> lines;
	std::vector<std::string> include_stack;
	expand_source(ctx, source, options.filename, lines, include_stack);
	if (!ctx.r.errors.empty()) return ctx.r;

	std::vector<parsed_line> parsed(lines.size());
	for (size_t i = 0; i < lines.size(); ++i) parsed[i] = parse_line(lines[i].trimmed, lines[i].label_col);

	// Pre-pass: resolve constant equates (iterated to a fixpoint so chained constants
	// defined in any order are ready before Pass 1 sizes zero-page instructions).
	std::unordered_set<size_t> resolved_equates;
	std::unordered_set<std::string> seen_equate_names;
	std::unordered_set<std::string> duplicate_equate_names;
	for (const auto& p : parsed)
	{
		if (p.directive != dir_kind::equ || p.label.empty()) continue;
		if (!seen_equate_names.insert(p.label).second) duplicate_equate_names.insert(p.label);
	}
	bool progress = true;
	while (progress)
	{
		progress = false;
		for (size_t i = 0; i < lines.size(); ++i)
		{
			if (resolved_equates.count(i)) continue;
			const auto& p = parsed[i];
			if (p.directive != dir_kind::equ || p.label.empty() || duplicate_equate_names.count(p.label)) continue;
			const auto ev = expr_parser(p.operand, ctx.symbols, std::nullopt, false).run();
			if (ev.ok && ev.resolved)
			{
				ctx.define_symbol(p.label, ev.value, true, lines[i].file, lines[i].line_num);
				resolved_equates.insert(i);
				progress = true;
			}
		}
	}

	// Pass 1: assign label addresses, resolve remaining equates, freeze addressing modes.
	std::vector<int> line_modes(lines.size(), -1);
	std::vector<std::string> line_exprs(lines.size());
	std::vector<size_t> deferred_equates;
	ctx.addr = 0xC000;
	ctx.origin = 0xC000;
	ctx.started = false;
	ctx.final = false;
	ctx.emitted = 0;

	for (size_t i = 0; i < lines.size(); ++i)
	{
		const auto& ln = lines[i];
		const auto& p = parsed[i];
		if (!p.parse_error.empty())
		{
			ctx.record_error(ln.file, ln.line_num, p.parse_error);
			continue;
		}

		const int64_t line_addr = ctx.addr;

		if (p.directive == dir_kind::equ)
		{
			if (resolved_equates.count(i)) continue;
			if (p.label.empty())
			{
				ctx.record_error(ln.file, ln.line_num, "EQU requires a symbol name");
				continue;
			}
			const auto ev = expr_parser(p.operand, ctx.symbols, line_addr, false).run();
			if (!ev.ok)
			{
				ctx.record_error(ln.file, ln.line_num, ev.error);
				continue;
			}
			if (ev.resolved)
			{
				ctx.define_symbol(p.label, ev.value, true, ln.file, ln.line_num);
				resolved_equates.insert(i);
			}
			else
			{
				deferred_equates.push_back(i);
			}
			continue;
		}

		if (!p.label.empty())
		{
			if (line_addr < 0 || line_addr > 0xFFFF)
				ctx.record_error(ln.file, ln.line_num, "label address out of range");
			else ctx.define_symbol(p.label, line_addr, false, ln.file, ln.line_num);
		}

		if (p.directive != dir_kind::none)
		{
			switch (p.directive)
			{
			case dir_kind::org:
			{
				const auto ev = expr_parser(p.operand, ctx.symbols, line_addr, true).run();
				if (!ev.ok) ctx.record_error(ln.file, ln.line_num, ev.error);
				else ctx.set_origin(ev.value, ln.file, ln.line_num);
				break;
			}
			case dir_kind::byte:
			case dir_kind::text:
			case dir_kind::asciiz:
			{
				std::vector<uint8_t> tmp;
				if (eval_data_bytes(ctx, p, line_addr, false, ln.file, ln.line_num, tmp))
				{
					for (size_t k = 0; k < tmp.size(); ++k)
						if (!ctx.emit(0, ln.file, ln.line_num)) break;
				}
				break;
			}
			case dir_kind::word:
			{
				if (p.operand.empty())
				{
					ctx.record_error(ln.file, ln.line_num, "WORD requires at least one operand");
					break;
				}
				const auto items = split_list(p.operand);
				for (const auto& item : items)
				{
					if (item.empty())
					{
						ctx.record_error(ln.file, ln.line_num, "empty operand in WORD directive");
						break;
					}
					if (!ctx.emit(0, ln.file, ln.line_num) || !ctx.emit(0, ln.file, ln.line_num)) break;
				}
				break;
			}
			case dir_kind::fill:
			{
				const auto items = split_list(p.operand);
				if (items.empty() || items[0].empty() || items.size() > 2)
				{
					ctx.record_error(ln.file, ln.line_num, "FILL expects count [, value]");
					break;
				}
				const auto cnt = expr_parser(items[0], ctx.symbols, line_addr, true).run();
				if (!cnt.ok)
				{
					ctx.record_error(ln.file, ln.line_num, cnt.error);
					break;
				}
				if (cnt.value < 0 || cnt.value > static_cast<int64_t>(max_output))
				{
					ctx.record_error(ln.file, ln.line_num, "FILL count out of range");
					break;
				}
				for (int64_t k = 0; k < cnt.value; ++k)
					if (!ctx.emit(0, ln.file, ln.line_num)) break;
				break;
			}
			case dir_kind::incbin:
			{
				const auto lit = string_literal(p.operand);
				const std::string name(lit ? *lit : trim_sv(p.operand));
				if (const auto* data = ctx.load_binary(name, ln.file, ln.line_num))
				{
					for (size_t k = 0; k < data->size(); ++k)
						if (!ctx.emit(0, ln.file, ln.line_num)) break;
				}
				break;
			}
			default: break;
			}
			continue;
		}

		if (!p.mnemonic.empty())
		{
			const auto& ops = mnemonic_table().at(p.mnemonic);
			const auto cls = classify_operand(p.operand, ops, ctx.symbols, line_addr);
			if (cls.mode < 0 || ops.op[cls.mode] < 0)
			{
				ctx.record_error(ln.file, ln.line_num, p.mnemonic + " has no matching addressing mode");
				continue;
			}
			line_modes[i] = cls.mode;
			line_exprs[i] = cls.expr;
			const int size = mode_size(cls.mode, p.mnemonic);
			for (int k = 0; k < size; ++k)
				if (!ctx.emit(0, ln.file, ln.line_num)) break;
		}
	}

	// Resolve forward-referenced equates now that all labels are known.
	progress = true;
	while (progress && !deferred_equates.empty())
	{
		progress = false;
		for (auto it = deferred_equates.begin(); it != deferred_equates.end();)
		{
			const size_t idx = *it;
			const auto ev = expr_parser(parsed[idx].operand, ctx.symbols, std::nullopt, false).run();
			if (ev.ok && ev.resolved)
			{
				ctx.define_symbol(parsed[idx].label, ev.value, true, lines[idx].file, lines[idx].line_num);
				it = deferred_equates.erase(it);
				progress = true;
			}
			else
			{
				++it;
			}
		}
	}
	for (const size_t idx : deferred_equates)
	{
		const auto ev = expr_parser(parsed[idx].operand, ctx.symbols, std::nullopt, true).run();
		ctx.record_error(lines[idx].file, lines[idx].line_num, ev.ok ? "unresolved equate" : ev.error);
	}

	if (!ctx.r.errors.empty()) return ctx.r;

	// Pass 2: emit bytes, segments and source-line map using frozen addressing modes.
	ctx.addr = 0xC000;
	ctx.origin = 0xC000;
	ctx.started = false;
	ctx.final = true;
	ctx.emitted = 0;
	ctx.r.bytes.clear();
	ctx.r.segments.clear();
	ctx.r.source_map.clear();

	for (size_t i = 0; i < lines.size(); ++i)
	{
		const auto& ln = lines[i];
		const auto& p = parsed[i];
		const int64_t line_addr = ctx.addr;
		const size_t emitted_before = ctx.emitted;

		if (p.directive != dir_kind::none)
		{
			switch (p.directive)
			{
			case dir_kind::org:
			{
				const auto ev = expr_parser(p.operand, ctx.symbols, line_addr, true).run();
				if (!ev.ok) ctx.record_error(ln.file, ln.line_num, ev.error);
				else ctx.set_origin(ev.value, ln.file, ln.line_num);
				break;
			}
			case dir_kind::equ: break;
			case dir_kind::byte:
			case dir_kind::text:
			case dir_kind::asciiz:
			{
				std::vector<uint8_t> data;
				if (eval_data_bytes(ctx, p, line_addr, true, ln.file, ln.line_num, data))
				{
					for (const uint8_t b : data)
						if (!ctx.emit(b, ln.file, ln.line_num)) break;
				}
				break;
			}
			case dir_kind::word:
			{
				for (const auto& item : split_list(p.operand))
				{
					const auto ev = expr_parser(item, ctx.symbols, line_addr, true).run();
					if (!ev.ok)
					{
						ctx.record_error(ln.file, ln.line_num, ev.error);
						ctx.emit(0, ln.file, ln.line_num);
						ctx.emit(0, ln.file, ln.line_num);
						continue;
					}
					if (ev.value < -0x8000 || ev.value > 0xFFFF)
					{
						ctx.record_error(ln.file, ln.line_num,
						                 "value " + std::to_string(ev.value) + " does not fit in a word");
						ctx.emit(0, ln.file, ln.line_num);
						ctx.emit(0, ln.file, ln.line_num);
						continue;
					}
					ctx.emit(static_cast<uint8_t>(ev.value & 0xFF), ln.file, ln.line_num);
					ctx.emit(static_cast<uint8_t>((ev.value >> 8) & 0xFF), ln.file, ln.line_num);
				}
				break;
			}
			case dir_kind::fill:
			{
				const auto items = split_list(p.operand);
				const auto cnt = expr_parser(items[0], ctx.symbols, line_addr, true).run();
				uint8_t fill_byte = 0;
				if (items.size() == 2)
				{
					const auto val = expr_parser(items[1], ctx.symbols, line_addr, true).run();
					if (!val.ok) ctx.record_error(ln.file, ln.line_num, val.error);
					else if (val.value < -128 || val.value > 0xFF)
						ctx.record_error(ln.file, ln.line_num, "FILL value does not fit in a byte");
					else fill_byte = static_cast<uint8_t>(val.value & 0xFF);
				}
				for (int64_t k = 0; cnt.ok && k < cnt.value; ++k)
					if (!ctx.emit(fill_byte, ln.file, ln.line_num)) break;
				break;
			}
			case dir_kind::incbin:
			{
				const auto lit = string_literal(p.operand);
				const std::string name(lit ? *lit : trim_sv(p.operand));
				if (const auto* data = ctx.load_binary(name, ln.file, ln.line_num))
				{
					for (const uint8_t b : *data)
						if (!ctx.emit(b, ln.file, ln.line_num)) break;
				}
				break;
			}
			default: break;
			}
		}
		else if (!p.mnemonic.empty())
		{
			const int mode = line_modes[i];
			const auto& ops = mnemonic_table().at(p.mnemonic);
			const int size = mode_size(mode, p.mnemonic);
			ctx.emit(static_cast<uint8_t>(ops.op[mode]), ln.file, ln.line_num);

			if (mode == AM_IMP)
			{
				if (p.mnemonic == "BRK") ctx.emit(0, ln.file, ln.line_num);
			}
			else if (mode != AM_ACC)
			{
				const auto ev = expr_parser(line_exprs[i], ctx.symbols, line_addr, true).run();
				if (!ev.ok)
				{
					ctx.record_error(ln.file, ln.line_num, ev.error);
					for (int k = 1; k < size; ++k) ctx.emit(0, ln.file, ln.line_num);
				}
				else if (mode == AM_REL)
				{
					const int64_t off = ev.value - (ctx.addr + 1);
					if (off < -128 || off > 127)
					{
						ctx.record_error(ln.file, ln.line_num,
						                 "branch target out of range (" + std::to_string(off) + " bytes)");
						ctx.emit(0, ln.file, ln.line_num);
					}
					else ctx.emit(static_cast<uint8_t>(off & 0xFF), ln.file, ln.line_num);
				}
				else if (size == 2)
				{
					const int64_t lo = mode == AM_IMM ? -128 : 0;
					if (ev.value < lo || ev.value > 0xFF)
					{
						ctx.record_error(ln.file, ln.line_num,
						                 "value " + std::to_string(ev.value) + " does not fit in a byte");
						ctx.emit(0, ln.file, ln.line_num);
					}
					else ctx.emit(static_cast<uint8_t>(ev.value & 0xFF), ln.file, ln.line_num);
				}
				else
				{
					if (ev.value < 0 || ev.value > 0xFFFF)
					{
						ctx.record_error(ln.file, ln.line_num,
						                 "address " + std::to_string(ev.value) + " is outside $0000-$FFFF");
						ctx.emit(0, ln.file, ln.line_num);
						ctx.emit(0, ln.file, ln.line_num);
					}
					else
					{
						ctx.emit(static_cast<uint8_t>(ev.value & 0xFF), ln.file, ln.line_num);
						ctx.emit(static_cast<uint8_t>((ev.value >> 8) & 0xFF), ln.file, ln.line_num);
					}
				}
			}
		}

		const size_t produced = ctx.emitted - emitted_before;
		if (produced > 0 && p.directive != dir_kind::org)
		{
			ctx.r.source_map.push_back({static_cast<uint16_t>(line_addr),
			                            static_cast<uint16_t>(std::min<size_t>(produced, 0xFFFF)), ln.line_num,
			                            ln.file});
		}
	}

	ctx.r.origin = ctx.origin;
	ctx.r.symbols.reserve(ctx.symbol_order.size());
	for (const auto& name : ctx.symbol_order)
	{
		const auto& sym = ctx.symbols.at(name);
		ctx.r.symbols.push_back({name, static_cast<uint16_t>(sym.value & 0xFFFF), sym.is_equate, sym.line, sym.file});
	}
	ctx.r.ok = ctx.r.errors.empty();
	return ctx.r;
}

std::vector<uint8_t> lib64::make_prg(const uint16_t origin, const std::span<const uint8_t> bytes, const bool basic_stub)
{
	std::vector<uint8_t> prg;
	if (basic_stub && origin >= 0x0810)
	{
		// Tokenized "10 SYS <origin>" at $0801, padded with zeroes up to origin.
		const std::string addr_str = std::to_string(origin);
		const uint16_t next_ptr = static_cast<uint16_t>(0x0801 + 4 + 2 + addr_str.size() + 1);
		std::vector<uint8_t> stub;
		stub.push_back(static_cast<uint8_t>(next_ptr & 0xFF));
		stub.push_back(static_cast<uint8_t>((next_ptr >> 8) & 0xFF));
		stub.push_back(10);   // line number 10 (lo)
		stub.push_back(0);    // line number 10 (hi)
		stub.push_back(0x9E); // SYS token
		stub.push_back(' ');
		for (const char c : addr_str) stub.push_back(static_cast<uint8_t>(c));
		stub.push_back(0x00); // end of line
		stub.push_back(0x00); // end of program
		stub.push_back(0x00);

		const size_t pad_to = static_cast<size_t>(origin - 0x0801);
		if (stub.size() <= pad_to)
		{
			prg.reserve(2 + pad_to + bytes.size());
			prg.push_back(0x01);
			prg.push_back(0x08);
			prg.insert(prg.end(), stub.begin(), stub.end());
			prg.insert(prg.end(), pad_to - stub.size(), 0x00);
			prg.insert(prg.end(), bytes.begin(), bytes.end());
			return prg;
		}
	}

	prg.reserve(2 + bytes.size());
	prg.push_back(static_cast<uint8_t>(origin & 0xFF));
	prg.push_back(static_cast<uint8_t>((origin >> 8) & 0xFF));
	prg.insert(prg.end(), bytes.begin(), bytes.end());
	return prg;
}
