// lib64 by Zac Walker
//
// The Commodore 64 listing (lib64/listing.h): D64, D71 and D81 directories, T64
// tapes, CRT cartridges, P00 and PRG programs listed as the C64 lists them, the
// name each gives itself, and a listing drawn in the C64's characters.

#include "lib64/listing.h"
#include "tests.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace lib64;

namespace
{
	using bytes = std::vector<uint8_t>;

	// A file built a field at a time.
	struct builder
	{
		bytes b;

		builder& raw(const std::string_view s)
		{
			for (const auto c : s) b.push_back(static_cast<uint8_t>(c));
			return *this;
		}

		builder& raw(const bytes& v)
		{
			b.insert(b.end(), v.begin(), v.end());
			return *this;
		}

		builder& u8(const unsigned v)
		{
			b.push_back(static_cast<uint8_t>(v));
			return *this;
		}

		builder& be16(const unsigned v) { return u8(v >> 8).u8(v); }
		builder& le16(const unsigned v) { return u8(v).u8(v >> 8); }
		builder& be32(const uint32_t v) { return be16(v >> 16).be16(v & 0xffff); }
		builder& le32(const uint32_t v) { return le16(v & 0xffff).le16(v >> 16); }

		builder& zeros(const size_t n)
		{
			b.insert(b.end(), n, 0);
			return *this;
		}
	};

	// A string literal's bytes, NULs included, without its terminator.
	template <size_t N> bytes lit(const char (&s)[N])
	{
		return bytes(s, s + N - 1);
	}

	constexpr size_t d64_size = 174848; // 35 tracks
	constexpr size_t d71_size = 349696; // 70 tracks
	constexpr size_t d81_size = 819200; // 80 tracks

	// Where the drives keep the first directory sector: track 18 sector 1 on a 1541 and a 1571, track
	// 40 sector 3 on a 1581.
	constexpr size_t d64_directory = 0x16600;
	constexpr size_t d81_directory = 0x61B00;

	// A directory entry in the slot'th place of the sector at `sector`: its type, its name padded with
	// shifted spaces, and its size in blocks.
	void put_entry(bytes& image, const size_t sector, const size_t slot, const uint8_t type,
	               const std::string_view name, const uint16_t blocks)
	{
		const auto at = sector + slot * 32;
		image[at + 2] = type;
		for (size_t i = 0; i < 16; ++i) image[at + 5 + i] = i < name.size() ? static_cast<uint8_t>(name[i]) : 0xA0;
		image[at + 30] = static_cast<uint8_t>(blocks);
		image[at + 31] = static_cast<uint8_t>(blocks >> 8);
	}

	// Points a directory sector at the next; track 0 ends the chain.
	void link(bytes& image, const size_t sector, const uint8_t track, const uint8_t next_sector)
	{
		image[sector] = track;
		image[sector + 1] = next_sector;
	}

	// The listing, or an empty one where list_media says why there is none.
	media_listing list(const bytes& file)
	{
		return list_media(file).value();
	}

	std::vector<std::string> texts(const media_listing& listing)
	{
		std::vector<std::string> result;
		result.reserve(listing.rows.size());
		for (const auto& row : listing.rows) result.push_back(row.text);
		return result;
	}

	bool same(const std::vector<std::string>& actual, const std::vector<std::string>& expected)
	{
		if (actual == expected) return true;
		for (const auto& line : actual) std::printf("    row: '%s'\n", line.c_str());
		return false;
	}

	struct t64_entry
	{
		uint8_t type = 1;
		uint8_t type_1541 = 0x82;
		uint16_t start = 0x0801;
		uint16_t end = 0x0801;
		std::string_view name;
	};

	// A T64 whose description is `description`, with room for `room` entries and `used` of them used.
	bytes make_t64(const std::string_view description, const uint16_t room, const uint16_t used,
	               const std::vector<t64_entry>& entries)
	{
		builder t;
		t.raw(description).zeros(32 - description.size()).le16(0x0101).le16(room).le16(used).zeros(2);
		t.raw("TAPE").zeros(20);

		for (const auto& e : entries)
		{
			t.u8(e.type).u8(e.type_1541).le16(e.start).le16(e.end).le16(0).le32(0).le32(0);
			t.raw(e.name);
			for (auto i = e.name.size(); i < 16; ++i) t.u8(0x20);
		}

		return t.b;
	}

