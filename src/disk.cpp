// lib64 by Zac Walker
//
// C64 media as files (lib64/media.h): telling them apart, and reading a disk
// image's (.d64/.d71/.d81) or a tape archive's (.t64) directory and files from
// caller-provided bytes.

#include "lib64/media.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

using namespace lib64;

namespace
{
	// Track/sector pairs are indexed with a stride of 256 because sector bytes
	// read from an image are unconstrained, and a smaller stride lets distinct
	// pairs alias in the cycle detectors.
	constexpr size_t visit_stride = 256;
	constexpr size_t max_tracks = 80;

	size_t visit_index(const int track, const int sector)
	{
		return static_cast<size_t>(track) * visit_stride + static_cast<size_t>(sector);
	}

	struct disk_geometry
	{
		bool known = false;
		disk_format format = disk_format::d64;
		int tracks = 0;
		size_t data_size = 0;
		// Sectors preceding each 1-based track, so offsets are a table lookup.
		std::array<uint16_t, max_tracks + 1> sectors_before{};
	};

	int sectors_on_track(const disk_geometry& geometry, int track)
	{
		if (track < 1 || track > geometry.tracks) return 0;
		if (geometry.format == disk_format::d81) return 40;
		if (geometry.format == disk_format::d71 && track > 35) track -= 35;
		if (track <= 17) return 21;
		if (track <= 24) return 19;
		if (track <= 30) return 18;
		return 17;
	}

	// The format from the size alone, so only an exactly sized image is read.
	disk_geometry detect_geometry(const size_t size)
	{
		constexpr std::array<std::pair<size_t, int>, 6> d64_sizes = {{
			{174848, 35},
			{175531, 35},
			{196608, 40},
			{197376, 40},
			{205312, 42},
			{206114, 42},
		}};

		disk_geometry geometry;
		for (const auto& [image_size, tracks] : d64_sizes)
			if (size == image_size)
			{
				geometry = {true, disk_format::d64, tracks,
				            static_cast<size_t>(tracks == 35   ? 174848
				                                : tracks == 40 ? 196608
				                                               : 205312)};
				break;
			}

		if (!geometry.known)
		{
			if (size == 349696 || size == 351062) geometry = {true, disk_format::d71, 70, 349696};
			else if (size == 819200 || size == 822400) geometry = {true, disk_format::d81, 80, 819200};
			else return geometry;
		}

		uint16_t preceding = 0;
		for (auto track = 1; track <= geometry.tracks; ++track)
		{
			geometry.sectors_before[track] = preceding;
			preceding = static_cast<uint16_t>(preceding + sectors_on_track(geometry, track));
		}
		return geometry;
	}

	bool sector_offset(const disk_geometry& geometry, const int track, const int sector, size_t& result)
	{
		const auto sector_count = sectors_on_track(geometry, track);
		if (sector < 0 || sector >= sector_count) return false;

		result = (static_cast<size_t>(geometry.sectors_before[track]) + sector) * 256;
		return result + 256 <= geometry.data_size;
	}

	// Where the header the C64 lists above the directory sits - the disk's name,
	// its ID and its BAM - and where the directory itself starts. A drive goes to
	// that first sector whatever the header's link says.
	struct directory_start
	{
		int header_track;
		int first_track;
		int first_sector;
	};

	directory_start directory_of(const disk_geometry& geometry)
	{
		if (geometry.format == disk_format::d81) return {40, 40, 3};
		return {18, 18, 1};
	}

	// Calls visit with each 32-byte directory slot, the two link bytes leading
	// the first slot of a sector included, in the order a drive reads them. A
	// chain that loops or leaves the disk ends there, keeping what came before.
	template <class Visit> void walk_directory(const disk_geometry& geometry, const uint8_t* data, Visit&& visit)
	{
		const auto start = directory_of(geometry);
		int track = start.first_track;
		int sector = start.first_sector;
		std::vector<bool> visited(static_cast<size_t>(geometry.tracks + 1) * visit_stride);

		while (track != 0)
		{
			const auto index = visit_index(track, sector);
			if (index >= visited.size() || visited[index]) break;
			visited[index] = true;

			size_t offset = 0;
			if (!sector_offset(geometry, track, sector, offset)) break;
			for (auto slot = 0; slot < 8; ++slot) visit(data + offset + slot * 32);

			track = data[offset];
			sector = data[offset + 1];
		}
	}

