/* lib64 by Zac Walker
 *
 * -test: app8bit checks itself in its own offscreen window and prints a PASS or FAIL line for each check, then a count,
 * and ends 0 when every check passed. Its steps run from the screen's timer, a step waiting where it must for the
 * emulator's thread to have run the frames it needs - the loop is the platform's, so nothing here waits on it. Keys go
 * in as the system's would, through the window; the sound's pacing is checked against a fake stream.
 */

#include "app.h"

#include "libdesktop/draw/textures.h"
#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/file.h"
#include "libdesktop/sys/path.h"
#include "libdesktop/sys/time.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	WAIT_SECONDS = 30 /* generous: a machine busy with builds can starve the emulator's thread */
};

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

static void check(app8_state* a, bool ok, const char* what)
{
	char line[320];
	a->test_checks += 1;
	if (!ok)
	{
		a->test_failures += 1;
	}
	(void)snprintf(line, sizeof line, "%s %s\n", ok ? "PASS" : "FAIL", what);
	app8_print(cstr(line));
}

static uint64_t frames(const app8_state* a)
{
	return (uint64_t)sys_atomic_load_uptr(&a->emu_frames);
}

/* The next step waits until the emulator's thread has run n more frames, or the wait has gone on too long. */
static void wait_frames(app8_state* a, uint64_t n)
{
	a->test_target = frames(a) + n;
	a->test_deadline = (double)sys_monotonic_ns() / 1e9 + WAIT_SECONDS;
}

/* A frame already running when the input changed read the old input, so a check waits for the end of one that started
   after the change. */
static void wait_next_frame(app8_state* a)
{
	wait_frames(a, 2);
}

static void send_key(uint16_t key, uint16_t mods, bool down)
{
	pf_input in;
	memset(&in, 0, sizeof in);
	in.kind = (uint8_t)(down ? PF_IN_KEY_DOWN : PF_IN_KEY_UP);
	in.key = key;
	in.mods = mods;
	(void)pf_window_input(APP8_WINDOW, &in, NULL);
}

static bool key_held(app8_state* a, uint32_t row, uint32_t col)
{
	bool held;
	sys_mutex_lock_exclusive(&a->machine_lock);
	held = c64_machine_key_held(a->machine, row, col);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	return held;
}

static uint8_t joystick(app8_state* a, uint32_t port)
{
	uint8_t bits;
	sys_mutex_lock_exclusive(&a->machine_lock);
	bits = c64_machine_joystick(a->machine, port);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	return bits;
}

static bool any_pixel(const uint32_t* pixels, size_t count)
{
	size_t i;
	for (i = 0; i < count; ++i)
	{
		if ((pixels[i] & 0x00FFFFFFu) != 0)
		{
			return true;
		}
	}
	return false;
}

/* ---- The fake stream --------------------------------------------------------------------------------------------- */

static bool fake_can_write(void* ctx)
{
	const app8_state* a = (const app8_state*)ctx;
	return a->test_sink.queued < a->test_sink.capacity;
}

static bool fake_write(void* ctx, dd_view_u8 block)
{
	app8_state* a = (app8_state*)ctx;
	if (!fake_can_write(ctx) || block.len == 0)
	{
		return false;
	}
	if (a->test_sink.reject_next)
	{
		a->test_sink.reject_next = false;
		return false;
	}
	a->test_sink.queued += 1;
	a->test_sink.last_block = block.len;
	return true;
}

static void fake_stop(void* ctx)
{
	app8_state* a = (app8_state*)ctx;
	a->test_sink.queued = 0;
	a->test_sink.last_block = 0;
}

