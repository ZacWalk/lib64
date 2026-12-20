#ifndef LIB64_SID_RENDER_H
#define LIB64_SID_RENDER_H

/* lib64 by Zac Walker
 *
 * A SID tune as a seekable stream of mono samples at C64_SID_SAMPLE_RATE, with the chip's state kept beside its sound for
 * a monitor, and the length a player hears: the target lib64::sid, over lib64's public API. A render emulates the tune
 * as far ahead as it is read and keeps every sample and every frame's chip state, so seeking back is a copy.
 *
 * A render is one instance: c64_sid_render_size and c64_sid_render_init place it in a block of the caller's, or
 * c64_sid_render_create takes the block from an allocator. What it grows - its machine, the tune's bytes, its sample and
 * frame pages - comes from the allocator its config names, and goes back with c64_sid_render_close, which
 * c64_sid_render_destroy calls. It makes no system call: the tune comes through a dd_file_reader the caller opens, and
 * the locks that let a player, a monitor and a duration scan share it on threads of their own are the caller's
 * (c64_sid_lock). A render whose config gives it no locks is used from one thread at a time.
 */

#include "dd.h"
#include "lib64/machine.h"
#include "lib64/sid_analysis.h"

#ifdef __cplusplus
extern "C"
{
#endif

enum
{
	/* The largest tune a render or a length search reads. */
	C64_SID_FILE_MAX = 131072,
	/* The lengths a c64_sid_length_cache keeps. */
	C64_SID_LENGTH_CACHE = 256
};

/* A reader-writer lock the host provides and keeps alive as long as what it guards: lock waits until it holds the lock,
   exclusive or shared with other shared holders, and unlock lets go of what lock took. Neither fails or throws. A lock
   whose functions are both null is no lock, for what one thread at a time uses. */
typedef struct c64_sid_lock
{
	void (*lock)(void* ctx, bool exclusive);
	void (*unlock)(void* ctx, bool exclusive);
	void* ctx;
} c64_sid_lock;

typedef struct c64_sid_render c64_sid_render;

/* A frame's chip state: the registers as last written, each voice's envelope, and how many times each register was
   written during the frame, capped at 255. */
typedef struct c64_sid_frame_state
{
	uint8_t regs[C64_SID_REGISTER_COUNT];
	uint8_t envelope[3];
	uint8_t writes[C64_SID_REGISTER_COUNT];
} c64_sid_frame_state;

typedef struct c64_sid_frame_slice
{
	c64_sid_frame_state* p;
	size_t len;
} c64_sid_frame_slice;

typedef struct c64_sid_voice_mix
{
	bool muted[3];
	int32_t solo; /* -1: no solo; otherwise 0-2, the one voice heard */
} c64_sid_voice_mix;

/* Whether the mix leaves voice, 0-2, out. */
bool c64_sid_voice_is_silent(c64_sid_voice_mix mix, uint32_t voice);

/* What a render's tune is, once it is loaded. */
typedef struct c64_sid_details
{
	char title[C64_SID_HEADER_TEXT_CAP];
	char author[C64_SID_HEADER_TEXT_CAP];
	char released[C64_SID_HEADER_TEXT_CAP];
	uint32_t songs;
	uint32_t song;
	uint32_t clock_hz;
	bool chip_8580;
	bool ntsc;
} c64_sid_details;

/* What a render is made for. */
typedef struct c64_sid_render_config
{
	c64_roms roms;             /* held until the render is closed */
	dd_string path;            /* copied: the caller's name for the tune, which the render never opens */
	uint32_t song;             /* 0: the tune's own start */
	double seconds;            /* the stream's declared length, from a second to C64_SID_STREAM_SECONDS */
	const dd_allocator* alloc; /* where what the render grows comes from; held until the render is closed */
	c64_sid_lock rendering;    /* held while the tune is read and emulated */
	c64_sid_lock data;         /* held while samples, frames and the mix are published or read; never while emulating */
} c64_sid_render_config;

/* The block a render needs for config, or 0 for a config it cannot take: an empty path, a negative or infinite length,
   no allocator, or a lock with one of its two functions. */
size_t c64_sid_render_size(const c64_sid_render_config* config);
/* Builds a render in block, at least c64_sid_render_size bytes and aligned to 8, and writes it to *out: one that has read
   nothing. DD_INVALID_ARGUMENT for a config c64_sid_render_size refuses or a misaligned block, DD_TOO_SMALL for a short
   one. The render lives in block until c64_sid_render_close; the caller then frees block as it likes. */
dd_status c64_sid_render_init(dd_slice_u8 block, const c64_sid_render_config* config, c64_sid_render** out);
/* Builds a render in one block from alloc, as c64_sid_render_init does: DD_NO_MEMORY when alloc refuses. */
dd_status c64_sid_render_create(const c64_sid_render_config* config, const dd_allocator* alloc, c64_sid_render** out);
/* Gives back what the render took from its config's allocator. Only after every user of the render has finished; the
   render is not used again. */
void c64_sid_render_close(c64_sid_render* render);
/* Closes a render made by c64_sid_render_create and gives its block back to alloc, which it came from. Null is
   ignored. */
void c64_sid_render_destroy(c64_sid_render* render, const dd_allocator* alloc);

/* Reads the tune through file and starts its emulator. The first call's result is kept, and every later call answers it
   without reading: DD_TOO_LARGE for a file past C64_SID_FILE_MAX bytes, DD_TRUNCATED for an empty one, the reader's
   status for a read that fails, otherwise as c64_read_sid_tune, and DD_NO_MEMORY when the config's allocator refuses.
   file is borrowed for the call, and may be null once a call has read: a first call without one is DD_INVALID_ARGUMENT,
   and is not kept. */
dd_status c64_sid_render_load(c64_sid_render* render, const dd_file_reader* file);

/* The render's path, copied from its config, which lives as long as the render. */
dd_string c64_sid_render_path(const c64_sid_render* render);
uint32_t c64_sid_render_requested_song(const c64_sid_render* render);
/* The stream's length in samples: its declared length once loaded, 0 before. */
uint64_t c64_sid_render_sample_count(c64_sid_render* render);
c64_sid_details c64_sid_render_details(c64_sid_render* render);
/* Writes the samples from first into out, emulating as far as they need, and their number to *count: as many as out holds
   up to the stream's end, silence past the end heard, faded where a repeat ends. DD_NOT_FOUND before the tune is loaded,
   DD_LIMIT past what the render keeps, DD_NO_MEMORY when the config's allocator refuses a page; *count is 0 then. */
dd_status c64_sid_render_read(c64_sid_render* render, uint64_t first, dd_slice_i16 out, size_t* count);
/* The chip state of the frames rendered before seconds, newest last, as many as out holds: their number. */
size_t c64_sid_render_frames_before(c64_sid_render* render, double seconds, c64_sid_frame_slice out);
/* The chip state of the frame playing at seconds: false when it has not been rendered. */
bool c64_sid_render_frame_at(c64_sid_render* render, double seconds, c64_sid_frame_state* out);
/* The samples rendered before seconds, newest last, as many as out holds: their number. */
size_t c64_sid_render_samples_before(c64_sid_render* render, double seconds, dd_slice_i16 out);
/* The voices the frames rendered from now on leave out. */
void c64_sid_render_mix(c64_sid_render* render, c64_sid_voice_mix mix);

/* Until a scan finds an end, the player hears the default span, tapered at its end. Nothing is rendered beyond the end
   heard; the declared stream length does not change, and silence follows the tune. An unknown length leaves the end
   alone. */
double c64_sid_render_end_seconds(c64_sid_render* render);
bool c64_sid_render_end_found(c64_sid_render* render);
void c64_sid_render_set_length(c64_sid_render* render, c64_sid_length length);

/* ---- Lengths ------------------------------------------------------------------------------------------------ */

/* A length found for a tune: by its bytes' FNV-1a hash and size, and the song. */
typedef struct c64_sid_length_entry
{
	uint64_t hash;
	uint64_t size;
	c64_sid_length length;
	uint32_t song;
} c64_sid_length_entry;

/* The lengths c64_sid_find_length has found, newest replacing oldest past C64_SID_LENGTH_CACHE: plain data the caller
   places where it likes and keeps as long as it searches, shared by threads when its lock is one. */
typedef struct c64_sid_length_cache
{
	c64_sid_lock lock;
	uint32_t count; /* entries held */
	uint32_t next;  /* where the next one goes */
	c64_sid_length_entry entries[C64_SID_LENGTH_CACHE];
} c64_sid_length_cache;

/* An empty cache guarded by lock, which may be no lock. */
void c64_sid_length_cache_init(c64_sid_length_cache* cache, c64_sid_lock lock);

/* Reads the tune through file and answers the length cache holds for its bytes and song, or scans it as
   c64_sid_scan_length does, for as long as C64_SID_SCAN_SECONDS, and keeps what it finds in cache. A changed file has
   other bytes, so it is scanned again; a cancelled scan is not kept. cache may be null: nothing is kept. scratch holds
   the file and the scan, and is restored before the call returns. Fails as c64_sid_render_load reads and as
   c64_sid_scan_length scans. */
dd_status c64_sid_find_length(c64_sid_length_cache* cache, const dd_file_reader* file, uint32_t song,
                              const c64_roms* roms, const dd_progress* progress, dd_arena* scratch,
                              c64_sid_length* out);

#ifdef __cplusplus
}
#endif

#endif
