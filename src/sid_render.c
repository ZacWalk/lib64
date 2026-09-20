/* lib64 by Zac Walker
 *
 * A SID tune rendered ahead of its reader (lib64/sid_render.h): sample and frame pages from the config's allocator,
 * shared under the host's locks, and the lengths found for tunes, kept in the caller's cache.
 */

#include "lib64/sid_render.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

enum
{
	SID_FRAME_SAMPLES = 4096,
	SID_PCM_PAGE = 32768,
	SID_FRAME_PAGE = 256,
	SID_MAX_SAMPLES = C64_SID_STREAM_SECONDS * C64_SID_SAMPLE_RATE,
	SID_PCM_PAGES = (SID_MAX_SAMPLES + SID_PCM_PAGE - 1) / SID_PCM_PAGE,
	SID_FRAME_PAGES = (C64_SID_STREAM_SECONDS * 64 + SID_FRAME_PAGE - 1) / SID_FRAME_PAGE,
	SID_RENDER_ALIGN = 8
};

typedef struct sid_frame
{
	size_t first;
	c64_sid_frame_state state;
} sid_frame;

struct c64_sid_render
{
	size_t size; /* the block's, as c64_sid_render_size gave it */
	c64_roms roms;
	const dd_allocator* alloc;
	c64_sid_lock rendering; /* load and emulation, taken before data where both are needed */
	c64_sid_lock data;      /* publication, cursors and mix; never held while the emulator advances */
	dd_arena pages;
	int16_t* pcm[SID_PCM_PAGES];
	sid_frame* frames[SID_FRAME_PAGES];
	c64_machine* machine;
	uint8_t* tune; /* the file the machine plays, which it holds */
	size_t tune_size;
	uint32_t last_writes[C64_SID_REGISTER_COUNT];
	size_t pcm_len;
	size_t frame_len;
	size_t total;
	size_t end;
	size_t fade;
	bool end_found;
	bool tried;
	bool loaded;
	uint8_t muted;
	dd_status load_status;
	c64_sid_details details;
	uint32_t song;
	size_t path_len;
	uint8_t path[];
};

static void sid_lock(const c64_sid_lock* lock, bool exclusive)
{
	if (lock->lock != NULL)
	{
		lock->lock(lock->ctx, exclusive);
	}
}

static void sid_unlock(const c64_sid_lock* lock, bool exclusive)
{
	if (lock->unlock != NULL)
	{
		lock->unlock(lock->ctx, exclusive);
	}
}

static bool sid_lock_valid(c64_sid_lock lock)
{
	return (lock.lock == NULL) == (lock.unlock == NULL);
}

static size_t sid_min(size_t a, size_t b)
{
	return a < b ? a : b;
}

static size_t sid_samples(double seconds)
{
	if (!(seconds > 0.0))
	{
		return 0;
	}
	if (seconds >= (double)C64_SID_STREAM_SECONDS)
	{
		return (size_t)SID_MAX_SAMPLES;
	}
	return (size_t)(seconds * (double)C64_SID_SAMPLE_RATE);
}

static uint64_t sid_hash(dd_view_u8 bytes)
{
	uint64_t hash = UINT64_C(0xcbf29ce484222325);
	for (size_t i = 0; i < bytes.len; ++i)
	{
		hash = (hash ^ bytes.p[i]) * UINT64_C(1099511628211);
	}
	return hash;
}

/* ---- The render's block ----------------------------------------------------------------------------------------- */

size_t c64_sid_render_size(const c64_sid_render_config* config)
{
	size_t size;
	if (config == NULL || config->path.p == NULL || config->path.len == 0 || !isfinite(config->seconds) ||
	    config->seconds < 0.0 || config->alloc == NULL || config->alloc->alloc == NULL || config->alloc->free == NULL ||
	    !sid_lock_valid(config->rendering) || !sid_lock_valid(config->data))
	{
		return 0;
	}
	if (!dd_add_size(offsetof(c64_sid_render, path), config->path.len, &size) ||
	    !dd_align_size(size, SID_RENDER_ALIGN, &size))
	{
		return 0;
	}
	return size;
}