	builder crt_header(const std::string_view name)
	{
		builder crt;
		crt.raw("C64 CARTRIDGE   ").be32(0x40).be16(0x0100).be16(0).u8(0).u8(1).zeros(6);
		crt.raw(name).zeros(32 - name.size());
		return crt;
	}

	void list_disks(test_runner& tests)
	{
		{
			bytes image(d64_size, 0);
			link(image, d64_directory, 0, 0xFF);
			put_entry(image, d64_directory, 0, 0x82, "HELLO", 12);
			put_entry(image, d64_directory, 2, 0x81, "DATA", 3); // slot 1 is empty, and skipped

			const auto listing = list(image);
			tests.check(same(texts(listing), {"12  \"HELLO           \" PRG", "3   \"DATA            \" SEQ"}),
			            "listing: a D64's directory as the C64 lists it");
			tests.check(listing.kind == media_kind::disk && listing.columns == 26 && listing.width() == 208 &&
			                listing.height() == 16,
			            "listing: a disk's listing is eight pixels a character");

			const std::vector<uint8_t> codes = {0x31, 0x32, 0x20, 0x20, 0x22, 0x08, 0x05, 0x0C, 0x0C,
			                                    0x0F, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
			                                    0x20, 0x20, 0x20, 0x22, 0x20, 0x10, 0x12, 0x07};
			tests.check(listing.rows.size() == 2 && listing.rows[0].screen_codes == codes,
			            "listing: a row's screen codes are what the C64 draws");
			tests.check(listing.rows.size() == 2 && listing.rows[0].runs && !listing.rows[1].runs,
			            "listing: a disk's program runs and its data file does not");
		}

		{
			bytes image(d64_size, 0);
			link(image, d64_directory, 0, 0xFF);
			put_entry(image, d64_directory, 0, 0x82, "GAME", 40);
			put_entry(image, d64_directory, 1, 0x80, "\x60\x60\x60", 0); // directory art: graphics characters
			// A shifted space ends the name a drive compares, whatever follows it.
			put_entry(image, d64_directory, 2, 0x82, "TRICK\xA0,8,1", 2);

			const auto listing = list(image);
			tests.check(listing.rows.size() == 3 && listing.rows[0].name == bytes({'G', 'A', 'M', 'E'}) &&
			                listing.rows[0].file_type == 0x82 && listing.rows[1].name == bytes({0x60, 0x60, 0x60}) &&
			                listing.rows[1].file_type == 0x80 &&
			                listing.rows[2].name == bytes({'T', 'R', 'I', 'C', 'K'}),
			            "listing: each row gives the stored name and type a loader asks for");

			// A tape pads with spaces, which are not part of the name; a PRG has no name at all.
			const auto tape = list(make_t64("C64S tape image file", 1, 1, {{1, 0x82, 0x0801, 0x0900, "SHOOT"}}));
			tests.check(tape.rows.size() == 1 && tape.rows[0].name == bytes({'S', 'H', 'O', 'O', 'T'}),
			            "listing: a tape's names are without their padding spaces");
			const auto program = list({0x01, 0x08, 0x60});
			tests.check(program.rows.size() == 1 && program.rows[0].name.empty() && program.rows[0].file_type == 0x82,
			            "listing: a PRG is one unnamed program");
		}

		{
			bytes image(d64_size, 0);
			put_entry(image, d64_directory, 0, 0x80, "A", 1);
			put_entry(image, d64_directory, 1, 0x81, "B", 1);
			put_entry(image, d64_directory, 2, 0x82, "C", 1);
			put_entry(image, d64_directory, 3, 0x83, "D", 1);
			put_entry(image, d64_directory, 4, 0x84, "E", 1);
			put_entry(image, d64_directory, 5, 0xC2, "F", 1); // a locked PRG, which has no name here

			const auto listing = list(image);
			tests.check(same(texts(listing), {"1   \"A               \" DEL", "1   \"B               \" SEQ",
			                                  "1   \"C               \" PRG", "1   \"D               \" USR",
			                                  "1   \"E               \" REL", "1   \"F               \" "}) &&
			                listing.columns == 26,
			            "listing: each file type as the C64 names it");
			tests.check(listing.rows.size() == 6 && listing.rows[5].runs, "listing: a locked program still runs");
		}

		{
			// (18,1) leads to (18,4), which leads back: each sector is read once.
			bytes looped(d64_size, 0);
			link(looped, d64_directory, 18, 4);
			link(looped, 0x16900, 18, 1);
			put_entry(looped, d64_directory, 0, 0x82, "FIRST", 1);
			put_entry(looped, 0x16900, 0, 0x82, "SECOND", 2);
			tests.check(same(texts(list(looped)), {"1   \"FIRST           \" PRG", "2   \"SECOND          \" PRG"}),
			            "listing: a directory chain that loops is read once");

			// Track 40 sector 0 lies past a 35-track disk's end, but within a 40-track one.
			for (const auto size : {d64_size, size_t{196608}})
			{
				bytes image(size, 0);
				link(image, d64_directory, 40, 0);
				put_entry(image, d64_directory, 0, 0x82, "NEAR", 1);
				if (size > d64_size) put_entry(image, 0x2EF00, 0, 0x82, "FAR", 2);
				tests.check(texts(list(image)).size() == (size > d64_size ? 2u : 1u),
				            size > d64_size ? "listing: a 40-track disk's chain reaches track 40"
				                            : "listing: a 35-track disk's chain ends where it leaves the disk");
			}

			// A link to a sector its track does not have ends the chain there, as a drive's read would fail.
			bytes stray(d64_size, 0);
			link(stray, d64_directory, 18, 19); // track 18 has sectors 0-18
			put_entry(stray, d64_directory, 0, 0x82, "KEPT", 1);
			put_entry(stray, d64_directory + 256 * 18, 0, 0x82, "NOT READ", 1);
			tests.check(same(texts(list(stray)), {"1   \"KEPT            \" PRG"}),
			            "listing: a chain that strays off its track ends there");

			// The header's link is not followed: a drive starts the directory at track 18 sector 1.
			bytes misled(d64_size, 0);
			link(misled, d64_directory - 256, 18, 2);
			put_entry(misled, d64_directory, 0, 0x82, "FIRST", 1);
			put_entry(misled, d64_directory + 256, 0, 0x82, "ELSEWHERE", 1);
			tests.check(same(texts(list(misled)), {"1   \"FIRST           \" PRG"}),
			            "listing: a disk's directory starts at track 18 sector 1, wherever its header points");
		}

		{
			// A 1571's second side starts at track 36 and mirrors the first side's zones: track 53 sector 0,
			// where it keeps its second BAM, is 0x41000 into the image.
			bytes d71(d71_size, 0);
			link(d71, d64_directory, 53, 0);
			put_entry(d71, d64_directory, 0, 0x82, "SIDE ONE", 1);
			put_entry(d71, 0x41000, 0, 0x82, "SIDE TWO", 2);
			tests.check(same(texts(list(d71)), {"1   \"SIDE ONE        \" PRG", "2   \"SIDE TWO        \" PRG"}),
			            "listing: a D71's directory runs on to its second side");

			// A 1581 keeps its directory on track 40, and its block counts can run to four digits.
			bytes d81(d81_size, 0);
			put_entry(d81, d81_directory, 0, 0x82, "BIG FILE", 3000);
			const auto listing = list(d81);
			tests.check(same(texts(listing), {"3000 \"BIG FILE        \" PRG"}) && listing.columns == 27,
			            "listing: a D81's directory, on track 40");

			// The sizes with a byte of error information for each sector are disks too.
			auto all = true;
			for (const auto size : {size_t{175531}, size_t{196608}, size_t{197376}, size_t{351062}})
			{
				bytes image(size, 0);
				put_entry(image, d64_directory, 0, 0x82, "ERRORS", 5);
				all = same(texts(list(image)), {"5   \"ERRORS          \" PRG"}) && all;
			}
			tests.check(all, "listing: disks with error bytes and 40 tracks list too");
		}

		{
			// Seventy sectors of a 1581's tracks 40 and 41 chained in order: 560 entries.
			bytes d81(d81_size, 0);
			for (size_t s = 0; s < 70; ++s)
			{
				const auto sector = d81_directory + s * 256;
				const auto next = s + 4; // the sector after this one, counted from track 40 sector 0
				if (s + 1 < 70)
					link(d81, sector, static_cast<uint8_t>(40 + next / 40), static_cast<uint8_t>(next % 40));
				for (size_t slot = 0; slot < 8; ++slot) put_entry(d81, sector, slot, 0x82, "ENTRY", 1);
			}
			tests.check(list(d81).rows.size() == 512, "listing: at most 512 rows, however long the directory");
		}
	}