	// A name's bytes up to the padding CBM DOS writes after it: $A0, and for a
	// tape archive's names spaces too.
	std::vector<uint8_t> unpadded_name(const uint8_t* data, const size_t length, const bool spaces_pad = false)
	{
		size_t end = 0;
		while (end < length && data[end] != 0xA0 && data[end] != 0) ++end;
		if (spaces_pad)
			while (end > 0 && data[end - 1] == 0x20) --end;
		return {data, data + end};
	}

	// PETSCII as printable ASCII for display, stopping at a NUL or the $A0
	// shifted-space padding CBM DOS writes, and trimming trailing spaces.
	std::string petscii_to_ascii(const uint8_t* data, const size_t length)
	{
		std::string result;
		result.reserve(length);
		for (size_t index = 0; index < length; ++index)
		{
			auto value = data[index];
			if (value == 0 || value == 0xa0) break;
			if (value >= 0xc1 && value <= 0xda) value &= 0x7f;
			result.push_back(value >= 0x20 && value <= 0x7e ? static_cast<char>(value) : '?');
		}
		while (!result.empty() && result.back() == ' ') result.pop_back();
		return result;
	}

	template <size_t N> std::array<uint8_t, N> field(const uint8_t* data)
	{
		std::array<uint8_t, N> result{};
		std::copy_n(data, N, result.begin());
		return result;
	}

	// CBM DOS pattern matching over PETSCII bytes: '?' matches any single
	// character and '*' the rest of the name, so "A*" and "A?C*" behave as a real
	// drive would.
	bool name_matches(const std::span<const uint8_t> pattern, const std::vector<uint8_t>& name)
	{
		size_t p = 0, n = 0;
		for (; p < pattern.size(); ++p, ++n)
		{
			if (pattern[p] == '*') return true;
			if (n >= name.size()) return false;
			if (pattern[p] != '?' && pattern[p] != name[n]) return false;
		}
		return n == name.size();
	}

	// The file a name picks. As a pattern, "*" or nothing is the first program,
	// else the first entry the pattern matches. As an entry's name, the first
	// entry stored under exactly those bytes, '*' and '?' included.
	template <class Entry, class Name, class Program>
	const Entry* choose_file(const std::vector<Entry>& files, const std::span<const uint8_t> name,
	                         const name_match match, Name name_of, Program is_program)
	{
		if (match == name_match::exact)
		{
			for (const auto& file : files)
				if (std::ranges::equal(name_of(file), name)) return &file;
			return nullptr;
		}
		if (name.empty() || (name.size() == 1 && name[0] == '*'))
		{
			for (const auto& file : files)
				if (is_program(file)) return &file;
			return files.empty() ? nullptr : &files.front();
		}
		for (const auto& file : files)
			if (name_matches(name, name_of(file))) return &file;
		return nullptr;
	}

	// A T64 begins with a 64-byte header - a 32-byte description starting "C64",
	// the version, the directory's capacity and the entries used, and the tape's
	// name - then 32-byte entries: the entry type, the 1541 file type, the start
	// and end addresses, the data's offset and a 16-byte name at 16. Writers word
	// the description differently - "C64 tape image file", "C64S tape image file",
	// "C64S tape file" - but every one says "tape".
	constexpr size_t tape_header_size = 64;
	constexpr size_t tape_entry_size = 32;

	bool is_tape(const std::span<const uint8_t> file)
	{
		if (file.size() <= 32 || std::memcmp(file.data(), "C64", 3) != 0) return false;
		const std::string_view description(reinterpret_cast<const char*>(file.data()), 32);
		return description.find("tape") != std::string_view::npos;
	}

	bool has_prefix(const std::span<const uint8_t> file, const std::string_view prefix)
	{
		return file.size() >= prefix.size() && std::memcmp(file.data(), prefix.data(), prefix.size()) == 0;
	}
}

media_kind lib64::identify(const std::span<const uint8_t> file) noexcept
{
	if (file.empty()) return media_kind::unknown;
	if (file.size() >= 8 && has_prefix(file, "C64File")) return media_kind::program;
	if (is_tape(file)) return media_kind::tape;
	if (file.size() >= 64 && has_prefix(file, "C64 CARTRIDGE   ")) return media_kind::cartridge;
	if (detect_geometry(file.size()).known) return media_kind::disk;
	if (has_prefix(file, "PSID") || has_prefix(file, "RSID")) return media_kind::sid;
	// A PRG cannot be larger than a C64's memory and its load address.
	if (file.size() <= 65538) return media_kind::program;
	return media_kind::unknown;
}