dd_status c64_sid_render_init(dd_slice_u8 block, const c64_sid_render_config* config, c64_sid_render** out)
{
	const size_t size = c64_sid_render_size(config);
	c64_sid_render* render;
	*out = NULL;
	if (size == 0 || block.p == NULL || ((uintptr_t)block.p & (SID_RENDER_ALIGN - 1)) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	if (block.len < size)
	{
		return DD_TOO_SMALL;
	}
	memset(block.p, 0, size);
	render = (c64_sid_render*)(void*)block.p;
	render->size = size;
	render->roms = config->roms;
	render->alloc = config->alloc;
	render->rendering = config->rendering;
	render->data = config->data;
	dd_arena_init_growable(&render->pages, config->alloc, SID_PCM_PAGE * sizeof(int16_t));
	render->song = config->song;
	render->path_len = config->path.len;
	memcpy(render->path, config->path.p, config->path.len);
	render->total = config->seconds >= (double)C64_SID_STREAM_SECONDS
	                    ? (size_t)SID_MAX_SAMPLES
	                    : (size_t)round(fmax(1.0, config->seconds) * (double)C64_SID_SAMPLE_RATE);
	render->end = sid_min(render->total, (size_t)C64_SID_TUNE_SECONDS * C64_SID_SAMPLE_RATE);
	render->fade = sid_min(render->end / 4, (size_t)C64_SID_FADE_SECONDS * C64_SID_SAMPLE_RATE);
	render->load_status = DD_OK;
	render->details.songs = 1;
	render->details.song = 1;
	render->details.clock_hz = C64_PAL_CLOCK_HZ;
	*out = render;
	return DD_OK;
}

dd_status c64_sid_render_create(const c64_sid_render_config* config, const dd_allocator* alloc, c64_sid_render** out)
{
	const size_t size = c64_sid_render_size(config);
	uint8_t* block;
	dd_status status;
	*out = NULL;
	if (size == 0 || alloc == NULL)
	{
		return DD_INVALID_ARGUMENT;
	}
	block = (uint8_t*)dd_alloc(alloc, size);
	if (block == NULL)
	{
		return DD_NO_MEMORY;
	}
	status = c64_sid_render_init(dd_slice_u8_make(block, size), config, out);
	if (status != DD_OK)
	{
		dd_free(alloc, block, size);
	}
	return status;
}

void c64_sid_render_close(c64_sid_render* render)
{
	if (render == NULL)
	{
		return;
	}
	c64_machine_destroy(render->machine, render->alloc);
	render->machine = NULL;
	dd_free(render->alloc, render->tune, render->tune_size);
	render->tune = NULL;
	render->tune_size = 0;
	dd_arena_free(&render->pages);
	memset(render->pcm, 0, sizeof render->pcm);
	memset(render->frames, 0, sizeof render->frames);
	render->pcm_len = 0;
	render->frame_len = 0;
	render->loaded = false;
}

void c64_sid_render_destroy(c64_sid_render* render, const dd_allocator* alloc)
{
	if (render == NULL)
	{
		return;
	}
	c64_sid_render_close(render);
	dd_free(alloc, render, render->size);
}

dd_string c64_sid_render_path(const c64_sid_render* render)
{
	return dd_string_make(render->path, render->path_len);
}

uint32_t c64_sid_render_requested_song(const c64_sid_render* render)
{
	return render->song;
}

/* ---- Loading ---------------------------------------------------------------------------------------------------- */

static void sid_render_release(c64_sid_render* render)
{
	c64_machine_destroy(render->machine, render->alloc);
	render->machine = NULL;
	dd_free(render->alloc, render->tune, render->tune_size);
	render->tune = NULL;
	render->tune_size = 0;
}

static dd_status sid_render_open(c64_sid_render* render, const dd_file_reader* file)
{
	const uint64_t size = file->size(file->ctx);
	c64_sid_tune tune = {0};
	c64_config config;
	c64_sid_snapshot snap;
	c64_sid_header_texts texts;
	dd_view_u8 bytes;
	dd_status status;
	if (size == 0)
	{
		return DD_TRUNCATED;
	}
	if (size > C64_SID_FILE_MAX)
	{
		return DD_TOO_LARGE;
	}
	render->tune = (uint8_t*)dd_alloc(render->alloc, (size_t)size);
	if (render->tune == NULL)
	{
		return DD_NO_MEMORY;
	}
	render->tune_size = (size_t)size;
	bytes = dd_view_u8_make(render->tune, render->tune_size);
	status = dd_file_read_exact(file, 0, dd_slice_u8_make(render->tune, render->tune_size));
	if (status == DD_OK)
	{
		status = c64_read_sid_tune(bytes, &tune);
	}
	if (status == DD_OK)
	{
		memset(&config, 0, sizeof config);
		config.roms = render->roms;
		status = c64_machine_create(&config, render->alloc, &render->machine);
	}
	if (status == DD_OK)
	{
		status = c64_machine_load_sid(render->machine, bytes, render->song);
	}
	if (status != DD_OK)
	{
		sid_render_release(render);
		return status;
	}
	c64_machine_set_audio_sample_rate(render->machine, C64_SID_SAMPLE_RATE);
	texts = c64_sid_read_header_texts(bytes);
	c64_machine_capture_sid(render->machine, &snap);
	memcpy(render->last_writes, snap.writes, sizeof render->last_writes);

	sid_lock(&render->data, true);
	memcpy(render->details.title, texts.title, sizeof render->details.title);
	memcpy(render->details.author, texts.author, sizeof render->details.author);
	memcpy(render->details.released, texts.released, sizeof render->details.released);
	render->details.songs = tune.songs;
	render->details.song = c64_machine_sid_song(render->machine);
	render->details.chip_8580 = tune.chip_8580;
	render->details.ntsc = tune.ntsc;
	render->details.clock_hz = tune.ntsc ? (uint32_t)C64_NTSC_CLOCK_HZ : (uint32_t)C64_PAL_CLOCK_HZ;
	render->loaded = true;
	sid_unlock(&render->data, true);
	return DD_OK;
}

dd_status c64_sid_render_load(c64_sid_render* render, const dd_file_reader* file)
{
	dd_status status;
	sid_lock(&render->rendering, true);
	if (!render->tried && file != NULL)
	{
		render->tried = true;
		render->load_status = sid_render_open(render, file);
	}
	status = render->tried ? render->load_status : DD_INVALID_ARGUMENT;
	sid_unlock(&render->rendering, true);
	return status;
}

uint64_t c64_sid_render_sample_count(c64_sid_render* render)
{
	size_t have;
	sid_lock(&render->data, false);
	have = render->loaded ? render->total : 0;
	sid_unlock(&render->data, false);
	return have;
}

c64_sid_details c64_sid_render_details(c64_sid_render* render)
{
	c64_sid_details details;
	sid_lock(&render->data, false);
	details = render->details;
	sid_unlock(&render->data, false);
	return details;
}

/* ---- Rendering -------------------------------------------------------------------------------------------------- */

static sid_frame* sid_frame_at(const c64_sid_render* render, size_t index)
{
	return &render->frames[index / SID_FRAME_PAGE][index % SID_FRAME_PAGE];
}

static int16_t sid_pcm_at(const c64_sid_render* render, size_t at)
{
	return render->pcm[at / SID_PCM_PAGE][at % SID_PCM_PAGE];
}

/* A page from the render's arena; a refusal leaves the arena as it was, so a later page may still come. */
static void* sid_page(c64_sid_render* render, size_t size, size_t align)
{
	const dd_arena_mark mark = dd_arena_save(&render->pages);
	void* page = dd_arena_alloc_uninit(&render->pages, size, align);
	if (page == NULL)
	{
		dd_arena_restore(&render->pages, mark);
	}
	return page;
}

static dd_status sid_prepare_frame(c64_sid_render* render)
{
	const size_t frame_page = render->frame_len / SID_FRAME_PAGE;
	const size_t sample_end = sid_min(render->pcm_len + SID_FRAME_SAMPLES, render->total);
	if (frame_page >= SID_FRAME_PAGES)
	{
		return DD_LIMIT;
	}
	if (render->frames[frame_page] == NULL)
	{
		render->frames[frame_page] = (sid_frame*)sid_page(render, SID_FRAME_PAGE * sizeof(sid_frame),
		                                                  _Alignof(sid_frame));
		if (render->frames[frame_page] == NULL)
		{
			return DD_NO_MEMORY;
		}
	}
	for (size_t at = render->pcm_len / SID_PCM_PAGE; at * SID_PCM_PAGE < sample_end; ++at)
	{
		if (render->pcm[at] == NULL)
		{
			render->pcm[at] = (int16_t*)sid_page(render, SID_PCM_PAGE * sizeof(int16_t), _Alignof(int16_t));
			if (render->pcm[at] == NULL)
			{
				return DD_NO_MEMORY;
			}
		}
	}
	return DD_OK;
}

static dd_status sid_render_frame(c64_sid_render* render)
{
	int16_t samples[SID_FRAME_SAMPLES];
	c64_sid_snapshot snap;
	c64_sid_frame_state frame;
	size_t count = 0;
	uint8_t muted;
	dd_status status;

	sid_lock(&render->data, true);
	status = sid_prepare_frame(render);
	muted = render->muted;
	sid_unlock(&render->data, true);
	if (status != DD_OK)
	{
		return status;
	}

	for (uint32_t voice = 0; voice < 3; ++voice)
	{
		c64_machine_set_sid_voice_muted(render->machine, voice, (muted & (1u << voice)) != 0);
	}
	c64_machine_exec(render->machine, C64_PAL_CYCLES_PER_FRAME);
	status = c64_machine_generate_audio(render->machine, (dd_slice_i16){samples, SID_FRAME_SAMPLES}, &count);
	if (status != DD_OK)
	{
		return DD_LIMIT;
	}
	c64_machine_capture_sid(render->machine, &snap);
	memcpy(frame.regs, snap.regs, sizeof frame.regs);
	memcpy(frame.envelope, snap.envelope, sizeof frame.envelope);
	for (size_t i = 0; i < C64_SID_REGISTER_COUNT; ++i)
	{
		const uint32_t writes = snap.writes[i] - render->last_writes[i];
		frame.writes[i] = writes > UINT8_MAX ? (uint8_t)UINT8_MAX : (uint8_t)writes;
		render->last_writes[i] = snap.writes[i];
	}

	sid_lock(&render->data, true);
	*sid_frame_at(render, render->frame_len++) = (sid_frame){render->pcm_len, frame};
	count = sid_min(count, render->total - render->pcm_len);
	for (size_t from = 0; from < count;)
	{
		const size_t at = render->pcm_len % SID_PCM_PAGE;
		const size_t take = sid_min(count - from, SID_PCM_PAGE - at);
		memcpy(render->pcm[render->pcm_len / SID_PCM_PAGE] + at, samples + from, take * sizeof *samples);
		render->pcm_len += take;
		from += take;
	}
	sid_unlock(&render->data, true);
	return DD_OK;
}

static int16_t sid_faded(const c64_sid_render* render, size_t at)
{
	int16_t sample;
	size_t remaining;
	if (at >= render->end)
	{
		return 0;
	}
	sample = sid_pcm_at(render, at);
	remaining = render->end - at;
	if (render->fade == 0 || remaining > render->fade)
	{
		return sample;
	}
	return (int16_t)((double)sample * (double)remaining / (double)render->fade);
}

dd_status c64_sid_render_read(c64_sid_render* render, uint64_t first, dd_slice_i16 out, size_t* count)
{
	dd_status status = DD_OK;
	*count = 0;
	sid_lock(&render->rendering, true);
	if (!render->loaded)
	{
		status = DD_NOT_FOUND;
	}
	else if (first < render->total && out.len != 0)
	{
		const size_t start = (size_t)first;
		const size_t wanted = sid_min(out.len, render->total - start);
		size_t heard;
		sid_lock(&render->data, false);
		heard = sid_min(start + wanted, render->end);
		sid_unlock(&render->data, false);
		while (status == DD_OK && heard > start && render->pcm_len < heard)
		{
			status = sid_render_frame(render);
		}
		if (status == DD_OK)
		{
			sid_lock(&render->data, false);
			for (size_t i = 0; i < wanted; ++i)
			{
				out.p[i] = start + i < heard ? sid_faded(render, start + i) : 0;
			}
			sid_unlock(&render->data, false);
			*count = wanted;
		}
	}
	sid_unlock(&render->rendering, true);
	return status;
}

size_t c64_sid_render_frames_before(c64_sid_render* render, double seconds, c64_sid_frame_slice out)
{
	const size_t sample = sid_samples(seconds);
	size_t count = 0;
	sid_lock(&render->data, false);
	if (out.len != 0 && render->frame_len != 0 && sample < render->pcm_len)
	{
		size_t lo = 0;
		size_t hi = render->frame_len;
		while (lo < hi)
		{
			const size_t mid = lo + (hi - lo) / 2;
			if (sid_frame_at(render, mid)->first <= sample)
			{
				lo = mid + 1;
			}
			else
			{
				hi = mid;
			}
		}
		count = sid_min(out.len, lo);
		for (size_t i = 0; i < count; ++i)
		{
			out.p[i] = sid_frame_at(render, lo - count + i)->state;
		}
	}
	sid_unlock(&render->data, false);
	return count;
}

bool c64_sid_render_frame_at(c64_sid_render* render, double seconds, c64_sid_frame_state* out)
{
	return c64_sid_render_frames_before(render, seconds, (c64_sid_frame_slice){out, 1}) == 1;
}

size_t c64_sid_render_samples_before(c64_sid_render* render, double seconds, dd_slice_i16 out)
{
	const size_t sample = sid_samples(seconds);
	size_t end;
	size_t count;
	sid_lock(&render->data, false);
	end = sid_min(sample, render->pcm_len);
	count = sid_min(out.len, end);
	for (size_t i = 0; i < count; ++i)
	{
		out.p[i] = sid_faded(render, end - count + i);
	}
	sid_unlock(&render->data, false);
	return count;
}

bool c64_sid_voice_is_silent(c64_sid_voice_mix mix, uint32_t voice)
{
	if (voice >= 3)
	{
		return false;
	}
	return mix.solo >= 0 ? (uint32_t)mix.solo != voice : mix.muted[voice];
}

void c64_sid_render_mix(c64_sid_render* render, c64_sid_voice_mix mix)
{
	uint8_t mask = 0;
	for (uint32_t voice = 0; voice < 3; ++voice)
	{
		if (c64_sid_voice_is_silent(mix, voice))
		{
			mask = (uint8_t)(mask | (1u << voice));
		}
	}
	sid_lock(&render->data, true);
	render->muted = mask;
	sid_unlock(&render->data, true);
}

double c64_sid_render_end_seconds(c64_sid_render* render)
{
	size_t end;
	sid_lock(&render->data, false);
	end = render->end;
	sid_unlock(&render->data, false);
	return (double)end / (double)C64_SID_SAMPLE_RATE;
}

bool c64_sid_render_end_found(c64_sid_render* render)
{
	bool found;
	sid_lock(&render->data, false);
	found = render->end_found;
	sid_unlock(&render->data, false);
	return found;
}

void c64_sid_render_set_length(c64_sid_render* render, c64_sid_length length)
{
	double seconds;
	size_t samples;
	if (length.how == C64_SID_END_UNKNOWN)
	{
		return;
	}
	seconds = c64_sid_heard_seconds(length);
	if (!isfinite(seconds) || seconds < 0.0)
	{
		return;
	}
	samples = (size_t)round(fmin(seconds, (double)C64_SID_STREAM_SECONDS) * (double)C64_SID_SAMPLE_RATE);
	sid_lock(&render->data, true);
	render->end = sid_min(render->total, samples != 0 ? samples : 1);
	render->fade = length.how == C64_SID_END_REPEAT
	                   ? sid_min(render->end, (size_t)C64_SID_FADE_SECONDS * C64_SID_SAMPLE_RATE)
	                   : 0;
	render->end_found = true;
	sid_unlock(&render->data, true);
}

/* ---- Lengths ---------------------------------------------------------------------------------------------------- */

void c64_sid_length_cache_init(c64_sid_length_cache* cache, c64_sid_lock lock)
{
	memset(cache, 0, sizeof *cache);
	cache->lock = lock;
}

static bool sid_cache_find(c64_sid_length_cache* cache, uint64_t hash, uint64_t size, uint32_t song,
                           c64_sid_length* out)
{
	bool found = false;
	sid_lock(&cache->lock, false);
	for (uint32_t i = 0; i < cache->count && !found; ++i)
	{
		const c64_sid_length_entry* entry = &cache->entries[i];
		if (entry->hash == hash && entry->size == size && entry->song == song)
		{
			*out = entry->length;
			found = true;
		}
	}
	sid_unlock(&cache->lock, false);
	return found;
}

static void sid_cache_keep(c64_sid_length_cache* cache, const c64_sid_length_entry* found)
{
	c64_sid_length_entry* entry = NULL;
	sid_lock(&cache->lock, true);
	for (uint32_t i = 0; i < cache->count && entry == NULL; ++i)
	{
		c64_sid_length_entry* held = &cache->entries[i];
		if (held->hash == found->hash && held->size == found->size && held->song == found->song)
		{
			entry = held;
		}
	}
	if (entry == NULL)
	{
		if (cache->next >= C64_SID_LENGTH_CACHE)
		{
			cache->next = 0;
		}
		entry = &cache->entries[cache->next];
		cache->next = (cache->next + 1) % C64_SID_LENGTH_CACHE;
		if (cache->count < C64_SID_LENGTH_CACHE)
		{
			++cache->count;
		}
	}
	*entry = *found;
	sid_unlock(&cache->lock, true);
}

dd_status c64_sid_find_length(c64_sid_length_cache* cache, const dd_file_reader* file, uint32_t song,
                              const c64_roms* roms, const dd_progress* progress, dd_arena* scratch, c64_sid_length* out)
{
	const dd_arena_mark mark = dd_arena_save(scratch);
	const uint64_t size = file->size(file->ctx);
	c64_sid_length_entry entry;
	dd_view_u8 bytes;
	uint8_t* p;
	dd_status status;

	out->how = C64_SID_END_UNKNOWN;
	out->seconds = 0.0;
	if (size == 0)
	{
		return DD_TRUNCATED;
	}
	if (size > C64_SID_FILE_MAX)
	{
		return DD_TOO_LARGE;
	}
	p = (uint8_t*)dd_arena_alloc_uninit(scratch, (size_t)size, 8);
	if (p == NULL)
	{
		dd_arena_restore(scratch, mark);
		return DD_NO_MEMORY;
	}
	bytes = dd_view_u8_make(p, (size_t)size);
	status = dd_file_read_exact(file, 0, dd_slice_u8_make(p, (size_t)size));
	if (status == DD_OK)
	{
		memset(&entry, 0, sizeof entry);
		entry.hash = sid_hash(bytes);
		entry.size = size;
		entry.song = song;
		if (cache != NULL && sid_cache_find(cache, entry.hash, entry.size, song, out))
		{
			dd_arena_restore(scratch, mark);
			return DD_OK;
		}
		status = c64_sid_scan_length(bytes, song, C64_SID_SCAN_SECONDS, roms, progress, scratch, out);
		if (status == DD_OK && cache != NULL)
		{
			entry.length = *out;
			sid_cache_keep(cache, &entry);
		}
	}
	dd_arena_restore(scratch, mark);
	return status;
}
