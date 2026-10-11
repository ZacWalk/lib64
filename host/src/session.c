/* lib64 by Zac Walker
 *
 * A Commodore 64 run live in a desktop host (lib64/host/session.h): the machine on a thread of its own, paced by the
 * sound device and its pictures published whole, and the host's keys as the C64's.
 */

#include "lib64/host/session.h"

#include "libdesktop/platform/audio.h"
#include "libdesktop/platform/input.h"
#include "libdesktop/platform/window.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/file.h"
#include "libdesktop/sys/sync.h"
#include "libdesktop/sys/thread.h"
#include "libdesktop/sys/time.h"

#include <string.h>

enum
{
	PICTURE_PIXELS = C64_FRAME_WIDTH * C64_FRAME_HEIGHT,
	/* While the KERNAL boots and the program loads, frames run as fast as they go and only some are shown. */
	WARP_FRAMES_PER_PICTURE = 8,
	/* The machine's samples converted for the device at a time, and the most each becomes. */
	AUDIO_CHUNK = 256,
	AUDIO_MAX_REPEAT = 8,
	AUDIO_MAX_CHANNELS = 8,
	AUDIO_CHUNK_BYTES = AUDIO_CHUNK * AUDIO_MAX_REPEAT * AUDIO_MAX_CHANNELS * 4,
	VOLUME_SCALE = 1000,
	/* A wait for room in the device's ring, before the stop flag is looked at again. */
	AUDIO_WAIT_MS = 50
};

/* A PAL frame: 19656 cycles at 985248 Hz. */
static const double frame_seconds = (double)C64_PAL_CYCLES_PER_FRAME / (double)C64_PAL_CLOCK_HZ;
/* The sound device's ring: long enough to ride out a slow frame, short enough that a key is heard promptly. */
static const double audio_ring_seconds = 0.08;
/* Sound queued before the device starts, so it does not run dry on its first period. */
static const double audio_prime_seconds = 0.04;

typedef struct session_key
{
	uint8_t row;
	uint8_t col;
	uint8_t pressed;
	uint8_t reserved;
} session_key;

/* The sound device in its own format: each frame's mono samples converted and spread over the front left and right
   speakers, at the device's rate or a whole fraction of it. */
typedef struct session_audio
{
	pf_audio_format format;
	uint32_t repeat;
	uint32_t sample_bytes;
	size_t queued;
	bool open;
	bool started;
} session_audio;

struct c64_session
{
	size_t size;           /* the block's, for c64_session_destroy */
	size_t machine_offset; /* where the session's own machine lies in the block */
	c64_roms roms;
	const dd_allocator* alloc;
	c64_session_threads threads; /* the host's, where has_threads */
	bool has_threads;
	bool audio_wanted;
	bool started;
	bool joined;
	c64_session_picture_fn* picture_ready;
	void* picture_ctx;
	uint8_t path[C64_SESSION_PATH_MAX];
	size_t path_len;
	uint8_t entry[C64_SESSION_ENTRY_MAX];
	size_t entry_len;
	uint8_t device[C64_SESSION_DEVICE_MAX];
	size_t device_len;

	sys_thread thread;
	sys_event wake; /* set by a stop: ends the clock's wait at once */

	/* Shared with the session's thread, read and written atomically. */
	uint32_t status;  /* c64_session_status */
	uint32_t failure; /* dd_status */
	uint32_t stopping;
	uint32_t joystick; /* the lines held */
	uint32_t taps;     /* the lines pressed since the thread last looked, so a tap is held for at least a frame */
	uint32_t port;
	uint32_t restore;
	uint32_t volume; /* 0 to VOLUME_SCALE */
	uintptr_t picture_count;

	sys_mutex input_lock;
	uint32_t key_count;
	session_key keys[C64_SESSION_KEY_QUEUE];

	/* The output, between the session's thread, which opens and closes it, and a stop, which wakes its wait. */
	sys_mutex audio_lock;
	pf_audio_output output;
	session_audio audio;

	sys_mutex frame_lock;
	uint64_t number; /* the published picture's */
	uint32_t published[PICTURE_PIXELS];
	uint32_t drawing[PICTURE_PIXELS]; /* what the machine draws into */

	uint8_t* file; /* from alloc: the bytes the machine holds while it runs them */
	size_t file_len;
	uint8_t* given; /* from alloc: the bytes the config gave, until the machine starts them */
	size_t given_len;

	int16_t pcm[C64_SESSION_FRAME_SAMPLES];
	uint8_t audio_bytes[AUDIO_CHUNK_BYTES];
};