const char* disk_entry::type_name() const noexcept
{
	constexpr std::array names = {"DEL", "SEQ", "PRG", "USR", "REL", "CBM", "DIR", "???"};
	return names[type & 0x07];
}

std::vector<uint8_t> lib64::to_petscii(const std::string_view text)
{
	std::vector<uint8_t> result(text.begin(), text.end());
	for (auto& c : result)
		if (c >= 'a' && c <= 'z') c = static_cast<uint8_t>(c - 'a' + 'A');
	return result;
}

result<disk_directory> lib64::read_disk_directory(const std::span<const uint8_t> image)
{
	if (image.empty()) return error::empty;
	const auto geometry = detect_geometry(image.size());
	if (!geometry.known) return error::unrecognised;

	const auto* const data = image.data();
	size_t header_offset = 0;
	if (!sector_offset(geometry, directory_of(geometry).header_track, 0, header_offset)) return error::malformed;

	const auto name_offset = geometry.format == disk_format::d81 ? 0x04 : 0x90;
	const auto id_offset = geometry.format == disk_format::d81 ? 0x16 : 0xa2;

	disk_directory result;
	result.format = geometry.format;
	result.padded_name = field<16>(data + header_offset + name_offset);
	result.name = petscii_to_ascii(data + header_offset + name_offset, 16);
	result.id = petscii_to_ascii(data + header_offset + id_offset, 2);

	// Free sectors per track live in the BAM: one entry per track whose first
	// byte is the count. The directory track itself is never counted.
	uint16_t free_blocks = 0;
	if (geometry.format == disk_format::d81)
	{
		// D81 keeps two BAM sectors (tracks 1-40 and 41-80) at 40/1 and 40/2.
		for (auto half = 0; half < 2; ++half)
		{
			size_t bam_offset = 0;
			if (!sector_offset(geometry, 40, half + 1, bam_offset)) continue;
			for (auto track = 1; track <= 40; ++track)
				if (half * 40 + track != 40) free_blocks += data[bam_offset + 0x10 + (track - 1) * 6];
		}
	}
	else
	{
		for (auto track = 1; track <= 35; ++track)
			if (track != 18) free_blocks += data[header_offset + 0x04 + (track - 1) * 4];

		if (geometry.format == disk_format::d71)
			for (auto track = 36; track <= 70; ++track)
				if (track != 53) free_blocks += data[header_offset + 0xDD + (track - 36)];
	}
	result.free_blocks = free_blocks;

	walk_directory(geometry, data, [&](const uint8_t* slot)
	{
		const auto* const entry = slot + 2;
		// A scratched entry's type byte is 0; a DEL file is $80, and a drive lists it.
		if (entry[0] == 0) return;

		disk_entry file;
		file.name = unpadded_name(entry + 3, 16);
		file.filename = petscii_to_ascii(file.name.data(), file.name.size());
		file.padded_name = field<16>(entry + 3);
		file.type = entry[0];
		file.blocks = static_cast<uint16_t>(entry[28] | entry[29] << 8);
		result.entries.push_back(std::move(file));
	});

	return result;
}

result<std::vector<uint8_t>> lib64::read_disk_file(const std::span<const uint8_t> image,
                                                   const std::span<const uint8_t> name, const name_match match)
{
	if (image.empty()) return error::empty;
	const auto geometry = detect_geometry(image.size());
	if (!geometry.known) return error::unrecognised;

	// Each file's name and the location of its first data block.
	struct file_ref
	{
		uint8_t type = 0;
		int track = 0;
		int sector = 0;
		std::vector<uint8_t> name;
	};

	const auto* const data = image.data();
	std::vector<file_ref> files;
	walk_directory(geometry, data, [&](const uint8_t* slot)
	{
		const auto* const entry = slot + 2;
		if ((entry[0] & 0x07) == 0) return; // DEL / empty slot
		if (entry[1] == 0) return;          // no first data block
		files.push_back({entry[0], entry[1], entry[2], unpadded_name(entry + 3, 16)});
	});

	const auto* const chosen = choose_file(files, name, match, [](const file_ref& f) -> const std::vector<uint8_t>&
	{ return f.name; }, [](const file_ref& f) { return (f.type & 0x07) == 2; });
	if (!chosen) return error::not_found;

	// Follow the file's sector chain.
	std::vector<uint8_t> result;
	int track = chosen->track;
	int sector = chosen->sector;
	std::vector<bool> seen(static_cast<size_t>(geometry.tracks + 1) * visit_stride);
	while (track != 0)
	{
		const auto seen_index = visit_index(track, sector);
		if (seen_index >= seen.size() || seen[seen_index]) break;
		seen[seen_index] = true;

		size_t offset = 0;
		if (!sector_offset(geometry, track, sector, offset)) break;
		const int next_track = data[offset];
		const int next_sector = data[offset + 1];

		if (next_track == 0)
		{
			// Last block: next_sector is the index of the last used byte. A value of
			// 1 is a legitimate empty final block (the file ended on a block
			// boundary); only 0 is corrupt, and either way keep what we already have.
			for (int i = 2; i <= next_sector && offset + i < geometry.data_size; ++i)
				result.push_back(data[offset + i]);
			break;
		}

		for (int i = 2; i < 256 && offset + i < geometry.data_size; ++i) result.push_back(data[offset + i]);
		track = next_track;
		sector = next_sector;
	}

	if (result.empty()) return error::malformed;
	return result;
}

