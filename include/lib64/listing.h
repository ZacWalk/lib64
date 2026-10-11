#ifndef LIB64_LISTING_H
#define LIB64_LISTING_H

/* lib64 by Zac Walker
 *
 * A Commodore 64 disk, tape, cartridge or program listed as the C64 lists a disk's directory, with the name the image
 * gives itself, and the listing drawn in the C64's own characters.
 *
 * A listing is a packed result (dd.h): made into the caller's dd_pack, returned const, and freed with dd_block_free when
 * the pack says it was allocated. Its rows and their text are read through the accessors below, and live in its block.
 */

#include "dd.h"
#include "lib64/media.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* The magic number and layout version of a packed listing (dd_block). */
	C64_LISTING_MAGIC = 0x43363401,
	C64_LISTING_VERSION = 2,
	/* The most rows a listing holds, however long a damaged directory runs: 4,096 pixels drawn. */
	C64_LISTING_MAX_ROWS = 512
};

/* One row of a listing: a file's size in blocks, its name in quotes and its type. Its texts lie in the listing's block. */
typedef struct c64_listing_row
{
	/* The row as plain text, a character for each screen code: PETSCII's letters, shifted ones too, digits and
	   punctuation as ASCII, and its graphics and control characters as spaces, so the text lines up with what is drawn. */
	dd_ref text;
	/* The row as the C64 draws it: a screen code for each character. */
	dd_ref screen_codes;
	/* The file's name as the image stores it, what autostart takes to start exactly this file: its PETSCII bytes up to the
	   first $A0 or NUL, and for a tape without the spaces it is padded with; empty for a PRG, which has no name,
	   and a TAP, which starts whole. */
	dd_ref name;
	/* The directory's type byte for a disk, tape or P00 ($82 a program, $80 a DEL entry), $99 for a cartridge and
	   $98 for a TAP. */
	uint8_t file_type;
	/* 1 when autostart starts what the row names: a program on a disk, any file on a T64, the cartridge, the TAP or the
	   program file. */
	uint8_t runs;
	uint8_t pad[2]; /* zero */
} c64_listing_row;

typedef struct c64_listing_row_list
{
	const c64_listing_row* p;
	size_t len;
} c64_listing_row_list;

/* A listing, from c64_list_media. */
typedef struct c64_listing
{
	dd_block block;
	/* The name the image gives itself, as plain text the way a row's is, without the padding around it: a disk's from its
	   header, which the C64 lists above the directory; a tape's from its header; a cartridge's, which its header holds as
	   ASCII, in its own case; a P00's. Empty for a PRG, which has no name, and for an image that names itself nothing. */
	dd_ref title;
	dd_span rows;     /* c64_listing_row records: one for each file, in the order the image holds them */
	uint32_t columns; /* the longest row's length in characters */
	uint32_t kind;    /* a c64_media_kind */
} c64_listing;

c64_media_kind c64_listing_kind(const c64_listing* listing);
dd_string c64_listing_title(const c64_listing* listing);
c64_listing_row_list c64_listing_rows(const c64_listing* listing);
dd_string c64_listing_row_text(const c64_listing* listing, const c64_listing_row* row);
dd_view_u8 c64_listing_row_screen_codes(const c64_listing* listing, const c64_listing_row* row);
dd_view_u8 c64_listing_row_name(const c64_listing* listing, const c64_listing_row* row);

/* The size c64_draw_listing draws a listing at: eight pixels square for each character. */
uint32_t c64_listing_width(const c64_listing* listing);
uint32_t c64_listing_height(const c64_listing* listing);

/* Lists a disk's directory, a tape's, a cartridge as one row by its name, a TAP as one by the first
   file the KERNAL finds on it, or a P00 or PRG as one program, told apart as c64_identify tells them, into pack, and the
   result to *out. scratch holds the call's drafts, and is restored before it returns. DD_UNSUPPORTED for a SID tune,
   anything c64_identify does not know, and what c64_unpack_disk must make a disk of first; DD_TRUNCATED for nothing at
   all and for a P00, a cartridge or a tape cut short of its header, DD_NO_MEMORY when scratch refuses. A disk or tape
   whose directory holds nothing lists no rows. */
dd_status c64_list_media(dd_view_u8 file, dd_arena* scratch, dd_pack* pack, const c64_listing** out);

/* Draws a listing as the C64 shows it: each character an 8x8 glyph of the upper-case and graphics set of characters, the
   C64_CHARACTER_ROM_SIZE-byte character ROM (video.h), in foreground on background, 0x00RRGGBB. out is DD_PIXEL_BGRX8,
   its pixels aligned to 4, and at least c64_listing_width by c64_listing_height: DD_TOO_SMALL when it is smaller, and
   DD_INVALID_ARGUMENT for another format or a character ROM of another size, with nothing written either way. Pixels of
   out past the listing's width and height are left as they were. */
dd_status c64_draw_listing(const c64_listing* listing, dd_view_u8 characters, uint32_t foreground, uint32_t background,
                           dd_image_slice out);

#ifdef __cplusplus
}
#endif

#endif