/* The pacer and the sound's submission against a stream of one block, on a machine of the test's own. */
static void check_audio(app8_state* a)
{
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	int16_t* pcm = (int16_t*)dd_arena_array(&a->scratch, APP8_PCM, sizeof(int16_t), _Alignof(int16_t));
	app8_pacer pacer;
	c64_config config;
	c64_machine* m = NULL;
	size_t left = 0;
	bool due_once;
	bool submitted;
	memset(&a->test_sink, 0, sizeof a->test_sink);
	a->test_sink.capacity = 1;
	a->test_audio.can_write = fake_can_write;
	a->test_audio.write = fake_write;
	a->test_audio.stop = fake_stop;
	a->test_audio.ctx = a;
	memset(&config, 0, sizeof config);
	config.roms = a->roms;
	if (pcm == NULL || c64_machine_create(&config, a->alloc, &m) != DD_OK)
	{
		check(a, false, "the sound's checks have a machine of their own");
		dd_arena_restore(&a->scratch, mark);
		return;
	}
	app8_pacer_init(&pacer, app8_frames_per_second, &a->test_audio);
	c64_machine_set_audio_enabled(m, true);
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	due_once = app8_pacer_due(&pacer, 0.0) == 1;
	check(a, due_once, "a frame is due while the stream has room");
	check(a, app8_audio_submit(&a->test_audio, m, pcm, 0) == APP8_SUBMIT_GENERATE_FAILED && a->test_sink.queued == 0,
	      "a refused audio buffer reports the generation failure without queuing a block");
	submitted = app8_audio_submit(&a->test_audio, m, pcm, APP8_PCM) == APP8_SUBMIT_DONE;
	check(a, submitted && a->test_sink.last_block > 0, "audio adapter writes one generated PCM block");
	/* A frame's sound is generated once: what generate_audio gives after a submit says whether the submit took it. */
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	{
		const bool none_due = app8_pacer_due(&pacer, 1.0) == 0;
		const bool not_ready = app8_audio_submit(&a->test_audio, m, pcm, APP8_PCM) == APP8_SUBMIT_NOT_READY;
		const bool kept = c64_machine_generate_audio(m, (dd_slice_i16){pcm, (size_t)APP8_PCM}, &left) == DD_OK;
		check(a, none_due && not_ready && kept && left > 0,
		      "full audio ring holds the next frame and does not advance the SID clock");
	}
	a->test_sink.queued = a->test_sink.queued > 0 ? a->test_sink.queued - 1 : 0;
	check(a, app8_pacer_due(&pacer, 0.0) == 1, "a frame is due again once a block drains");
	c64_machine_exec(m, C64_PAL_CYCLES_PER_FRAME);
	a->test_sink.reject_next = true;
	left = 1;
	{
		const bool rejected = app8_audio_submit(&a->test_audio, m, pcm, APP8_PCM) == APP8_SUBMIT_REJECTED;
		const bool taken = c64_machine_generate_audio(m, (dd_slice_i16){pcm, (size_t)APP8_PCM}, &left) == DD_OK;
		check(a, rejected && taken && left == 0, "audio adapter reports a write refused after can_write");
	}
	c64_machine_destroy(m, a->alloc);
	dd_arena_restore(&a->scratch, mark);
}

/* ---- The steps --------------------------------------------------------------------------------------------------- */

