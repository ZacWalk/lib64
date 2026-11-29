#pragma once

// lib64 by Zac Walker
//
// The Commodore 64's media as files: telling a disk, tape, cartridge, program
// or SID tune apart, and reading a disk's or a tape's directory and files.
//
// Every call takes the caller's bytes and keeps nothing of them, and every read
// stays inside them, however the image is damaged.

#include "lib64/result.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lib64
{
	// What a file holds, to the C64.
	enum class media_kind : std::uint8_t
	{
		unknown,
		disk,      // a D64, D71 or D81 disk image, known by its size
		tape,      // a T64 tape archive: "C64" and, in its description, "tape"
		cartridge, // a CRT cartridge: "C64 CARTRIDGE   "
		program,   // a P00 ("C64File") or a PRG: a load address and the program
		sid,       // a PSID or RSID tune
	};

	// Tells a file apart: a P00, a tape and a cartridge by their signatures, in
	// that order, a disk by its size and a SID tune by its signature. Anything
	// else of at most 65,538 bytes - a C64's memory and a load address - is taken
	// for a PRG, which has no signature. Says nothing of whether the file is whole.
	media_kind identify(std::span<const std::uint8_t> file) noexcept;

	enum class disk_format : std::uint8_t
	{
		d64, // a 1541's: 35, 40 or 42 tracks, with or without error bytes
		d71, // a 1571's: 70 tracks, both sides of the disk
		d81, // a 1581's: 80 tracks of 40 sectors
	};

	// One entry of a disk's directory.
	struct disk_entry
	{
		std::string filename;                       // the name in printable ASCII, for display
		std::vector<std::uint8_t> name;             // its PETSCII bytes up to their $A0 padding: what LOAD compares
		std::array<std::uint8_t, 16> padded_name{}; // all sixteen bytes as stored, padding included
		std::uint8_t type = 0; // as stored: the file type in bits 0-2, locked in bit 6, closed in bit 7
		std::uint16_t blocks = 0;

		bool closed() const noexcept { return (type & 0x80) != 0; }
		bool locked() const noexcept { return (type & 0x40) != 0; }
		// DEL, SEQ, PRG, USR, REL, CBM, DIR or ???, by the file type.
		const char* type_name() const noexcept;
	};

	struct disk_directory
	{
		disk_format format = disk_format::d64;
		std::string name; // the disk's name in printable ASCII
		std::string id;
		std::array<std::uint8_t, 16> padded_name{}; // the name as the header stores it
		std::uint16_t free_blocks = 0;
		// Every entry a drive lists, DEL entries included, in order, from the
		// directory's first sector - track 18 sector 1, or a 1581's track 40
		// sector 3 - wherever the header points, as a drive reads it. A chain that
		// loops or leaves the disk ends there, keeping the entries before it.
		std::vector<disk_entry> entries;
	};

	// Reads a disk's directory. Unrecognised unless the size is one a disk image
	// has: only an exactly sized image is read.
	result<disk_directory> read_disk_directory(std::span<const std::uint8_t> image);

	// How a name picks a file.
	enum class name_match : std::uint8_t
	{
		// As LOAD takes a name: '*' matches the rest of a name and '?' any one
		// character, and an empty name or "*" is the first program.
		pattern,
		// As the directory stores a name: '*' and '?' are themselves. Of two
		// entries stored under one name, the first.
		exact,
	};

	// A file from a disk in PRG form - a little-endian load address, then the
	// program - by following its chain of sectors, ready for machine::load_prg.
	// The name is PETSCII, compared byte for byte; to_petscii makes one of typed
	// text. Not found when no entry matches, malformed when the entry's chain
	// holds no data.
	result<std::vector<std::uint8_t>> read_disk_file(std::span<const std::uint8_t> image,
	                                                 std::span<const std::uint8_t> name = {},
	                                                 name_match match = name_match::pattern);

	// A file in a T64 tape archive.
	struct tape_entry
	{
		std::string filename;                       // the name in printable ASCII, for display
		std::vector<std::uint8_t> name;             // its PETSCII bytes without their space or $A0 padding
		std::array<std::uint8_t, 16> padded_name{}; // all sixteen bytes as stored, padding included
		std::uint8_t type = 0x82;                   // the 1541 file type it states; a program when it states none
		std::uint16_t start_address = 0;
		std::uint16_t end_address = 0; // as the archive states it, which is often wrong
		std::size_t offset = 0;        // of its data in the archive
		// The data the archive holds for it: up to the end address, the next file's
		// data or the archive's end, whichever comes first; 0 for data outside it.
		std::size_t length = 0;
	};

	struct tape_directory
	{
		std::string name;                           // the tape's name in printable ASCII
		std::array<std::uint8_t, 24> padded_name{}; // as the header stores it
		// The entries in use, no more than the directory has room for, or the first
		// when it says it uses none, as many archives do.
		std::vector<tape_entry> entries;
	};

	// Reads a T64's directory: unrecognised without its signature, truncated when
	// cut short of its 64-byte header.
	result<tape_directory> read_tape_directory(std::span<const std::uint8_t> tape);

	// A file from a tape in PRG form, chosen by name as read_disk_file chooses one
	// among the entries whose data the archive holds. Not found when none of them
	// matches.
	result<std::vector<std::uint8_t>> read_tape_file(std::span<const std::uint8_t> tape,
	                                                 std::span<const std::uint8_t> name = {},
	                                                 name_match match = name_match::pattern);

	// Typed text as the PETSCII a C64 compares: ASCII, with lower case taken as the
	// upper case a C64 types.
	std::vector<std::uint8_t> to_petscii(std::string_view text);
}