result<tape_directory> lib64::read_tape_directory(const std::span<const uint8_t> tape)
{
	if (tape.empty()) return error::empty;
	if (!is_tape(tape)) return error::unrecognised;
	if (tape.size() < tape_header_size) return error::truncated;

	const auto* const data = tape.data();
	const auto size = tape.size();

	tape_directory result;
	result.padded_name = field<24>(data + 40);
	const auto tape_name = unpadded_name(data + 40, 24, true);
	result.name = petscii_to_ascii(tape_name.data(), tape_name.size());

	// The entries used, but no more than the directory has room for; a room of 0
	// sets no limit, and some archives leave the count used at 0.
	const size_t room = static_cast<size_t>(data[34] | data[35] << 8);
	const size_t used = static_cast<size_t>(data[36] | data[37] << 8);
	size_t count = room == 0 || room > used ? used : room;
	if (count == 0) count = 1;
	count = std::min(count, (size - tape_header_size) / tape_entry_size);

	for (size_t i = 0; i < count; ++i)
	{
		const auto* const entry = data + tape_header_size + i * tape_entry_size;
		if (entry[0] == 0) continue; // a free slot

		tape_entry file;
		file.name = unpadded_name(entry + 16, 16, true);
		file.filename = petscii_to_ascii(file.name.data(), file.name.size());
		file.padded_name = field<16>(entry + 16);
		file.type = entry[1] != 0 ? entry[1] : 0x82;
		file.start_address = static_cast<uint16_t>(entry[2] | entry[3] << 8);
		file.end_address = static_cast<uint16_t>(entry[4] | entry[5] << 8);
		file.offset = static_cast<size_t>(entry[8]) | static_cast<size_t>(entry[9]) << 8 |
		              static_cast<size_t>(entry[10]) << 16 | static_cast<size_t>(entry[11]) << 24;

		// Many archives carry a wrong end address, so a file is cut to what the
		// archive actually holds.
		if (file.offset < size)
		{
			const size_t available = size - file.offset;
			file.length = file.end_address > file.start_address ? file.end_address - file.start_address : available;
			file.length = std::min(file.length, available);
		}
		result.entries.push_back(std::move(file));
	}

	// A file never runs into the one stored after it.
	for (auto& file : result.entries)
		for (const auto& other : result.entries)
			if (other.offset > file.offset && other.offset - file.offset < file.length)
				file.length = other.offset - file.offset;

	return result;
}

result<std::vector<uint8_t>> lib64::read_tape_file(const std::span<const uint8_t> tape,
                                                   const std::span<const uint8_t> name, const name_match match)
{
	auto directory = read_tape_directory(tape);
	if (!directory) return directory.error();

	// Only a file the archive holds data for can be read.
	auto& entries = directory->entries;
	std::erase_if(entries, [](const tape_entry& file) { return file.length == 0; });

	const auto* const chosen = choose_file(entries, name, match, [](const tape_entry& f) -> const std::vector<uint8_t>&
	{ return f.name; }, [](const tape_entry&) { return true; });
	if (!chosen) return error::not_found;

	std::vector<uint8_t> result(chosen->length + 2);
	result[0] = static_cast<uint8_t>(chosen->start_address & 0xFF);
	result[1] = static_cast<uint8_t>(chosen->start_address >> 8);
	std::copy_n(tape.data() + chosen->offset, chosen->length, result.begin() + 2);
	return result;
}
