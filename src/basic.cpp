// lib64 by Zac Walker
//
// Commodore BASIC V2 tokenizer (see include/lib64/basic.h).

#include "lib64/basic.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lib64;

namespace
{
	constexpr uint16_t kBasicStart = 0x0801;
	constexpr size_t kMaxLineBytes = 250;
	constexpr size_t kMaxProgramBytes = 38911;

	struct keyword_entry
	{
		std::string_view text;
		uint8_t token;
	};

	// BASIC V2 keywords ($80-$CB), sorted longest-first so INPUT# matches before INPUT.
	const std::vector<keyword_entry>& sorted_keywords()
	{
		static const std::vector<keyword_entry> table = []
		{
			static constexpr std::string_view raw[] = {
				"END",  "FOR",     "NEXT",   "DATA",   "INPUT#", "INPUT", "DIM",   "READ",   "LET",  "GOTO", "RUN",
				"IF",   "RESTORE", "GOSUB",  "RETURN", "REM",    "STOP",  "ON",    "WAIT",   "LOAD", "SAVE", "VERIFY",
				"DEF",  "POKE",    "PRINT#", "PRINT",  "CONT",   "LIST",  "CLR",   "CMD",    "SYS",  "OPEN", "CLOSE",
				"GET",  "NEW",     "TAB(",   "TO",     "FN",     "SPC(",  "THEN",  "NOT",    "STEP", "+",    "-",
				"*",    "/",       "^",      "AND",    "OR",     ">",     "=",     "<",      "SGN",  "INT",  "ABS",
				"USR",  "FRE",     "POS",    "SQR",    "RND",    "LOG",   "EXP",   "COS",    "SIN",  "TAN",  "ATN",
				"PEEK", "LEN",     "STR$",   "VAL",    "ASC",    "CHR$",  "LEFT$", "RIGHT$", "MID$", "GO",
			};
			std::vector<keyword_entry> entries;
			entries.reserve(std::size(raw));
			for (size_t i = 0; i < std::size(raw); ++i) entries.push_back({raw[i], static_cast<uint8_t>(0x80 + i)});
			std::stable_sort(entries.begin(), entries.end(), [](const keyword_entry& a, const keyword_entry& b)
			{ return a.text.size() > b.text.size(); });
			return entries;
		}();
		return table;
	}

	std::string normalise_control_body(const std::string_view body)
	{
		std::string out;
		bool prev_space = true;
		for (const char ch : body)
		{
			if (ch == ' ' || ch == '\t')
			{
				if (!prev_space)
				{
					out.push_back(' ');
					prev_space = true;
				}
			}
			else
			{
				out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
				prev_space = false;
			}
		}
		if (!out.empty() && out.back() == ' ') out.pop_back();
		return out;
	}

	int lookup_control_name(const std::string_view name)
	{
		struct entry
		{
			std::string_view name;
			uint8_t code;
		};
		// clang-format off
		static constexpr entry table[] = {
			{"CLR", 147}, {"CLEAR", 147}, {"SHIFT CLR/HOME", 147}, {"HOME", 19}, {"CLR/HOME", 19},
			{"RVS ON", 18}, {"RVSON", 18}, {"RVS", 18}, {"REVERSE ON", 18},
			{"RVS OFF", 146}, {"RVSOFF", 146}, {"OFF", 146}, {"REVERSE OFF", 146},
			{"DOWN", 17}, {"UP", 145}, {"LEFT", 157}, {"RIGHT", 29},
			{"CRSR DOWN", 17}, {"CRSR UP", 145}, {"CRSR LEFT", 157}, {"CRSR RIGHT", 29},
			{"DEL", 20}, {"INST", 148}, {"INS", 148},
			{"BLK", 144}, {"BLACK", 144}, {"WHT", 5}, {"WHITE", 5}, {"RED", 28},
			{"CYN", 159}, {"CYAN", 159}, {"PUR", 156}, {"PURPLE", 156},
			{"GRN", 30}, {"GREEN", 30}, {"BLU", 31}, {"BLUE", 31}, {"YEL", 158}, {"YELLOW", 158},
			{"ORNG", 129}, {"ORANGE", 129}, {"BRN", 149}, {"BROWN", 149},
			{"LRED", 150}, {"LIGHT RED", 150}, {"PINK", 150},
			{"GRY1", 151}, {"DARK GREY", 151}, {"DARK GRAY", 151},
			{"GRY2", 152}, {"GREY", 152}, {"GRAY", 152},
			{"LGRN", 153}, {"LIGHT GREEN", 153}, {"LBLU", 154}, {"LIGHT BLUE", 154},
			{"GRY3", 155}, {"LIGHT GREY", 155}, {"LIGHT GRAY", 155},
			{"F1", 133}, {"F3", 134}, {"F5", 135}, {"F7", 136},
			{"F2", 137}, {"F4", 138}, {"F6", 139}, {"F8", 140},
			{"SPACE", 32}, {"SHIFT SPACE", 160}, {"PI", 255}, {"POUND", 92},
			{"LOWER", 14}, {"UPPER", 142},
		};
		// clang-format on
		for (const auto& e : table)
			if (e.name == name) return e.code;
		return -1;
	}