	void list_tapes(test_runner& tests)
	{
		const std::vector<t64_entry> entries = {
			{1, 0x82, 0x0801, 0x0801 + 1000, "GAME"},
			{0, 0x82, 0x0801, 0x0900, "FREE"},      // a free entry, skipped
			{1, 0x00, 0xC000, 0xC000 + 10, "TOOL"}, // no 1541 type: a PRG
			{1, 0x81, 0x1000, 0x0800, "NOTES"},     // ends before it starts: no data
		};

		const std::vector<std::string> all = {"4   \"GAME            \" PRG", "1   \"TOOL            \" PRG",
		                                      "1   \"NOTES           \" SEQ"};

		// The descriptions writers use differ, but all say "tape".
		auto every = true;
		for (const auto description : {"C64S tape image file", "C64 tape image file", "C64S tape file"})
			every = same(texts(list(make_t64(description, 30, 4, entries))), all) && every;
		tests.check(every, "listing: a T64's directory, whichever description its writer gave it");

		const auto tape = list(make_t64("C64S tape image file", 30, 4, entries));
		tests.check(tape.kind == media_kind::tape && tape.rows.size() == 3 && tape.rows[0].runs && tape.rows[1].runs &&
		                tape.rows[2].runs,
		            "listing: every file on a tape runs");

		// The entries used, but no more than there is room for; a room of 0 sets no limit.
		tests.check(same(texts(list(make_t64("C64S tape image file", 2, 4, entries))), {all[0]}),
		            "listing: a tape lists no more entries than it has room for");
		tests.check(same(texts(list(make_t64("C64S tape image file", 0, 4, entries))), all),
		            "listing: a tape with no room set lists every entry used");
		// Some archives leave the count used at 0, so the first entry is listed, as it is run.
		tests.check(same(texts(list(make_t64("C64S tape image file", 30, 0, entries))), {all[0]}),
		            "listing: a tape that says it uses none lists its first entry");

		// Entries claimed past the end of the file are not read.
		tests.check(same(texts(list(make_t64("C64S tape image file", 30, 10, entries))), all),
		            "listing: entries claimed past a tape's end are not read");

		// "C64" without "tape" is no tape, so it is taken for a program.
		tests.check(same(texts(list(make_t64("C64 cassette image", 30, 4, entries))), {"1   \"                \" PRG"}),
		            "listing: a C64 file that is no tape is a program");
	}

