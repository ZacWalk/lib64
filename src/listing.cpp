// lib64 by Zac Walker
//
// A Commodore 64 image listed as the C64 lists a directory (lib64/listing.h):
// a disk's or a tape's directory as lib64 reads it, a cartridge by its name, a
// P00 or a PRG as one program; with the name the image gives itself, and drawn
// with the C64's character ROM.

#include "lib64/listing.h"
#include "lib64/video.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>

using namespace lib64;

namespace
{
	// One file of a listing, before it is laid out as a row.
	struct listed_file
	{
		uint8_t file_type = 0;
		std::span<const uint8_t> padded_name; // every byte of the name's field, padding and all
		std::vector<uint8_t> name;            // what autostart takes to start exactly this file
		uint32_t blocks = 0;
	};

	// A real 1581 directory holds at most 296 entries, so this only bites on a
	// corrupt or hostile image, whose chain could otherwise yield thousands of rows
	// for a caller that draws them as one image.
	constexpr size_t max_listing_rows = 512;

	// A cartridge has no type byte of its own, so its row is given one no
	// directory holds.
	constexpr uint8_t cartridge_type = 0x99;

	// The C64 screen code, which indexes the character ROM, for a PETSCII code.
	uint8_t petscii_to_screen_code(const uint8_t c)
	{
		if (c < 0x40) return c;                              // 0x20-0x3F: punctuation and digits
		if (c < 0x60) return static_cast<uint8_t>(c - 0x40); // 0x40-0x5F: @ A-Z [ pound ] up-arrow left-arrow
		if (c < 0x80) return static_cast<uint8_t>(c - 0x20); // 0x60-0x7F: graphics
		if (c < 0xC0) return static_cast<uint8_t>(c - 0x40); // 0xA0-0xBF: graphics
		if (c < 0xFF) return static_cast<uint8_t>(c - 0x80); // 0xC0-0xFE: graphics
		return 0x5E;                                         // 0xFF
	}

	// The screen code a raw PETSCII or ASCII byte is drawn with. Control codes,
	// space and shifted space all draw as a blank cell.
	uint8_t to_glyph_code(const uint8_t c)
	{
		if (c <= 0x20 || c == 0xA0 || (c >= 0x80 && c < 0xA0)) return 0x20;
		return petscii_to_screen_code(c);
	}

	// A PETSCII byte in the plain-text form of the listing. Graphics and control
	// codes have no ASCII equivalent, so they become blanks and stay aligned with
	// the glyph cells.
	char to_ascii(const uint8_t c)
	{
		if (c >= 0x20 && c <= 0x5A) return static_cast<char>(c);
		if (c >= 0xC1 && c <= 0xDA) return static_cast<char>(c - 0x80); // shifted A-Z
		return ' ';
	}

	// A name an image's header holds, in the plain text of the listing, without
	// the shifted spaces, spaces or NULs that pad it.
	std::string trimmed_text(const std::string& text)
	{
		const auto first = text.find_first_not_of(' ');
		if (first == std::string::npos) return {};
		return text.substr(first, text.find_last_not_of(' ') - first + 1);
	}

	std::string header_text(const std::span<const uint8_t> field)
	{
		std::string text;
		text.reserve(field.size());
		for (const auto c : field) text += to_ascii(c);
		return trimmed_text(text);
	}

	// A cartridge's name, which its header holds as ASCII rather than PETSCII, so a
	// lower-case letter is a letter.
	std::string ascii_header_text(const std::span<const uint8_t> field)
	{
		std::string text;
		text.reserve(field.size());
		for (const auto c : field) text += c >= 0x20 && c < 0x7F ? static_cast<char>(c) : ' ';
		return trimmed_text(text);
	}

	// A name as a drive compares it: up to the first $A0 padding byte or NUL.
	std::vector<uint8_t> stored_name(const std::span<const uint8_t> field)
	{
		const auto end = std::find_if(field.begin(), field.end(), [](const uint8_t c) { return c == 0xA0 || c == 0; });
		return {field.begin(), end};
	}

	// Lays the files out as the C64 lists a directory: the size in blocks, the
	// name in quotes and the type.
	void lay_out(media_listing& listing, const std::vector<listed_file>& files)
	{
		for (const auto& file : files)
		{
			if (listing.rows.size() >= max_listing_rows) break;
			if (file.file_type == 0) continue;

			std::string line;
			std::vector<uint8_t> codes;

			// A character for both the text and the glyphs.
			const auto push = [&](const uint8_t c)
			{
				line += to_ascii(c);
				codes.emplace_back(to_glyph_code(c));
			};

			for (const auto c : std::to_string(file.blocks)) push(static_cast<uint8_t>(c));

			// Always at least one space, even after a four-digit 1581 block count.
			do
			{
				push(' ');
			} while (line.size() < 4);

			push('"');
			for (const auto c : file.padded_name) push(c);
			push('"');

			// Pad out to the file-type column. A cartridge's name is 32 bytes and
			// already runs past it, so it gets a single separator rather than butting
			// up against the type.
			if (line.size() < 23)
			{
				while (line.size() < 23) push(' ');
			}
			else
			{
				push(' ');
			}

			std::string_view type;
			switch (file.file_type)
			{
			case 0x80: type = "DEL"; break;
			case 0x81: type = "SEQ"; break;
			case 0x82: type = "PRG"; break;
			case 0x83: type = "USR"; break;
			case 0x84: type = "REL"; break;
			case cartridge_type: type = "CRT"; break;
			default: break;
			}
			for (const auto c : type) push(static_cast<uint8_t>(c));

			const bool runs = listing.kind == media_kind::tape || file.file_type == cartridge_type ||
			                  (file.file_type & 0x07) == 2;
			listing.columns = std::max(listing.columns, static_cast<uint32_t>(codes.size()));
			listing.rows.push_back({std::move(line), std::move(codes), file.name, file.file_type, runs});
		}
	}