static void check_window(app8_state* a)
{
	ui_window* w = pf_window_ui(APP8_WINDOW);
	pf_window_info info;
	const ld_rectf bounds = a->screen_view.canvas.control.bounds;
	const float scale = a->screen_view.view.scale > 0.0f ? a->screen_view.view.scale : 1.0f;
	ld_rect canvas;
	ld_rect picture;
	int32_t multiple;
	const dd_image_view* screen = draw_textures_get(pf_textures(), a->screen_texture);
	const dd_image_view* panel = draw_textures_get(pf_textures(), a->panel_texture);
	const ui_command* exit_command = app8_command_named("file_exit");
	const ui_command* pause = app8_command_named("machine_pause");
	const ui_command* joystick1 = app8_command_named("input_joystick_1");
	const ui_command* panel_command = app8_command_named("view_debug_panel");
	const uint32_t checkable = (uint32_t)(UI_COMMAND_CHECKABLE | UI_COMMAND_RADIO);
	memset(&info, 0, sizeof info);
	check(a, pf_window_get(APP8_WINDOW, &info) == DD_OK && info.size.width > 0 && info.size.height > 0,
	      "offscreen window reports a client area");
	check(a, !a->settings_available, "headless test leaves user settings untouched");
	check(a, w != NULL && ui_window_slot_shown(w, APP8_SLOT_SIMPLE) && !ui_window_slot_shown(w, APP8_SLOT_ADVANCED),
	      "the Simple debugger's panel shows beside the screen");
	canvas.left = (int32_t)(bounds.x * scale);
	canvas.top = (int32_t)(bounds.y * scale);
	canvas.right = canvas.left + (int32_t)(bounds.width * scale);
	canvas.bottom = canvas.top + (int32_t)(bounds.height * scale);
	picture = app8_picture_rect(canvas);
	multiple = (picture.right - picture.left) / C64_FRAME_WIDTH;
	check(a,
	      multiple >= 1 && picture.right - picture.left == C64_FRAME_WIDTH * multiple &&
	          picture.bottom - picture.top == C64_FRAME_HEIGHT * multiple,
	      "picture is scaled by a whole multiple");
	check(a,
	      picture.left >= canvas.left && picture.top >= canvas.top && picture.right <= canvas.right &&
	          picture.bottom <= canvas.bottom,
	      "picture is letterboxed inside its canvas");
	check(a,
	      screen != NULL && screen->width == C64_FRAME_WIDTH && screen->height == C64_FRAME_HEIGHT && panel != NULL &&
	          panel->width == APP8_PANEL_W && panel->height == APP8_PANEL_H,
	      "textures cover the framebuffer and the debug panel");
	check(a, any_pixel(a->frames[a->frame_read].pixels, APP8_PIXELS) && a->panel_text_h > 0 && a->panel_text_len > 0,
	      "framebuffer and debug panel reach their pictures");
	/* A panel too narrow for its lines at twice their size shows them smaller rather than cut off. */
	check(a,
	      app8_panel_scale((APP8_PANEL_COLUMNS * 8 + 2) * 2 - 1, 1000, 2) == 1 &&
	          app8_panel_scale((APP8_PANEL_COLUMNS * 8 + 2) * 2, 2000, 2) == 2,
	      "the debug panel's text shrinks to fit its panel, and only then");
	check(a, exit_command != NULL && exit_command->tier == UI_AGENT_TIER_REFUSED,
	      "Exit is refused to an agent and left to the user");
	check(a, app8_command_named("machine_reset") != NULL && pause != NULL, "Reset and Pause are the Machine menu's");
	check(a,
	      pause != NULL && (pause->flags & checkable) != 0 && joystick1 != NULL &&
	          (joystick1->flags & checkable) != 0 && panel_command != NULL && (panel_command->flags & checkable) != 0,
	      "options are checkable while unchecked");
}

/* A .p00 is the program it wraps, started as a .prg is: loaded, then run - with SYS for this one, which loads above
   BASIC and leaves 42 at $02. */
static void start_p00(app8_state* a)
{
	static const uint8_t program[] = {0x00, 0xC0, 0xA9, 0x2A, 0x85, 0x02, 0x60};
	uint8_t bytes[26 + sizeof program];
	char temp[1024];
	dd_string folder;
	dd_string why;
	sys_open_mode mode;
	sys_file file;
	size_t done = 0;
	int n;
	memset(bytes, 0, sizeof bytes);
	memcpy(bytes, "C64File", 7);
	memcpy(bytes + 26, program, sizeof program);
	a->test_p00[0] = 0;
	if (sys_folder_path(SYS_FOLDER_TEMP, dd_slice_u8_make((uint8_t*)temp, sizeof temp), &folder, NULL) != DD_OK)
	{
		return;
	}
	n = snprintf(a->test_p00, sizeof a->test_p00, "%.*s/lib64-app-test-%" PRIu64 ".p00", (int)folder.len,
	             (const char*)folder.p, sys_monotonic_ns());
	if (n <= 0 || (size_t)n >= sizeof a->test_p00)
	{
		a->test_p00[0] = 0;
		return;
	}
	memset(&mode, 0, sizeof mode);
	mode.access = (uint32_t)SYS_ACCESS_WRITE;
	mode.disposition = SYS_CREATE_ALWAYS;
	mode.share = (uint32_t)SYS_SHARE_READ;
	memset(&file, 0, sizeof file);
	if (sys_file_open(cstr(a->test_p00), mode, &file, NULL) != DD_OK)
	{
		a->test_p00[0] = 0;
		return;
	}
	(void)sys_file_write_at(&file, 0, dd_view_u8_make(bytes, sizeof bytes), &done, NULL);
	sys_file_close(&file);
	why = app8_load_file(cstr(a->test_p00));
	a->test_p00_failed = why.len != 0;
}