	void list_cartridges_and_programs(test_runner& tests)
	{
		{
			auto crt = crt_header("SUPER GAME");
			crt.raw("CHIP").be32(0x2010).be16(0).be16(0).be16(0x8000).be16(0x2000).zeros(0x2000);

			const auto listing = list(crt.b);
			tests.check(same(texts(listing), {"33  \"SUPER GAME                      \" CRT"}) &&
			                listing.columns == 42 && listing.kind == media_kind::cartridge &&
			                listing.rows[0].file_type == 0x99 && listing.rows[0].runs,
			            "listing: a CRT cartridge is listed once, by its name, and runs");

			// Cut inside its header, it is no cartridge, and is taken for a program.
			crt.b.resize(40);
			tests.check(same(texts(list(crt.b)), {"1   \"                \" PRG"}),
			            "listing: a cartridge cut inside its header is a program");
		}

		{
			builder p00;
			p00.raw(lit("C64File\0")).raw("HELLO").zeros(11).u8(0).u8(0).zeros(600);
			tests.check(same(texts(list(p00.b)), {"3   \"HELLO           \" PRG"}), "listing: a P00 is one program");

			// A P00 too short for its header lists nothing.
			p00.b.resize(20);
			tests.check(list_media(p00.b).error() == error::truncated,
			            "listing: a P00 cut inside its header is truncated");

			// A PRG has no name; its load address counts towards its blocks.
			tests.check(same(texts(list(bytes(1002, 0x11))), {"4   \"                \" PRG"}) &&
			                same(texts(list(bytes(65538, 0x11))), {"259 \"                \" PRG"}),
			            "listing: a PRG's load address counts towards its blocks");
			tests.check(list_media(bytes(65539, 0x11)).error() == error::unrecognised &&
			                list_media(bytes(1, 0x11)).error() == error::truncated &&
			                list_media(bytes{}).error() == error::empty,
			            "listing: too large for a program, too short for one, or nothing at all lists nothing");

			// A disk with nothing in its directory lists nothing.
			const auto blank = list_media(bytes(d64_size, 0));
			tests.check(blank && blank->rows.empty(), "listing: an empty disk lists no rows");

			// A SID tune is no listing.
			tests.check(list_media(builder().raw("PSID").zeros(200).b).error() == error::unrecognised,
			            "listing: a SID tune is not listed");
		}
	}

