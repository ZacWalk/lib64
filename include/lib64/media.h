#ifndef LIB64_MEDIA_H
#define LIB64_MEDIA_H

/* lib64 by Zac Walker
 *
 * The Commodore 64's media as files: telling a disk, tape, cartridge, program or SID tune apart, and reading a disk's or a
 * tape's directory and files.
 *
 * A directory is a packed result (dd.h): made into the caller's dd_pack - its buffer first, then its allocator - and
 * returned const, freed with dd_block_free when the pack says it was allocated. The bytes of a file are written into a
 * slice the caller passes, after a size query. Every call reads the caller's bytes in place and keeps nothing of them,
 * and every read stays inside them, however the image is damaged. None needs scratch memory.
 */

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* The magic numbers and layout versions of the packed results in this header (dd_block). */
enum
{
	C64_DISK_DIRECTORY_MAGIC = 0x43363402,
	C64_DISK_DIRECTORY_VERSION = 2,
	C64_TAPE_DIRECTORY_MAGIC = 0x43363403,
	C64_TAPE_DIRECTORY_VERSION = 2
};

/* What a file holds, to the C64. */
typedef enum c64_media_kind
{
	C64_MEDIA_UNKNOWN,
	C64_MEDIA_DISK,      /* a D64, D71 or D81 disk image, known by its size */
	C64_MEDIA_TAPE,      /* a T64 tape archive: "C64" and, in its description, "tape" */
	C64_MEDIA_CARTRIDGE, /* a CRT cartridge: "C64 CARTRIDGE   " */
	C64_MEDIA_PROGRAM,   /* a P00 ("C64File") or a PRG: a load address and the program */
	C64_MEDIA_SID,       /* a PSID or RSID tune */
	C64_MEDIA_G64,       /* a disk as the bits on its tracks: "GCR-1541"; c64_unpack_disk makes a D64 of it */
	C64_MEDIA_LYNX,      /* a Lynx archive (.lnx) of files, which c64_unpack_disk puts on a disk */
	C64_MEDIA_ZIPCODE,   /* one of the four parts of a Zipcode disk ("1!name" to "4!name"), for c64_unpack_disk */
	C64_MEDIA_TAP        /* a tape as the pulses on it: "C64-TAPE-RAW" */
} c64_media_kind;

/* Tells a file apart: a P00, a T64, a cartridge, a TAP and a G64 by their signatures, in that order, a disk by its size, a
   SID tune by its signature, a Lynx archive by its header and a Zipcode part by reading it whole. Anything else of at most
   65,538 bytes - a C64's memory and a load address - is taken for a PRG, which has no signature. Says nothing of whether
   the file is whole. */
c64_media_kind c64_identify(dd_view_u8 file);

/* The files c64_unpack_disk makes one disk of: a G64 or a Lynx archive alone, or the four parts of a Zipcode disk in any
   order. */
typedef struct c64_disk_parts
{
	const dd_view_u8* p;
	size_t len;
} c64_disk_parts;

/* Makes the disk image that packed parts hold, which every call here and the machine take as a disk, in out, and sets
   *written to its size. c64_unpacked_disk_size gives the size out must hold: DD_TOO_SMALL, writing nothing, when it does
   not. After any other failure what out holds is unspecified.

   A G64 becomes a 42-track D64: a sector that cannot be read is zeros, as one a copy protection made unreadable is, and
   DD_MALFORMED says that not even the directory's first can be. The four parts of a Zipcode disk become a 35-track D64;
   DD_TRUNCATED when one is missing. A Lynx archive's files go on a D64, or a D81 when they do not fit; a file cut short
   keeps what there is of it, DD_TRUNCATED when there is none of any, and DD_TOO_LARGE when they fit neither.
   DD_UNSUPPORTED for anything else. */
dd_status c64_unpacked_disk_size(c64_disk_parts parts, size_t* size);
dd_status c64_unpack_disk(c64_disk_parts parts, dd_slice_u8 out, size_t* written);

/* Validates a PRG or P00 and returns the raw PRG (load address followed by data) and, for a P00, its 16-byte
   PETSCII name. Both borrow file; a raw PRG has an empty name. Leaves both outputs unchanged on failure. */
dd_status c64_read_program(dd_view_u8 file, dd_view_u8* program, dd_view_u8* name);

typedef enum c64_disk_format
{
	C64_DISK_D64, /* a 1541's: 35, 40 or 42 tracks, with or without error bytes */
	C64_DISK_D71, /* a 1571's: 70 tracks, both sides of the disk */
	C64_DISK_D81  /* a 1581's: 80 tracks of 40 sectors */
} c64_disk_format;

/* One entry of a disk's directory. Its texts lie in the directory's block: read them with dd_block_string and
   dd_block_bytes against &directory->block. */
typedef struct c64_disk_entry
{
	dd_ref filename; /* the name in printable ASCII, for display */
	dd_ref name;     /* its PETSCII bytes up to their $A0 padding: what LOAD compares */
	uint16_t blocks;
	uint8_t type;            /* as stored: the file type in bits 0-2, locked in bit 6, closed in bit 7 */
	uint8_t pad;             /* zero */
	uint8_t padded_name[16]; /* all sixteen bytes as stored, padding included */
} c64_disk_entry;

typedef struct c64_disk_entry_list
{
	const c64_disk_entry* p;
	size_t len;
} c64_disk_entry_list;