static void check_p00(app8_state* a)
{
	uint8_t answer;
	sys_mutex_lock_exclusive(&a->machine_lock);
	answer = c64_machine_peek(a->machine, 0x02);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	check(a, a->test_p00[0] != 0 && !a->test_p00_failed && a->media_kind == (uint32_t)C64_MEDIA_PROGRAM && answer == 42,
	      "a .p00 starts as the program it holds");
	if (a->test_p00[0] != 0)
	{
		(void)sys_path_delete(cstr(a->test_p00), NULL);
	}
}

/* Restore, a held key's repeats, and the keys' release as the keyboard goes: none waits on a frame. */
static void check_immediate_keys(app8_state* a)
{
	bool nmi;
	bool paused_once;
	c64_debug_snapshot s;
	sys_atomic_store_u32(&a->paused, 1);
	check(a, app8_key(UI_KEY_PAGE_UP, 0, true), "Page Up reaches the app key handler");
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_flush_keys(a->machine);
	c64_machine_capture_debug(a->machine, &s);
	nmi = s.nmi_pending;
	sys_mutex_unlock_exclusive(&a->machine_lock);
	check(a, nmi, "Page Up pulses RESTORE through the app");
	(void)app8_key(UI_KEY_PAGE_UP, 0, false);
	check(a, !a->restore_sent, "Page Up's release readies RESTORE again");
	sys_atomic_store_u32(&a->paused, 0);

	(void)app8_key(UI_KEY_F1 + 8, 0, true);
	(void)app8_key(UI_KEY_F1 + 8, UI_MOD_REPEAT, true);
	paused_once = sys_atomic_load_u32(&a->paused) != 0;
	(void)app8_key(UI_KEY_F1 + 8, 0, false);
	(void)app8_key(UI_KEY_F1 + 8, 0, true);
	(void)app8_key(UI_KEY_F1 + 8, 0, false);
	check(a, paused_once && sys_atomic_load_u32(&a->paused) == 0, "a held F9 pauses once, and its next press resumes");
}

/* The splitter's place is the slot's size, which the user drags and the settings keep; the panel's lines shrink to
   fit it. */
static void check_splitter(app8_state* a)
{
	ui_window* w = pf_window_ui(APP8_WINDOW);
	float size;
	if (w == NULL)
	{
		check(a, false, "the debug panel's splitter is the window's");
		return;
	}
	ui_window_set_slot_size(w, APP8_SLOT_SIMPLE, (float)APP8_SIMPLE_DEFAULT / 2.0f);
	size = ui_window_slot_size(w, APP8_SLOT_SIMPLE);
	check(a, size < (float)APP8_SIMPLE_DEFAULT && size >= (float)APP8_SIMPLE_MIN,
	      "the splitter narrows the debug panel below its default, and no further than its lines need");
	ui_window_set_slot_size(w, APP8_SLOT_SIMPLE, (float)APP8_SIMPLE_DEFAULT);
}

static void check_modes(app8_state* a)
{
	ui_window* w = pf_window_ui(APP8_WINDOW);
	app8_set_mode(APP8_PLAY);
	check(a, w != NULL && !ui_window_slot_shown(w, APP8_SLOT_SIMPLE) && !ui_window_slot_shown(w, APP8_SLOT_ADVANCED),
	      "Play mode hides both debugger panels");
	app8_set_mode(APP8_ADVANCED);
	check(a,
	      w != NULL && !ui_window_slot_shown(w, APP8_SLOT_SIMPLE) && ui_window_slot_shown(w, APP8_SLOT_ADVANCED) &&
	          ui_view_shown(&a->bench_view.view) && sys_atomic_load_u32(&a->overlays) != 0,
	      "Advanced mode shows the workbench and the picture's overlays");
	(void)app8_run_command(APP8_CMD_VIEW_CYCLE);
	check(a, (app8_mode)sys_atomic_load_u32(&a->mode) == APP8_PLAY, "the debug mode's cycle wraps Advanced -> Play");
	(void)app8_run_command(APP8_CMD_VIEW_CYCLE);
	check(a, (app8_mode)sys_atomic_load_u32(&a->mode) == APP8_SIMPLE, "the debug mode's cycle advances Play -> Simple");
}