	void list_titles(test_runner& tests)
	{
		// A 1541 keeps its name at 0x90 of track 18 sector 0, padded with shifted spaces, and the C64 lists it above
		// the directory; a 1581 keeps it at 4 of track 40 sector 0.
		const auto named = [](const size_t size, const size_t at, const std::string_view name)
		{
			bytes image(size, 0);
			for (size_t i = 0; i < 16; ++i) image[at + i] = i < name.size() ? static_cast<uint8_t>(name[i]) : 0xA0;
			return image;
		};

		auto d64 = named(d64_size, d64_directory - 256 + 0x90, "GAMES DISK");
		put_entry(d64, d64_directory, 0, 0x82, "HELLO", 12);
		const auto disk = list(d64);
		tests.check(disk.title == "GAMES DISK" && same(texts(disk), {"12  \"HELLO           \" PRG"}),
		            "listing: a disk's name from its header");

		tests.check(list(named(d71_size, d64_directory - 256 + 0x90, "SIDES")).title == "SIDES" &&
		                list(named(d81_size, d81_directory - 3 * 256 + 4, "TOOLS")).title == "TOOLS",
		            "listing: a D71's and a D81's names from their headers");

		// Shifted letters are letters, as in the rows; graphics characters and the padding are not.
		tests.check(list(named(d64_size, d64_directory - 256 + 0x90, "\x60\xC4\xC5\xCD\xCF\x60")).title == "DEMO" &&
		                list(bytes(d64_size, 0)).title.empty(),
		            "listing: a title keeps letters and drops graphics and padding");

		// A tape's name follows its counts, to the end of its header.
		tests.check(list(make_t64("C64S tape image file", 1, 1, {{1, 0x82, 0x0801, 0x0900, "SHOOT"}})).title == "TAPE",
		            "listing: a tape's name from its header");

		tests.check(list(crt_header("SUPER GAME").b).title == "SUPER GAME", "listing: a cartridge's name");

		// A cartridge's header holds its name as ASCII, where a lower-case letter is a letter rather than a graphic.
		tests.check(list(crt_header("Super Game").b).title == "Super Game",
		            "listing: a cartridge's name in its own case");

		builder p00;
		p00.raw(lit("C64File\0")).raw("HELLO").zeros(11).u8(0).u8(0).zeros(600);
		tests.check(list(p00.b).title == "HELLO" && list(bytes(1002, 0x11)).title.empty(),
		            "listing: a P00's name, and none for a PRG");
	}

	void list_petscii(test_runner& tests)
	{
		const bytes name = {0x41, 0xC1, 0x61, 0xFF, 0x5B, 0x0D, 0xA0, 0x40,
		                    0x85, 0xB0, 0x31, 0x20, 0x5A, 0xDA, 0xDB, 0x1F};
		builder p00;
		p00.raw(lit("C64File\0")).raw(name).u8(0).u8(0);

		const auto listing = list(p00.b);
		if (listing.rows.size() != 1)
		{
			tests.check(false, "listing: a P00 with any name lists one row");
			return;
		}

		const auto& row = listing.rows[0];
		tests.check(row.text == "0   \"AA     @  1 ZZ  \" PRG" && row.text.size() == row.screen_codes.size(),
		            "listing: PETSCII names as text, a character for each screen code");

		// Shifted letters are letters as text, but graphics characters when drawn.
		const std::vector<uint8_t> name_codes(row.screen_codes.begin() + 5, row.screen_codes.begin() + 21);
		tests.check(name_codes == std::vector<uint8_t>({0x01, 0x41, 0x41, 0x5E, 0x1B, 0x20, 0x20, 0x00, 0x20, 0x70,
		                                                0x31, 0x20, 0x1A, 0x5A, 0x5B, 0x20}),
		            "listing: PETSCII names as screen codes");
	}