	// A file's size in disk blocks: 254 bytes of each 256-byte sector hold data.
	uint32_t blocks_for(const size_t bytes)
	{
		return static_cast<uint32_t>((bytes + 253) / 254);
	}

	// A CRT begins with a 64-byte header, the 32-byte cartridge name at 32. A P00
	// wraps a single program: an 8-byte "C64File\0" signature, a 16-byte PETSCII
	// name, a record-size byte, then the program.
	constexpr size_t crt_header_size = 64;
	constexpr size_t p00_header_size = 26;

	// A PRG carries no name: its row shows sixteen shifted spaces, which draw as
	// blanks.
	constexpr std::array<uint8_t, 16> unnamed = {0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0,
	                                             0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0};
}

result<media_listing> lib64::list_media(const std::span<const uint8_t> file)
{
	if (file.empty()) return error::empty;

	media_listing listing;
	listing.kind = identify(file);
	std::vector<listed_file> files;

	switch (listing.kind)
	{
	case media_kind::disk:
	{
		const auto directory = read_disk_directory(file);
		if (!directory) return directory.error();
		for (const auto& entry : directory->entries)
			files.push_back({entry.type, entry.padded_name, entry.name, entry.blocks});
		listing.title = header_text(directory->padded_name);
		lay_out(listing, files);
		return listing;
	}
	case media_kind::tape:
	{
		const auto directory = read_tape_directory(file);
		if (!directory) return directory.error();
		for (const auto& entry : directory->entries)
		{
			// The load address and the data the entry says it holds, in disk blocks.
			const size_t bytes = entry.end_address > entry.start_address
			                         ? static_cast<size_t>(entry.end_address - entry.start_address)
			                         : 0;
			files.push_back({entry.type, entry.padded_name, entry.name, blocks_for(bytes + 2)});
		}
		listing.title = header_text(directory->padded_name);
		lay_out(listing, files);
		return listing;
	}
	case media_kind::cartridge:
	{
		// A cartridge is one item however many ROM banks it holds, so it is listed
		// once, by name.
		const auto name = file.subspan(32, 32);
		files.push_back({cartridge_type, name, stored_name(name), blocks_for(file.size() - crt_header_size)});
		listing.title = ascii_header_text(name);
		lay_out(listing, files);
		return listing;
	}
	case media_kind::program:
	{
		if (file.size() >= 8 && std::memcmp(file.data(), "C64File", 7) == 0)
		{
			if (file.size() < p00_header_size) return error::truncated;
			const auto name = file.subspan(8, 16);
			files.push_back({0x82, name, stored_name(name), blocks_for(file.size() - p00_header_size)});
			listing.title = header_text(name);
		}
		else
		{
			if (file.size() < 2) return error::truncated;
			// The load address counts towards the blocks, as it does inside a P00.
			files.push_back({0x82, unnamed, {}, blocks_for(file.size())});
		}
		lay_out(listing, files);
		return listing;
	}
	case media_kind::sid:
	case media_kind::unknown: break;
	}

	return error::unrecognised;
}

result<> lib64::draw_listing(const media_listing& listing, const std::span<uint32_t> pixels, const size_t stride,
                             const uint32_t foreground, const uint32_t background) noexcept
{
	const size_t width = listing.width();
	const size_t height = listing.height();
	if (width == 0 || height == 0) return {};
	if (stride < width || pixels.size() < (height - 1) * stride + width) return error::too_small;

	const auto rom = character_rom();
	const uint32_t fg = foreground & 0xFFFFFF;
	const uint32_t bg = background & 0xFFFFFF;

	for (size_t li = 0; li < listing.rows.size(); ++li)
	{
		const auto& codes = listing.rows[li].screen_codes;
		const auto cells = std::min<size_t>(codes.size(), listing.columns);

		for (size_t row = 0; row < 8; ++row)
		{
			auto* const dst = pixels.data() + (li * 8 + row) * stride;
			std::fill_n(dst, width, bg);

			for (size_t ci = 0; ci < cells; ++ci)
			{
				// The upper-case and graphics set the C64 lists a directory in.
				const uint8_t bits = rom[static_cast<size_t>(codes[ci] & 0x7F) * 8 + row];

				// Most rows of a directory listing are blank; skipping them saves eight tests a cell.
				if (bits == 0) continue;

				auto* const cell = dst + ci * 8;
				for (size_t col = 0; col < 8; ++col)
					if (bits & (0x80 >> col)) cell[col] = fg;
			}
		}
	}

	return {};
}