static void check_frame_delivery(app8_state* a)
{
	ui_view* view = &a->screen_view.view;
	ui_event post = {.type = UI_EV_POSTED};
	const ui_event refresh = {.type = UI_EV_TIMER, .id = APP8_TIMER_REFRESH};
	const uint64_t before = a->presented;
	const uint32_t pause_index = APP8_CMD_PAUSE - 1;
	app8_thread_stop();
	sys_atomic_store_u32(&a->paused, 0);
	app8_update_commands();
	sys_mutex_lock_exclusive(&a->machine_lock);
	app8_capture_frame_locked();
	sys_mutex_unlock_exclusive(&a->machine_lock);
	sys_atomic_store_u32(&a->paused, 1);
	sys_atomic_store_u32(&a->trap_paused, 1);

	post.in.posted.token = APP8_POST_FRAME;
	post.in.posted.generation = view->generation - 1;
	(void)view->fn(view->app, view, &post, NULL);
	check(a, a->presented == before && (a->command_states[pause_index] & UI_COMMAND_CHECKED) == 0,
	      "a stale frame notification neither presents the frame nor announces a breakpoint pause");
	(void)view->fn(view->app, view, &refresh, NULL);
	check(a, a->presented == before + 1 && (a->command_states[pause_index] & UI_COMMAND_CHECKED) != 0,
	      "refresh presents the frame and announces the breakpoint pause even without a current post");

	sys_mutex_lock_exclusive(&a->machine_lock);
	app8_capture_frame_locked();
	app8_capture_frame_locked();
	sys_mutex_unlock_exclusive(&a->machine_lock);
	post.in.posted.generation = view->generation;
	(void)view->fn(view->app, view, &post, NULL);
	(void)view->fn(view->app, view, &post, NULL);
	check(a, a->presented == before + 2, "current notifications present the newest frame once");

	/* The tune stopped, but its frame has not yet delivered that fact to the UI. */
	a->media_kind = (uint32_t)C64_MEDIA_SID;
	sys_atomic_store_u32(&a->sid_playing, 0);
	sys_atomic_store_u32(&a->sid_stopped_generation, sys_atomic_load_u32(&a->media_generation));
	sys_atomic_store_u32(&a->sid_stopped, 1);
	app8_reset_machine();
	(void)view->fn(view->app, view, &refresh, NULL);
	check(a, a->media_kind == (uint32_t)C64_MEDIA_UNKNOWN && a->media[0] == 0,
	      "reset clears a tune whose stop notification has not arrived yet");
}

static void check_audio_recovery(app8_state* a)
{
	bool oversized;
	size_t next;
	sys_mutex_lock_exclusive(&a->machine_lock);
	c64_machine_set_audio_enabled(a->machine, true);
	c64_machine_exec(a->machine, 30 * C64_PAL_CYCLES_PER_FRAME);
	oversized = c64_machine_audio_samples(a->machine) > APP8_PCM;
	app8_discard_audio_locked();
	c64_machine_exec_frame(a->machine);
	next = c64_machine_audio_samples(a->machine);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	check(a, oversized && next > 0 && next <= APP8_PCM, "audio recovers after discarding an oversized debugger step");
}

static void check_startup_switches(app8_state* a)
{
	char app[] = "app8bit";
	char empty[] = "";
	char mcp[] = "-mcp";
	char test[] = "-test";
	char visible[] = "-mcp-ui:visible";
	char hidden[] = "-mcp-ui:hidden";
	char* args[66];
	args[0] = app;
	args[1] = mcp;
	args[2] = visible;
	for (size_t i = 3; i < sizeof args / sizeof args[0]; ++i)
	{
		args[i] = empty;
	}
	check(a, !app8_unseen_run(66, args), "an explicitly visible session may open the app data folder");
	args[65] = hidden;
	check(a, app8_unseen_run(66, args), "a late offscreen switch keeps the app data folder unopened");
	args[65] = test;
	check(a, app8_unseen_run(66, args), "a late test switch keeps the app data folder unopened");
}

static void finish(app8_state* a)
{
	char line[160];
	(void)snprintf(line, sizeof line, "lib64 app headless: %" PRIu32 " checks, %" PRIu32 " failed\n", a->test_checks,
	               a->test_failures);
	app8_print(cstr(line));
	a->exit_code = a->test_failures == 0 ? 0 : 1;
	(void)ui_view_timer(&a->screen_view.view, APP8_TIMER_TEST, 0);
	pf_quit(a->exit_code);
}