/* A disk's directory, from c64_read_disk_directory. */
typedef struct c64_disk_directory
{
	dd_block block;
	dd_ref name;     /* the disk's name in printable ASCII */
	dd_ref id;       /* its ID */
	dd_span entries; /* c64_disk_entry records */
	uint32_t format; /* a c64_disk_format */
	uint16_t free_blocks;
	uint8_t padded_name[16]; /* the name as the header stores it */
	uint8_t pad[2];          /* zero */
} c64_disk_directory;

/* Every entry a drive lists, DEL entries included, in order, from the directory's first sector - track 18 sector 1, or a
   1581's track 40 sector 3 - wherever the header points, as a drive reads it. A chain that loops or leaves the disk ends
   there, keeping the entries before it. The list lies in the directory's block. */
c64_disk_entry_list c64_disk_directory_entries(const c64_disk_directory* directory);

bool c64_disk_entry_closed(const c64_disk_entry* entry);
bool c64_disk_entry_locked(const c64_disk_entry* entry);
/* DEL, SEQ, PRG, USR, REL, CBM, DIR or ???, by the file type: static text. */
dd_string c64_disk_entry_type_name(const c64_disk_entry* entry);

/* Reads a disk's directory into pack, and the result to *out: DD_UNSUPPORTED unless the image's size is one a disk image
   has - only an exactly sized image is read - and DD_TRUNCATED for none at all; DD_TOO_SMALL or DD_NO_MEMORY as dd_pack
   says. */
dd_status c64_read_disk_directory(dd_view_u8 image, dd_pack* pack, const c64_disk_directory** out);

/* How a name picks a file. */
typedef enum c64_name_match
{
	/* As LOAD takes a name: '*' matches the rest of a name and '?' any one character, and an empty name or "*" is the
	   first program. */
	C64_MATCH_PATTERN,
	/* As the directory stores a name: '*' and '?' are themselves. Of two entries stored under one name, the first. */
	C64_MATCH_EXACT
} c64_name_match;

/* The size of a file from a disk in PRG form - a little-endian load address, then the program - found by following its
   chain of sectors, as c64_read_disk_file gives it. The name is PETSCII, compared byte for byte; c64_to_petscii makes one
   of typed text. DD_NOT_FOUND when no entry matches, DD_MALFORMED when the entry's chain holds no data. */
dd_status c64_disk_file_size(dd_view_u8 image, dd_view_u8 name, c64_name_match match, size_t* size);
/* The same file, written into out, which must hold at least the size c64_disk_file_size gives, and the bytes written to
 *written: DD_TOO_SMALL, writing nothing, when out is shorter. */
dd_status c64_read_disk_file(dd_view_u8 image, dd_view_u8 name, c64_name_match match, dd_slice_u8 out, size_t* written);

/* A file in a T64 tape archive. Its texts lie in the directory's block, as a disk entry's do. */
typedef struct c64_tape_entry
{
	dd_ref filename; /* the name in printable ASCII, for display */
	dd_ref name;     /* its PETSCII bytes without their space or $A0 padding */
	uint32_t offset; /* of its data in the archive */
	/* The data the archive holds for it: up to the end address, the next file's data or the archive's end, whichever comes
	   first; 0 for data outside it. */
	uint32_t length;
	uint16_t start_address;
	uint16_t end_address;    /* as the archive states it, which is often wrong */
	uint8_t type;            /* the 1541 file type it states; a program when it states none */
	uint8_t pad[3];          /* zero */
	uint8_t padded_name[16]; /* all sixteen bytes as stored, padding included */
} c64_tape_entry;

typedef struct c64_tape_entry_list
{
	const c64_tape_entry* p;
	size_t len;
} c64_tape_entry_list;

/* A tape's directory, from c64_read_tape_directory. */
typedef struct c64_tape_directory
{
	dd_block block;
	dd_ref name; /* the tape's name in printable ASCII */
	/* c64_tape_entry records: the entries in use, no more than the directory has room for, or the first when it says it
	   uses none, as many archives do */
	dd_span entries;
	uint8_t padded_name[24]; /* as the header stores it */
} c64_tape_directory;

c64_tape_entry_list c64_tape_directory_entries(const c64_tape_directory* directory);

/* Reads a T64's directory into pack, and the result to *out: DD_UNSUPPORTED without its signature, DD_TRUNCATED when cut
   short of its 64-byte header. */
dd_status c64_read_tape_directory(dd_view_u8 tape, dd_pack* pack, const c64_tape_directory** out);

/* The size of a file from a tape, chosen by name as c64_disk_file_size chooses one among the entries whose data the
   archive holds, and the same file written into out as c64_read_disk_file writes one. DD_NOT_FOUND when none matches. */
dd_status c64_tape_file_size(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, size_t* size);
dd_status c64_read_tape_file(dd_view_u8 tape, dd_view_u8 name, c64_name_match match, dd_slice_u8 out, size_t* written);

/* Typed text as the PETSCII a C64 compares: ASCII, with lower case taken as the upper case a C64 types. The text's length
   is the size written, to *written, which out must hold: DD_TOO_SMALL, writing nothing, when it does not. */
dd_status c64_to_petscii(dd_string text, dd_slice_u8 out, size_t* written);

#ifdef __cplusplus
}
#endif

#endif