	bool parse_uint(const std::string_view s, int& out)
	{
		if (s.empty()) return false;
		unsigned int v = 0;
		const auto res = std::from_chars(s.data(), s.data() + s.size(), v, 10);
		if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) return false;
		out = static_cast<int>(v);
		return true;
	}

	// Expands {CLR}, {3 DOWN}, {DOWN*3}, {147} inside BASIC string literals.
	bool parse_control_code(const std::string_view body, std::vector<uint8_t>& out)
	{
		const std::string text = normalise_control_body(body);
		if (text.empty()) return false;

		std::string_view name = text;
		int count = 1;

		if (const size_t sp = text.find(' '); sp != std::string::npos)
		{
			int leading = 0;
			if (parse_uint(std::string_view(text).substr(0, sp), leading))
			{
				count = leading;
				name = std::string_view(text).substr(sp + 1);
			}
		}
		if (count == 1)
		{
			if (const size_t star = text.find('*'); star != std::string::npos)
			{
				std::string_view lhs = std::string_view(text).substr(0, star);
				std::string_view rhs = std::string_view(text).substr(star + 1);
				while (!lhs.empty() && lhs.back() == ' ') lhs.remove_suffix(1);
				while (!rhs.empty() && rhs.front() == ' ') rhs.remove_prefix(1);
				int mult = 0;
				if (!lhs.empty() && parse_uint(rhs, mult))
				{
					name = lhs;
					count = mult;
				}
			}
		}

		if (count < 1 || count > 80) return false;
		int code = -1;
		if (!parse_uint(name, code)) code = lookup_control_name(name);
		if (code < 0 || code > 255) return false;
		out.insert(out.end(), static_cast<size_t>(count), static_cast<uint8_t>(code));
		return true;
	}

	uint8_t basic_petscii(const std::string_view s, size_t& i)
	{
		const auto b0 = static_cast<uint8_t>(s[i]);
		if (b0 == 0xC2 && i + 1 < s.size() && static_cast<uint8_t>(s[i + 1]) == 0xA3)
		{
			i += 2;
			return 0x5C; // £
		}
		if (b0 == 0xE2 && i + 2 < s.size() && static_cast<uint8_t>(s[i + 1]) == 0x86)
		{
			const auto b2 = static_cast<uint8_t>(s[i + 2]);
			if (b2 == 0x91)
			{
				i += 3;
				return 0x5E; // ↑
			}
			if (b2 == 0x90)
			{
				i += 3;
				return 0x5F; // ←
			}
		}
		if (b0 == 0xCF && i + 1 < s.size() && static_cast<uint8_t>(s[i + 1]) == 0x80)
		{
			i += 2;
			return 0xFF; // π
		}
		++i;
		if (b0 >= 'a' && b0 <= 'z') return static_cast<uint8_t>(b0 - 0x20);
		return b0;
	}

	std::vector<uint8_t> tokenize_line(const std::string_view content)
	{
		std::string upper(content);
		for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

		std::vector<uint8_t> tokens;
		bool in_string = false;
		bool in_rem = false;
		bool in_data = false;

		size_t i = 0;
		while (i < content.size())
		{
			const char ch = content[i];
			if (ch == '"')
			{
				in_string = !in_string;
				tokens.push_back(static_cast<uint8_t>(ch));
				++i;
				continue;
			}
			if (in_string)
			{
				if (ch == '{')
				{
					const size_t close = content.find('}', i + 1);
					if (close != std::string_view::npos &&
					    parse_control_code(content.substr(i + 1, close - i - 1), tokens))
					{
						i = close + 1;
						continue;
					}
				}
				tokens.push_back(basic_petscii(content, i));
				continue;
			}
			if (in_rem)
			{
				tokens.push_back(basic_petscii(content, i));
				continue;
			}
			if (in_data)
			{
				if (ch == ':')
				{
					in_data = false;
					tokens.push_back(':');
					++i;
					continue;
				}
				tokens.push_back(basic_petscii(content, i));
				continue;
			}
			if (ch == '?')
			{
				tokens.push_back(0x99); // PRINT
				++i;
				continue;
			}

			bool matched = false;
			const std::string_view rest_upper = std::string_view(upper).substr(i);
			for (const auto& kw : sorted_keywords())
			{
				if (rest_upper.starts_with(kw.text))
				{
					tokens.push_back(kw.token);
					i += kw.text.size();
					if (kw.token == 0x8F) in_rem = true;
					else if (kw.token == 0x83) in_data = true;
					matched = true;
					break;
				}
			}
			if (!matched) tokens.push_back(basic_petscii(content, i));
		}
		return tokens;
	}
} // namespace