void app8_test_begin(void)
{
	app8_state* a = app8();
	a->test_step = 0;
	a->test_checks = 0;
	a->test_failures = 0;
	a->test_target = 0;
}

void app8_test_tick(void)
{
	app8_state* a = app8();
	ui_window* w = pf_window_ui(APP8_WINDOW);
	const double now = (double)sys_monotonic_ns() / 1e9;
	if (a->test_target != 0 && frames(a) < a->test_target && now < a->test_deadline)
	{
		return;
	}
	a->test_waited = a->test_target == 0 || frames(a) >= a->test_target;
	a->test_target = 0;
	switch (a->test_step)
	{
	case 0:
		check(a, a->thread_started, "offscreen emulation worker starts");
		wait_frames(a, 120);
		break;
	case 1:
		check(a, a->test_waited, "background worker publishes PAL frames");
		check_window(a);
		start_p00(a);
		wait_frames(a, 25);
		break;
	case 2:
		check_p00(a);
		a->test_presented = a->presented;
		a->test_version = draw_textures_version(pf_textures(), a->screen_texture);
		wait_frames(a, 10);
		break;
	case 3:
	{
		const dd_image_view* screen = draw_textures_get(pf_textures(), a->screen_texture);
		check(a, a->presented > a->test_presented, "each new frame is presented again");
		check(a, draw_textures_version(pf_textures(), a->screen_texture) != a->test_version,
		      "each new frame replaces the screen's texture in place");
		check(a, screen != NULL && screen->format == DD_PIXEL_BGRX8, "screen texture uses opaque RGB pixels");
		a->end_session_saved = false;
		app8_system_heard(NULL, PF_SYS_SESSION_ENDING);
		check(a, a->end_session_saved, "end-session callback saves window settings");
		/* Keys go through the window, which hands them on once this callback returns. */
		app8_set_arrows(APP8_CURSOR);
		send_key('A', 0, true);
		wait_next_frame(a);
		break;
	}
	case 4:
		check(a, a->held_count == 1, "keyboard app accepts a C64 matrix key");
		check(a, key_held(a, 1, 2), "keyboard app queues a C64 matrix press");
		send_key('A', 0, false);
		wait_next_frame(a);
		break;
	case 5:
		check(a, !key_held(a, 1, 2), "key release lets go of the C64 matrix key");
		send_key(UI_KEY_F1, 0, true);
		wait_next_frame(a);
		break;
	case 6:
		check(a, a->held_count == 1, "F1 reaches the C64 key map");
		check(a, key_held(a, 0, 4), "F1 presses the C64 F1 matrix key");
		send_key(UI_KEY_F1, 0, false);
		wait_next_frame(a);
		break;
	case 7:
		check(a, !key_held(a, 0, 4), "key release lets go of the C64 F1 key");
		send_key('A', 0, true);
		wait_next_frame(a);
		break;
	case 8:
		/* The keyboard leaving the screen - for a menu, a dialog, another view - lets go of the C64's keys. */
		if (w != NULL)
		{
			ui_window_set_focus(w, &a->menu_view.view);
		}
		wait_next_frame(a);
		break;
	case 9:
		check(a, a->held_count == 0 && !key_held(a, 1, 2), "losing the keyboard lets go of the C64's keys");
		if (w != NULL)
		{
			ui_window_set_focus(w, &a->screen_view.view);
		}
		check_immediate_keys(a);
		app8_set_arrows(APP8_JOYSTICK1);
		send_key(UI_KEY_UP, 0, true);
		wait_next_frame(a);
		break;
	case 10:
		check(a, (sys_atomic_load_u32(&a->joystick) & C64_JOYSTICK_UP) != 0, "joystick direction reaches the app");
		check(a, (joystick(a, 1) & C64_JOYSTICK_UP) != 0, "joystick mode preserves a short directional tap");
		send_key(UI_KEY_UP, 0, false);
		wait_next_frame(a);
		break;
	case 11:
		check(a, (joystick(a, 1) & C64_JOYSTICK_UP) == 0, "joystick release reaches the emulated port");
		app8_set_arrows(APP8_CURSOR);
		check_audio(a);
		check_splitter(a);
		check_modes(a);
		check_frame_delivery(a);
		check_audio_recovery(a);
		check_startup_switches(a);
		finish(a);
		break;
	default: return;
	}
	a->test_step += 1;
}