static c64_config machine_config(const c64_roms roms)
{
	c64_config config;
	memset(&config, 0, sizeof config);
	config.roms = roms;
	return config;
}

/* Where the machine lies after the session's own state, and the block's whole size; false for ROMs a machine refuses. */
static bool session_layout(const c64_session_config* config, size_t* machine_offset, size_t* total)
{
	const c64_config mc = machine_config(config->roms);
	const size_t machine = c64_machine_size(&mc);
	size_t head = 0;
	if (machine == 0 || !dd_align_size(sizeof(c64_session), C64_MACHINE_ALIGN, &head))
	{
		return false;
	}
	*machine_offset = head;
	return dd_add_size(head, machine, total);
}

static bool config_fits(const c64_session_config* config)
{
	return config->path.len <= C64_SESSION_PATH_MAX && config->entry.len <= C64_SESSION_ENTRY_MAX &&
	       config->audio_device.len <= C64_SESSION_DEVICE_MAX;
}

size_t c64_session_size(const c64_session_config* config)
{
	size_t offset = 0;
	size_t total = 0;
	if (config == NULL || !config_fits(config) || !session_layout(config, &offset, &total))
	{
		return 0;
	}
	return total;
}

static c64_machine* own_machine(c64_session* s)
{
	return (c64_machine*)((uint8_t*)s + s->machine_offset);
}

static void copy_text(uint8_t* to, size_t* to_len, dd_view_u8 from)
{
	if (from.len != 0)
	{
		memcpy(to, from.p, from.len);
	}
	*to_len = from.len;
}

static void release_file(c64_session* s)
{
	if (s->file != NULL)
	{
		dd_free(s->alloc, s->file, s->file_len);
	}
	if (s->given != NULL)
	{
		dd_free(s->alloc, s->given, s->given_len);
	}
	s->file = NULL;
	s->file_len = 0;
	s->given = NULL;
	s->given_len = 0;
}