basic_result lib64::tokenize_basic(const std::string_view source)
{
	basic_result result;
	std::map<uint16_t, std::vector<uint8_t>> lines;

	int src_line = 1;
	size_t pos = 0;
	while (pos <= source.size())
	{
		const size_t nl = source.find('\n', pos);
		std::string_view raw = nl == std::string_view::npos ? source.substr(pos) : source.substr(pos, nl - pos);
		while (!raw.empty() && (raw.back() == '\r' || raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1);
		while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);

		if (!raw.empty())
		{
			size_t digits = 0;
			while (digits < raw.size() && std::isdigit(static_cast<unsigned char>(raw[digits]))) ++digits;
			if (digits == 0)
			{
				result.error = "BASIC line must start with a line number";
				result.error_line = src_line;
				return result;
			}
			int line_num = 0;
			if (!parse_uint(raw.substr(0, digits), line_num) || line_num < 0 || line_num > 63999)
			{
				result.error = "BASIC line number out of range (0-63999)";
				result.error_line = src_line;
				return result;
			}

			size_t body_start = digits;
			while (body_start < raw.size() && (raw[body_start] == ' ' || raw[body_start] == '\t')) ++body_start;
			const std::string_view body = raw.substr(body_start);
			if (body.empty())
			{
				lines.erase(static_cast<uint16_t>(line_num));
			}
			else
			{
				auto tokens = tokenize_line(body);
				if (tokens.size() > kMaxLineBytes)
				{
					result.error = "BASIC line " + std::to_string(line_num) + " is too long";
					result.error_line = src_line;
					return result;
				}
				lines[static_cast<uint16_t>(line_num)] = std::move(tokens);
			}
		}

		if (nl == std::string_view::npos) break;
		pos = nl + 1;
		++src_line;
	}

	if (lines.empty())
	{
		result.error = "BASIC program has no lines";
		result.error_line = 1;
		return result;
	}

	result.prg.push_back(static_cast<uint8_t>(kBasicStart & 0xFF));
	result.prg.push_back(static_cast<uint8_t>((kBasicStart >> 8) & 0xFF));

	uint16_t addr = kBasicStart;
	for (const auto& [line_num, tokens] : lines)
	{
		const uint16_t next_addr = static_cast<uint16_t>(addr + 4 + tokens.size() + 1);
		result.prg.push_back(static_cast<uint8_t>(next_addr & 0xFF));
		result.prg.push_back(static_cast<uint8_t>((next_addr >> 8) & 0xFF));
		result.prg.push_back(static_cast<uint8_t>(line_num & 0xFF));
		result.prg.push_back(static_cast<uint8_t>((line_num >> 8) & 0xFF));
		result.prg.insert(result.prg.end(), tokens.begin(), tokens.end());
		result.prg.push_back(0x00);
		addr = next_addr;
	}
	result.prg.push_back(0x00);
	result.prg.push_back(0x00);

	if (result.prg.size() - 2 > kMaxProgramBytes)
	{
		result.error = "BASIC program exceeds 38911 bytes";
		result.error_line = 1;
		result.prg.clear();
		return result;
	}

	result.ok = true;
	result.line_count = static_cast<int>(lines.size());
	return result;
}