	void draw_listings(test_runner& tests)
	{
		bytes image(d64_size, 0);
		put_entry(image, d64_directory, 0, 0x82, "1", 1);
		put_entry(image, d64_directory, 1, 0xC2, "2\x60", 1); // three cells shorter: no type

		const auto listing = list(image);
		tests.check(listing.columns == 26 && listing.rows.size() == 2, "listing: drawn rows of 26 columns");

		constexpr uint32_t foreground = 0x5F53FE;
		constexpr uint32_t background = 0x211BAE;

		// Twelve pixels of padding after each row, which must not be touched.
		const size_t width = listing.width();
		const size_t stride = width + 12;
		std::vector<uint32_t> memory(stride * listing.height(), 0xABABABAB);
		tests.check(draw_listing(listing, memory, stride, foreground, background).has_value(),
		            "listing: drawn into pixels that hold it");

		const auto pixel = [&](const size_t x, const size_t y)
		{
			return memory[y * stride + x];
		};

		auto padding_kept = true;
		auto only_two_colours = true;
		auto fg_in_first_cell = 0;
		for (size_t y = 0; y < listing.height(); ++y)
		{
			for (size_t x = width; x < stride; ++x) padding_kept &= pixel(x, y) == 0xABABABAB;
			for (size_t x = 0; x < width; ++x)
			{
				const auto p = pixel(x, y);
				only_two_colours &= p == foreground || p == background;
				if (y < 8 && x < 8 && p == foreground) ++fg_in_first_cell;
			}
		}
		tests.check(padding_kept && only_two_colours, "listing: drawn in two colours, nothing written past its rows");

		// The first cell is '1': 0x18, 0x18, 0x38, 0x18, 0x18, 0x18, 0x7E, 0x00, the left-most pixel the
		// most significant bit.
		tests.check(fg_in_first_cell == 19 && pixel(3, 0) == foreground && pixel(4, 0) == foreground &&
		                pixel(2, 0) == background && pixel(5, 0) == background && pixel(1, 6) == foreground &&
		                pixel(7, 6) == background && pixel(0, 7) == background,
		            "listing: each character the C64's own glyph");

		// The second row's name holds a graphics character, drawn as the C64 draws it: $60 is screen code
		// $40, a horizontal bar across the middle of its cell.
		const auto rom = character_rom();
		auto graphic = true;
		for (size_t y = 0; y < 8; ++y)
			for (size_t x = 0; x < 8; ++x)
				graphic &= (pixel(6 * 8 + x, 8 + y) == foreground) == ((rom[0x40 * 8 + y] & (0x80 >> x)) != 0);
		tests.check(graphic && rom[0x40 * 8 + 3] != 0, "listing: a graphics character is drawn from the character ROM");

		// The second row's last three cells lie past its end: background.
		auto past_end_blank = true;
		for (size_t y = 8; y < 16; ++y)
			for (size_t x = 23 * 8; x < width; ++x) past_end_blank &= pixel(x, y) == background;
		tests.check(past_end_blank, "listing: past a row's end is background");

		// Too little memory, nothing drawn.
		std::vector<uint32_t> small(stride * listing.height() - 13, 0xABABABAB);
		tests.check(draw_listing(listing, small, stride, foreground, background).error() == error::too_small &&
		                std::ranges::all_of(small, [](const uint32_t p) { return p == 0xABABABAB; }),
		            "listing: too little memory is too small, and nothing is drawn");
	}
}

void run_listing_tests(test_runner& tests)
{
	list_disks(tests);
	list_tapes(tests);
	list_cartridges_and_programs(tests);
	list_titles(tests);
	list_petscii(tests);
	draw_listings(tests);
}