dd_status c64_session_init(dd_slice_u8 block, const c64_session_config* config, c64_session** out)
{
	size_t offset = 0;
	size_t total = 0;
	c64_session* s;
	c64_machine* m = NULL;
	c64_config mc;
	dd_status status;
	if (config == NULL || config->alloc == NULL || !config_fits(config) || !session_layout(config, &offset, &total) ||
	    ((uintptr_t)block.p % C64_MACHINE_ALIGN) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	if (block.len < total)
	{
		return DD_TOO_SMALL;
	}
	if (config->file.len >= (size_t)C64_SESSION_FILE_LIMIT)
	{
		return DD_TOO_LARGE;
	}
	s = (c64_session*)block.p;
	memset(s, 0, sizeof *s);
	s->size = total;
	s->machine_offset = offset;
	s->roms = config->roms;
	s->alloc = config->alloc;
	s->has_threads = config->threads != NULL;
	if (s->has_threads)
	{
		s->threads = *config->threads;
	}
	s->audio_wanted = config->audio;
	s->picture_ready = config->picture_ready;
	s->picture_ctx = config->picture_ctx;
	copy_text(s->path, &s->path_len, dd_string_bytes(config->path));
	copy_text(s->entry, &s->entry_len, config->entry);
	copy_text(s->device, &s->device_len, dd_string_bytes(config->audio_device));
	s->status = (uint32_t)C64_SESSION_STARTING;
	s->failure = (uint32_t)DD_OK;
	s->port = 2;
	s->volume = VOLUME_SCALE;
	mc = machine_config(config->roms);
	status = c64_machine_init(dd_slice_u8_make(block.p + offset, total - offset), &mc, &m);
	if (status != DD_OK)
	{
		return status;
	}
	if (config->file.len != 0)
	{
		s->given = (uint8_t*)dd_alloc(s->alloc, config->file.len);
		if (s->given == NULL)
		{
			return DD_NO_MEMORY;
		}
		copy_text(s->given, &s->given_len, config->file);
	}
	status = sys_event_init(&s->wake, false, false, NULL);
	if (status != DD_OK)
	{
		release_file(s);
		return status;
	}
	*out = s;
	return DD_OK;
}

dd_status c64_session_create(const c64_session_config* config, const dd_allocator* alloc, c64_session** out)
{
	const size_t size = c64_session_size(config);
	uint8_t* block;
	dd_status status;
	if (size == 0 || alloc == NULL)
	{
		return DD_INVALID_ARGUMENT;
	}
	block = (uint8_t*)dd_alloc(alloc, size);
	if (block == NULL)
	{
		return DD_NO_MEMORY;
	}
	status = c64_session_init(dd_slice_u8_make(block, size), config, out);
	if (status != DD_OK)
	{
		dd_free(alloc, block, size);
	}
	return status;
}

static void join_thread(c64_session* s)
{
	if (!s->started || s->joined)
	{
		return;
	}
	if (s->has_threads)
	{
		if (s->threads.join != NULL)
		{
			s->threads.join(s->threads.ctx);
		}
	}
	else
	{
		sys_thread_join(&s->thread);
	}
	s->joined = true;
}

void c64_session_end(c64_session* session)
{
	if (session == NULL)
	{
		return;
	}
	c64_session_stop(session);
	join_thread(session);
	release_file(session);
	sys_event_destroy(&session->wake);
}

void c64_session_destroy(c64_session* session, const dd_allocator* alloc)
{
	size_t size;
	if (session == NULL)
	{
		return;
	}
	size = session->size;
	c64_session_end(session);
	dd_free(alloc, session, size);
}

/* ---- Input ------------------------------------------------------------------------------------------------------- */

void c64_session_joystick(c64_session* session, uint8_t lines)
{
	/* A tap is a line pressed now, not one held already: a held line taps again only if it was let go and pressed again.
	   Gathering every held line would re-tap a line released before the thread took the taps, which would show it pressed
	   for a frame after its release. */
	const uint32_t before = sys_atomic_exchange_u32(&session->joystick, lines);
	const uint32_t pressed = (uint32_t)lines & ~before;
	uint32_t seen = sys_atomic_load_u32(&session->taps);
	while (!sys_atomic_compare_exchange_u32(&session->taps, &seen, seen | pressed))
	{
	}
}

void c64_session_key(c64_session* session, uint32_t row, uint32_t col, bool pressed)
{
	sys_mutex_lock_exclusive(&session->input_lock);
	if (session->key_count < (uint32_t)C64_SESSION_KEY_QUEUE)
	{
		session_key* k = &session->keys[session->key_count];
		k->row = (uint8_t)(row & 0xFFu);
		k->col = (uint8_t)(col & 0xFFu);
		k->pressed = pressed ? 1 : 0;
		k->reserved = 0;
		session->key_count += 1;
	}
	sys_mutex_unlock_exclusive(&session->input_lock);
}

void c64_session_restore(c64_session* session)
{
	sys_atomic_store_u32(&session->restore, 1);
}

void c64_session_set_joystick_port(c64_session* session, uint32_t port)
{
	sys_atomic_store_u32(&session->port, port == 1 ? 1u : 2u);
}

uint32_t c64_session_joystick_port(const c64_session* session)
{
	return sys_atomic_load_u32(&session->port);
}

void c64_session_set_volume(c64_session* session, double volume)
{
	double scaled = volume * (double)VOLUME_SCALE;
	if (!(scaled > 0.0))
	{
		scaled = 0.0;
	}
	if (scaled > (double)VOLUME_SCALE)
	{
		scaled = (double)VOLUME_SCALE;
	}
	sys_atomic_store_u32(&session->volume, (uint32_t)(scaled + 0.5));
}

/* The input waiting, applied at the start of a frame. */
static void apply_input(c64_session* s, c64_machine* m)
{
	session_key keys[C64_SESSION_KEY_QUEUE];
	uint32_t count;
	uint32_t i;
	const uint32_t port = sys_atomic_load_u32(&s->port);
	const uint32_t lines = sys_atomic_load_u32(&s->joystick) | sys_atomic_exchange_u32(&s->taps, 0);
	c64_machine_set_joystick(m, port, (uint8_t)(lines & 0xFFu));
	c64_machine_set_joystick(m, port == 1 ? 2u : 1u, 0);

	sys_mutex_lock_exclusive(&s->input_lock);
	count = s->key_count;
	if (count != 0)
	{
		memcpy(keys, s->keys, (size_t)count * sizeof keys[0]);
	}
	s->key_count = 0;
	sys_mutex_unlock_exclusive(&s->input_lock);

	for (i = 0; i < count; ++i)
	{
		c64_machine_queue_key(m, keys[i].row, keys[i].col, keys[i].pressed != 0);
	}
	if (sys_atomic_exchange_u32(&s->restore, 0) != 0)
	{
		c64_machine_press_restore(m);
	}
}

/* ---- Pictures ---------------------------------------------------------------------------------------------------- */

static dd_image_slice drawing_slice(c64_session* s)
{
	dd_image_slice picture;
	memset(&picture, 0, sizeof picture);
	picture.pixels = (uint8_t*)s->drawing;
	picture.stride = (ptrdiff_t)(4 * C64_FRAME_WIDTH);
	picture.width = C64_FRAME_WIDTH;
	picture.height = C64_FRAME_HEIGHT;
	picture.format = DD_PIXEL_BGRX8;
	return picture;
}

/* The picture drawn is copied whole to the one published, which a host copies in turn under the same lock. */
static void publish(c64_session* s)
{
	sys_mutex_lock_exclusive(&s->frame_lock);
	memcpy(s->published, s->drawing, sizeof s->published);
	s->number += 1;
	sys_mutex_unlock_exclusive(&s->frame_lock);
	(void)sys_atomic_add_uptr(&s->picture_count, 1);
	/* Shown as it is made: a picture waiting for the window's own timer, which keeps no step with the 50 Hz machine,
	   is now and then replaced before it is shown, and the scroll stutters. */
	if (s->picture_ready != NULL)
	{
		s->picture_ready(s->picture_ctx);
	}
}

uint64_t c64_session_picture_number(const c64_session* session)
{
	return (uint64_t)sys_atomic_load_uptr(&session->picture_count);
}

dd_status c64_session_read_picture(c64_session* session, dd_image_slice out, uint64_t* number)
{
	int32_t y;
	if (out.format != DD_PIXEL_BGRX8 || out.pixels == NULL || out.width < C64_FRAME_WIDTH ||
	    out.height < C64_FRAME_HEIGHT || out.stride < (ptrdiff_t)(4 * C64_FRAME_WIDTH))
	{
		return DD_INVALID_ARGUMENT;
	}
	sys_mutex_lock_exclusive(&session->frame_lock);
	if (session->number == 0)
	{
		sys_mutex_unlock_exclusive(&session->frame_lock);
		return DD_NOT_FOUND;
	}
	for (y = 0; y < C64_FRAME_HEIGHT; ++y)
	{
		memcpy(out.pixels + (ptrdiff_t)y * out.stride, session->published + (size_t)y * C64_FRAME_WIDTH,
		       (size_t)C64_FRAME_WIDTH * 4u);
	}
	*number = session->number;
	sys_mutex_unlock_exclusive(&session->frame_lock);
	return DD_OK;
}

/* ---- The file ---------------------------------------------------------------------------------------------------- */

/* The file's bytes, read whole into a block of the allocator's: one of C64_SESSION_FILE_LIMIT or more is refused. */
static dd_status read_file(c64_session* s, dd_slice_u8* out)
{
	const dd_string path = dd_string_make(s->path, s->path_len);
	size_t size = 0;
	size_t again = 0;
	uint8_t* bytes;
	dd_status status = sys_file_read_all(path, dd_slice_u8_make(NULL, 0), &size, NULL);
	if (status == DD_OK)
	{
		return DD_TRUNCATED;
	}
	if (status != DD_TOO_SMALL)
	{
		return status;
	}
	if (size >= (size_t)C64_SESSION_FILE_LIMIT)
	{
		return DD_TOO_LARGE;
	}
	bytes = (uint8_t*)dd_alloc(s->alloc, size);
	if (bytes == NULL)
	{
		return DD_NO_MEMORY;
	}
	status = sys_file_read_all(path, dd_slice_u8_make(bytes, size), &again, NULL);
	if (status != DD_OK || again != size)
	{
		dd_free(s->alloc, bytes, size);
		return status != DD_OK ? status : DD_CHANGED;
	}
	*out = dd_slice_u8_make(bytes, size);
	return DD_OK;
}

/* lib64 tells the file apart as it lists it, so a file runs as what its listing shows: a disk's or a tape's entry by the
   name it is stored under, a program file or a cartridge. The machine holds the file's bytes in place. */
dd_status c64_session_boot(c64_session* session, c64_machine* m)
{
	dd_slice_u8 file;
	dd_status status;
	if (session->file != NULL)
	{
		return DD_EXISTS;
	}
	if (session->given != NULL)
	{
		file = dd_slice_u8_make(session->given, session->given_len);
	}
	else
	{
		status = read_file(session, &file);
		if (status != DD_OK)
		{
			return status;
		}
	}
	status = c64_machine_autostart(m, dd_slice_u8_view(file), dd_view_u8_make(session->entry, session->entry_len));
	if (status != DD_OK)
	{
		if (session->given == NULL)
		{
			dd_free(session->alloc, file.p, file.len);
		}
		return status;
	}
	session->file = file.p;
	session->file_len = file.len;
	session->given = NULL;
	session->given_len = 0;
	return c64_machine_set_picture(m, drawing_slice(session));
}

dd_status c64_session_frame(c64_session* session, c64_machine* m, dd_slice_i16 out, bool publish_picture,
                            size_t* samples)
{
	size_t written = 0;
	dd_status status;
	apply_input(session, m);
	/* To the end of the frame, so each picture is a whole one, whatever an earlier run left. */
	c64_machine_exec_frame(m);
	status = c64_machine_generate_audio(m, out, &written);
	*samples = status == DD_OK ? written : 0;
	if (publish_picture)
	{
		publish(session);
	}
	return status;
}

/* ---- Sound ------------------------------------------------------------------------------------------------------- */

static bool audio_supported(const pf_audio_format* f)
{
	switch ((pf_sample_format)f->sample_format)
	{
	case PF_SAMPLE_F32:
	case PF_SAMPLE_S16:
	case PF_SAMPLE_S32: return true;
	case PF_SAMPLE_NONE: return false;
	}
	return false;
}

/* Opens the device in its own format, and sets the machine's rate to it or a whole fraction of it. */
static bool audio_open(c64_session* s, c64_machine* m)
{
	session_audio* a = &s->audio;
	pf_audio_output output;
	pf_audio_format f;
	memset(&output, 0, sizeof output);
	memset(a, 0, sizeof *a);
	if (pf_audio_output_open(dd_string_make(s->device, s->device_len), audio_ring_seconds, s->alloc, &output) != DD_OK)
	{
		return false;
	}
	f = pf_audio_output_format(&output);
	a->format = f;
	a->repeat = 1;
	while (a->repeat < (uint32_t)AUDIO_MAX_REPEAT && f.sample_rate / a->repeat > (uint32_t)C64_MAX_SAMPLE_RATE)
	{
		a->repeat += 1;
	}
	if (!audio_supported(&f) || f.channels == 0 || f.channels > (uint32_t)AUDIO_MAX_CHANNELS ||
	    f.sample_rate < (uint32_t)C64_MIN_SAMPLE_RATE || f.sample_rate % a->repeat != 0 ||
	    f.sample_rate / a->repeat > (uint32_t)C64_MAX_SAMPLE_RATE)
	{
		pf_audio_output_close(&output);
		return false;
	}
	a->sample_bytes = (pf_sample_format)f.sample_format == PF_SAMPLE_S16 ? 2u : 4u;
	c64_machine_set_audio_sample_rate(m, f.sample_rate / a->repeat);
	sys_mutex_lock_exclusive(&s->audio_lock);
	s->output = output;
	sys_mutex_unlock_exclusive(&s->audio_lock);
	a->open = true;
	return true;
}

static void audio_close(c64_session* s)
{
	pf_audio_output output;
	if (!s->audio.open)
	{
		return;
	}
	sys_mutex_lock_exclusive(&s->audio_lock);
	output = s->output;
	memset(&s->output, 0, sizeof s->output);
	sys_mutex_unlock_exclusive(&s->audio_lock);
	pf_audio_output_stop(&output);
	pf_audio_output_close(&output);
	s->audio.open = false;
}

static void audio_start(c64_session* s)
{
	if (!s->audio.started)
	{
		pf_audio_output_start(&s->output);
		s->audio.started = true;
	}
}

/* Converts the machine's samples to the device's format, a chunk at a time, into audio_bytes; their bytes. */
static size_t audio_convert(c64_session* s, const int16_t* pcm, size_t count)
{
	const session_audio* a = &s->audio;
	uint8_t* p = s->audio_bytes;
	size_t i;
	for (i = 0; i < count; ++i)
	{
		uint32_t r;
		for (r = 0; r < a->repeat; ++r)
		{
			uint32_t c;
			for (c = 0; c < a->format.channels; ++c)
			{
				const int16_t v = c < 2 ? pcm[i] : 0;
				switch ((pf_sample_format)a->format.sample_format)
				{
				case PF_SAMPLE_F32:
				{
					const float f = (float)v / 32768.0f;
					memcpy(p, &f, sizeof f);
					break;
				}
				case PF_SAMPLE_S32:
				{
					const int32_t w = (int32_t)v * 65536;
					memcpy(p, &w, sizeof w);
					break;
				}
				case PF_SAMPLE_S16: memcpy(p, &v, sizeof v); break;
				case PF_SAMPLE_NONE: break;
				}
				p += a->sample_bytes;
			}
		}
	}
	return (size_t)(p - s->audio_bytes);
}

/* Writes a frame's samples, waiting for room: what paces the machine to the device's clock. False once the device is
   lost or the machine is stopping. */
static bool audio_write(c64_session* s, const int16_t* pcm, size_t count)
{
	session_audio* a = &s->audio;
	size_t done = 0;
	while (done < count)
	{
		const size_t n = count - done < (size_t)AUDIO_CHUNK ? count - done : (size_t)AUDIO_CHUNK;
		const size_t bytes = audio_convert(s, pcm + done, n);
		size_t offset = 0;
		while (offset < bytes)
		{
			offset += pf_audio_output_write(&s->output, dd_view_u8_make(s->audio_bytes + offset, bytes - offset));
			if (offset >= bytes)
			{
				break;
			}
			audio_start(s);
			if (sys_atomic_load_u32(&s->stopping) != 0 || pf_audio_output_lost(&s->output))
			{
				return false;
			}
			(void)pf_audio_output_wait(&s->output, (uint32_t)AUDIO_WAIT_MS);
		}
		done += n;
	}
	a->queued += count * a->repeat;
	if (!a->started && (double)a->queued >= (double)a->format.sample_rate * audio_prime_seconds)
	{
		audio_start(s);
	}
	return !pf_audio_output_lost(&s->output);
}

/* ---- The thread -------------------------------------------------------------------------------------------------- */

static double now_seconds(void)
{
	return (double)sys_monotonic_ns() / 1e9;
}

static void finish(c64_session* s, c64_session_status status, dd_status why)
{
	sys_atomic_store_u32(&s->failure, (uint32_t)why);
	sys_atomic_store_u32(&s->status, (uint32_t)status);
}

static void run_machine(c64_session* s)
{
	c64_machine* m = own_machine(s);
	size_t samples = 0;
	bool has_audio;
	bool warping = true;
	uint32_t warp_frames = 0;
	uint32_t volume = UINT32_MAX;
	double next;
	const dd_slice_i16 pcm = {s->pcm, (size_t)C64_SESSION_FRAME_SAMPLES};
	dd_status status = c64_session_boot(s, m);
	if (sys_atomic_load_u32(&s->stopping) != 0)
	{
		finish(s, C64_SESSION_STOPPED, DD_OK);
		return;
	}
	if (status != DD_OK)
	{
		finish(s, C64_SESSION_FAILED, status);
		return;
	}
	has_audio = s->audio_wanted && audio_open(s, m);
	next = now_seconds();
	sys_atomic_store_u32(&s->status, (uint32_t)C64_SESSION_RUNNING);

	while (sys_atomic_load_u32(&s->stopping) == 0)
	{
		double wait;
		/* The boot and the load run unpaced and silent, as a tape's next part does; the program runs at the machine's
		   own speed. */
		if (warping != c64_machine_autostarting(m))
		{
			warping = !warping;
			c64_machine_set_audio_enabled(m, has_audio && !warping);
			next = now_seconds();
		}
		if (warping)
		{
			warp_frames += 1;
			(void)c64_session_frame(s, m, pcm, warp_frames % (uint32_t)WARP_FRAMES_PER_PICTURE == 0, &samples);
			continue;
		}
		(void)c64_session_frame(s, m, pcm, true, &samples);
		if (has_audio)
		{
			const uint32_t v = sys_atomic_load_u32(&s->volume);
			if (v != volume)
			{
				volume = v;
				pf_audio_output_set_volume(&s->output, (float)v / (float)VOLUME_SCALE);
			}
			if (audio_write(s, s->pcm, samples))
			{
				continue;
			}
			if (sys_atomic_load_u32(&s->stopping) != 0)
			{
				break;
			}
			/* The device went away: carry on, silent, by the clock. */
			audio_close(s);
			has_audio = false;
			c64_machine_set_audio_enabled(m, false);
			next = now_seconds();
		}
		next += frame_seconds;
		wait = next - now_seconds();
		if (wait > 0.001)
		{
			(void)sys_event_wait(&s->wake, (uint32_t)(wait * 1000.0) + 1u);
		}
		else if (wait < -0.25)
		{
			next = now_seconds();
		}
	}
	audio_close(s);
	finish(s, C64_SESSION_STOPPED, DD_OK);
}

static void session_thread(void* ctx)
{
	c64_session* s = (c64_session*)ctx;
	sys_thread_set_name(dd_string_cstr("emulator"));
	run_machine(s);
}

dd_status c64_session_start(c64_session* session)
{
	dd_status status;
	if (session->started || session->file != NULL)
	{
		return DD_EXISTS;
	}
	if (session->has_threads)
	{
		status = session->threads.start(session->threads.ctx, dd_string_cstr("emulator"), session_thread, session);
	}
	else
	{
		status = sys_thread_start(&session->thread, session_thread, session, NULL);
	}
	if (status == DD_OK)
	{
		session->started = true;
	}
	return status;
}

void c64_session_stop(c64_session* session)
{
	sys_atomic_store_u32(&session->stopping, 1);
	sys_event_set(&session->wake);
	sys_mutex_lock_exclusive(&session->audio_lock);
	if (session->output.native != 0)
	{
		pf_audio_output_wake(&session->output);
	}
	sys_mutex_unlock_exclusive(&session->audio_lock);
}

c64_session_status c64_session_state(const c64_session* session)
{
	switch (sys_atomic_load_u32(&session->status))
	{
	case C64_SESSION_RUNNING: return C64_SESSION_RUNNING;
	case C64_SESSION_FAILED: return C64_SESSION_FAILED;
	case C64_SESSION_STOPPED: return C64_SESSION_STOPPED;
	default: return C64_SESSION_STARTING;
	}
}

dd_status c64_session_failure(const c64_session* session)
{
	return dd_status_from_u32(sys_atomic_load_u32(&session->failure));
}

/* ---- The host's keys --------------------------------------------------------------------------------------------- */

static bool host_key_is_digit_or_letter(uint16_t key)
{
	return (key >= (uint16_t)'0' && key <= (uint16_t)'9') || (key >= (uint16_t)'A' && key <= (uint16_t)'Z');
}

bool c64_host_key_for(uint16_t key, c64_key* out)
{
	if (host_key_is_digit_or_letter(key))
	{
		return c64_key_for_character((uint32_t)key, out);
	}
	switch (key)
	{
	case PF_KEY_COMMA: *out = C64_KEY_COMMA; return true;
	case PF_KEY_PERIOD: *out = C64_KEY_PERIOD; return true;
	case PF_KEY_SLASH: *out = C64_KEY_SLASH; return true;
	case PF_KEY_SEMICOLON: *out = C64_KEY_SEMICOLON; return true;
	case PF_KEY_MINUS: *out = C64_KEY_MINUS; return true;
	case PF_KEY_EQUAL: *out = C64_KEY_PLUS; return true;
	case PF_KEY_GRAVE: *out = C64_KEY_LEFT_ARROW; return true;
	case PF_KEY_APOSTROPHE: *out = C64_KEY_COLON; return true;
	case PF_KEY_LEFT_BRACKET: *out = C64_KEY_AT; return true;
	case PF_KEY_RIGHT_BRACKET: *out = C64_KEY_ASTERISK; return true;
	case PF_KEY_BACKSLASH:
	case PF_KEY_OEM_102: *out = C64_KEY_UP_ARROW; return true;
	case PF_KEY_PAGE_DOWN: *out = C64_KEY_EQUALS; return true;
	case PF_KEY_END: *out = C64_KEY_POUND; return true;
	case PF_KEY_ENTER: *out = C64_KEY_RETURN; return true;
	case PF_KEY_SPACE: *out = C64_KEY_SPACE; return true;
	case PF_KEY_BACKSPACE:
	case PF_KEY_DELETE: *out = C64_KEY_INST_DEL; return true;
	case PF_KEY_INSERT: *out = C64_KEY_INSERT; return true;
	case PF_KEY_SHIFT: *out = C64_KEY_LEFT_SHIFT; return true;
	case PF_KEY_CONTROL: *out = C64_KEY_CTRL; return true;
	case PF_KEY_TAB: *out = C64_KEY_COMMODORE; return true;
	case PF_KEY_HOME: *out = C64_KEY_CLR_HOME; return true;
	/* Escape leaves the machine, so RUN/STOP is on Pause and F9. */
	case PF_KEY_PAUSE:
	case PF_KEY_F1 + 8: *out = C64_KEY_RUN_STOP; return true;
	case PF_KEY_F1: *out = C64_KEY_F1; return true;
	case PF_KEY_F1 + 1: *out = C64_KEY_F2; return true;
	case PF_KEY_F1 + 2: *out = C64_KEY_F3; return true;
	case PF_KEY_F1 + 3: *out = C64_KEY_F4; return true;
	case PF_KEY_F1 + 4: *out = C64_KEY_F5; return true;
	case PF_KEY_F1 + 5: *out = C64_KEY_F6; return true;
	case PF_KEY_F1 + 6: *out = C64_KEY_F7; return true;
	case PF_KEY_F1 + 7: *out = C64_KEY_F8; return true;
	default: return false;
	}
}

static uint8_t joystick_line(uint16_t key)
{
	switch (key)
	{
	case PF_KEY_UP: return (uint8_t)C64_JOYSTICK_UP;
	case PF_KEY_DOWN: return (uint8_t)C64_JOYSTICK_DOWN;
	case PF_KEY_LEFT: return (uint8_t)C64_JOYSTICK_LEFT;
	case PF_KEY_RIGHT: return (uint8_t)C64_JOYSTICK_RIGHT;
	case PF_KEY_SPACE: return (uint8_t)C64_JOYSTICK_FIRE;
	default: return 0;
	}
}

static void hold_c64_key(c64_session* s, const c64_host_key* held, bool pressed)
{
	c64_key key;
	c64_key_chord chord;
	uint32_t i;
	if (held->has_c64 == 0 || held->c64 >= (uint32_t)C64_KEY_COUNT)
	{
		return;
	}
	key = (c64_key)held->c64;
	chord = c64_key_positions(key);
	for (i = 0; i < chord.count && i < 2; ++i)
	{
		c64_session_key(s, chord.positions[i].row, chord.positions[i].col, pressed);
	}
}

/* The joystick lines the held keys press together: each key's own, so releasing one leaves the others' lines held. */
static uint8_t held_joystick(const c64_host_keys* keys)
{
	uint8_t lines = 0;
	uint32_t i;
	for (i = 0; i < keys->count; ++i)
	{
		lines = (uint8_t)(lines | keys->held[i].joystick);
	}
	return lines;
}

bool c64_host_keys_press(c64_host_keys* keys, c64_session* session, uint16_t key, bool repeat)
{
	c64_host_key held;
	c64_key c64;
	uint32_t i;
	/* RESTORE is not a held key but a pulse on the NMI line. */
	if (key == (uint16_t)PF_KEY_PAGE_UP)
	{
		if (!repeat)
		{
			c64_session_restore(session);
		}
		return true;
	}
	for (i = 0; i < keys->count; ++i)
	{
		if (keys->held[i].key == key)
		{
			return true;
		}
	}
	memset(&held, 0, sizeof held);
	held.key = key;
	held.joystick = joystick_line(key);
	/* Space is the joystick's fire and the C64's space bar both, so a title screen that waits for SPACE starts as one
	   that waits for fire does. */
	if ((held.joystick == 0 || key == (uint16_t)PF_KEY_SPACE) && c64_host_key_for(key, &c64))
	{
		held.has_c64 = 1;
		held.c64 = (uint32_t)c64;
	}
	if (held.joystick == 0 && held.has_c64 == 0)
	{
		return false;
	}
	if (keys->count >= (uint32_t)C64_HOST_KEYS_HELD)
	{
		return true;
	}
	hold_c64_key(session, &held, true);
	keys->held[keys->count] = held;
	keys->count += 1;
	if (held.joystick != 0)
	{
		keys->joystick = held_joystick(keys);
		c64_session_joystick(session, keys->joystick);
	}
	return true;
}

/* Lets go of held key i, moving the last held into its place. */
static void release_at(c64_host_keys* keys, c64_session* session, uint32_t i)
{
	const c64_host_key held = keys->held[i];
	keys->count -= 1;
	keys->held[i] = keys->held[keys->count];
	hold_c64_key(session, &held, false);
	if (held.joystick != 0)
	{
		keys->joystick = held_joystick(keys);
		c64_session_joystick(session, keys->joystick);
	}
}

void c64_host_keys_release(c64_host_keys* keys, c64_session* session, uint16_t key)
{
	uint32_t i;
	for (i = 0; i < keys->count; ++i)
	{
		if (keys->held[i].key == key)
		{
			release_at(keys, session, i);
			return;
		}
	}
}

void c64_host_keys_sync(c64_host_keys* keys, c64_session* session)
{
	uint32_t i = 0;
	while (i < keys->count)
	{
		if (pf_key_down(keys->held[i].key))
		{
			i += 1;
		}
		else
		{
			release_at(keys, session, i);
		}
	}
}

void c64_host_keys_release_all(c64_host_keys* keys, c64_session* session)
{
	uint32_t i;
	for (i = 0; i < keys->count; ++i)
	{
		hold_c64_key(session, &keys->held[i], false);
	}
	keys->count = 0;
	keys->joystick = 0;
	c64_session_joystick(session, 0);
}
