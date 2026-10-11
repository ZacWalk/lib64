/* lib64 by Zac Walker
 *
 * The agent's tools that open, list, type, wait, drive the joysticks and the SID, step and run scripts, each answering
 * as docs/mcp.md says - words, and a structure - with what the window shows after those that act. A tool that waits
 * leaves a condition with the session (ui_agent_call_answer_when), its terms in one of the app's wait slots.
 */

#include "app.h"

#include "libdesktop/sys/atomic.h"
#include "libdesktop/sys/time.h"
#include "libdesktop/text/compare.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum
{
	SCRIPT_INPUTS = 1024,
	SCRIPT_POKES = 256,
	SCRIPT_POKE_BYTES = 65536,
	SCRIPT_PROBES = 64,
	SCRIPT_SAMPLES = 200,
	HOT_SLOTS = 16384 /* the profile's symbols, hashed: a power of two */
};

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

static const dd_string none = {NULL, 0};

static dd_string arg_text(const ui_agent_call* call, const char* name, const char* fallback)
{
	return ui_agent_arg_text(call, cstr(name), fallback != NULL ? cstr(fallback) : none);
}

static double arg_number(const ui_agent_call* call, const char* name, double fallback)
{
	double value = fallback;
	if (!ui_agent_arg_number(call, cstr(name), &value))
	{
		return fallback;
	}
	return value;
}

static bool has(const ui_agent_call* call, const char* name)
{
	return ui_agent_arg_has(call, cstr(name));
}

static bool is(dd_string text, const char* word)
{
	const size_t n = strlen(word);
	return text.len == n && (n == 0 || memcmp(text.p, word, n) == 0);
}

static void fail(ui_agent_result* r, const char* text)
{
	ui_agent_result_fail(r, cstr(text));
}

/* A line of the answer's words, after a line break where words came before it. */
static void say_line(ui_agent_result* r, bool* said, const char* text)
{
	if (*said)
	{
		app8_say(r, "\n");
	}
	app8_say(r, text);
	*said = true;
}

static uint8_t upper(uint8_t c)
{
	return c >= 'a' && c <= 'z' ? (uint8_t)(c - 32) : c;
}

static bool contains_ignoring_case(dd_string hay, dd_string needle)
{
	size_t i;
	if (needle.len == 0)
	{
		return true;
	}
	for (i = 0; i + needle.len <= hay.len; ++i)
	{
		size_t k = 0;
		while (k < needle.len && upper(hay.p[i + k]) == upper(needle.p[k]))
		{
			k += 1;
		}
		if (k == needle.len)
		{
			return true;
		}
	}
	return false;
}

static double now_seconds(void)
{
	return (double)sys_monotonic_ns() / 1e9;
}

static uint32_t to_ms(double seconds)
{
	return seconds <= 0.0 ? 0u : (seconds >= 4.0e6 ? 4000000000u : (uint32_t)(seconds * 1000.0));
}

static const char* sid_name(uint32_t model)
{
	return model == (uint32_t)C64_SID_MOS8580 ? "8580" : "6581";
}

/* ---- Waits ------------------------------------------------------------------------------------------------------- */

static app8_wait* wait_take(app8_wait_kind kind)
{
	app8_state* a = app8();
	uint32_t i;
	for (i = 0; i < APP8_WAITS; ++i)
	{
		if (a->waits[i].kind == (uint32_t)APP8_WAIT_FREE)
		{
			memset(&a->waits[i], 0, sizeof a->waits[i]);
			a->waits[i].kind = (uint32_t)kind;
			return &a->waits[i];
		}
	}
	return NULL;
}

static void wait_free(app8_wait* w)
{
	w->kind = (uint32_t)APP8_WAIT_FREE;
}

static bool autostarting(void)
{
	app8_state* a = app8();
	bool busy;
	sys_mutex_lock_exclusive(&a->machine_lock);
	busy = c64_machine_autostarting(a->machine);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	return busy;
}

static bool typed_ready(void* ctx)
{
	(void)ctx;
	return !autostarting();
}

static void typed_answer(void* ctx, bool ready, ui_agent_result* result)
{
	if (ready)
	{
		app8_answer_view(result, 1);
	}
	else
	{
		fail(result, "The C64 has not taken the text: it is paused, and Machine > Pause carries on.");
	}
	wait_free((app8_wait*)ctx);
}

static bool screen_ready(void* ctx)
{
	app8_state* a = app8();
	const app8_wait* w = (const app8_wait*)ctx;
	if (w->has_frames && (uint64_t)sys_atomic_load_uptr(&a->emu_frames) < w->target_frame)
	{
		return false;
	}
	if (w->autostart_done && autostarting())
	{
		return false;
	}
	if (w->text[0] != 0 || w->gone[0] != 0)
	{
		uint8_t storage[2048];
		dd_string screen;
		bool shown;
		bool gone;
		sys_mutex_lock_exclusive(&a->machine_lock);
		screen = app8_screen_text_locked(dd_slice_u8_make(storage, sizeof storage));
		shown = w->text[0] == 0 || contains_ignoring_case(screen, cstr(w->text));
		gone = w->gone[0] == 0 || !contains_ignoring_case(screen, cstr(w->gone));
		sys_mutex_unlock_exclusive(&a->machine_lock);
		return shown && gone;
	}
	return true;
}

static void screen_answer(void* ctx, bool ready, ui_agent_result* result)
{
	app8_answer_view(result, ready ? 1 : 0);
	wait_free((app8_wait*)ctx);
}

static bool held_ready(void* ctx)
{
	return now_seconds() >= ((const app8_wait*)ctx)->deadline;
}

static void held_answer(void* ctx, bool ready, ui_agent_result* result)
{
	app8_wait* w = (app8_wait*)ctx;
	(void)ready;
	wait_free(w);
	app8_publish_agent_joy();
	app8_answer_view(result, -1);
}

/* ---- c64_open ---------------------------------------------------------------------------------------------------- */

static void open_failed(ui_agent_result* r, const app8_outcome* out)
{
	txt_json_writer* j;
	char line[400];
	uint32_t i;
	if (out->asm_error_count == 0)
	{
		fail(r, out->error);
		return;
	}
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_bool(j, "ok", false);
	app8_json_key(j, "errors");
	txt_json_writer_array(j);
	(void)snprintf(line, sizeof line, "Assembly failed (%" PRIu32 " error%s):", out->asm_error_count,
	               out->asm_error_count == 1 ? "" : "s");
	fail(r, line);
	for (i = 0; i < out->asm_error_count && i < APP8_ASM_ERRORS; ++i)
	{
		const app8_asm_error* e = &out->asm_errors[i];
		txt_json_writer_object(j);
		app8_json_text(j, "file", e->file);
		app8_json_int(j, "line", e->line);
		app8_json_text(j, "message", e->message);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  %s:%" PRId32 ": %s", e->file, e->line, e->message);
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
}

static void open_succeeded(ui_agent_result* r, const app8_outcome* out, app8_start start)
{
	txt_json_writer* j = ui_agent_result_json(r);
	char line[APP8_PATH + 64];
	bool said = false;
	uint32_t i;
	txt_json_writer_object(j);
	app8_json_bool(j, "ok", true);
	if (out->assembled)
	{
		app8_json_int(j, "origin", out->origin);
		app8_json_hex(j, "origin_hex", out->origin);
		app8_json_int(j, "size", (int64_t)out->assembled_bytes);
		app8_json_int(j, "symbol_count", (int64_t)out->symbol_count);
		app8_json_key(j, "segments");
		txt_json_writer_array(j);
		for (i = 0; i < out->segment_count && i < APP8_SEGMENTS; ++i)
		{
			const app8_segment_note* s = &out->segments[i];
			const uint16_t end = (uint16_t)(s->origin + (s->size == 0 ? 0 : s->size - 1));
			txt_json_writer_object(j);
			app8_json_int(j, "origin", s->origin);
			app8_json_hex(j, "origin_hex", s->origin);
			app8_json_int(j, "end", end);
			app8_json_hex(j, "end_hex", end);
			app8_json_int(j, "size", s->size);
			txt_json_writer_end_object(j);
		}
		txt_json_writer_end_array(j);
		(void)snprintf(line, sizeof line, "Assembled %zu bytes at $%04X (%" PRIu32 " segment%s, %zu symbols)",
		               out->assembled_bytes, out->origin, out->segment_count, out->segment_count == 1 ? "" : "s",
		               out->symbol_count);
		say_line(r, &said, line);
	}
	else if (out->symbol_count > 0)
	{
		app8_json_int(j, "symbol_count", (int64_t)out->symbol_count);
	}
	if (out->exported_prg[0] != 0)
	{
		app8_json_text(j, "exported_prg", out->exported_prg);
		(void)snprintf(line, sizeof line, "Exported PRG: %s", out->exported_prg);
		say_line(r, &said, line);
	}
	if (out->rebound_traps > 0 || out->unresolved_count > 0)
	{
		app8_json_int(j, "rebound_traps", out->rebound_traps);
		app8_json_key(j, "unresolved_traps");
		txt_json_writer_array(j);
		for (i = 0; i < out->unresolved_count && i < APP8_UNRESOLVED; ++i)
		{
			txt_json_writer_text(j, cstr(out->unresolved[i]));
		}
		txt_json_writer_end_array(j);
	}
	if (c64_debug_event_stopped(out->stop))
	{
		app8_json_key(j, "stop");
		app8_write_stop(j, &out->stop, line, sizeof line);
		say_line(r, &said, line);
	}
	if (start != APP8_START_ASSEMBLE_ONLY)
	{
		if (said)
		{
			app8_say(r, "\n");
		}
		app8_agent_view(j, &r->text, 20);
	}
	txt_json_writer_end_object(j);
}

void app8_tool_open(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const bool reload = ui_agent_arg_flag(call, cstr("reload"), false);
	const dd_string path = arg_text(call, "path", NULL);
	const dd_string source = arg_text(call, "source", NULL);
	const dd_string export_path = arg_text(call, "export_prg", NULL);
	const dd_string start_text = arg_text(call, "start", "run");
	app8_start start = APP8_START_RUN;
	app8_open_spec spec;
	const app8_outcome* out;
	bool rebind = false;
	(void)ctx;
	if (!reload && path.len == 0 && source.len == 0)
	{
		fail(r, "Provide 'path', 'source', or reload=true.");
		return;
	}
	if (export_path.len != 0 && !ui_agent_allows(&a->agent_options.allow, UI_AGENT_TIER_WRITE))
	{
		fail(r, "export_prg writes a file and requires -mcp-allow:write.");
		return;
	}
	memset(&spec, 0, sizeof spec);
	if (reload)
	{
		if (!a->last_open.valid)
		{
			fail(r, "No previous source to reload.");
			return;
		}
		spec = app8_kept_open();
		rebind = true;
	}
	else if (source.len != 0)
	{
		spec.source = source;
		spec.format = arg_text(call, "format", "asm");
		rebind = a->bp_count != 0 || a->wp_count != 0;
	}
	else
	{
		spec.path = path;
		rebind = a->last_open.valid && a->last_open.path[0] != 0 && txt_icmp(cstr(a->last_open.path), path) == 0;
	}
	if (has(call, "entry"))
	{
		spec.entry = arg_text(call, "entry", NULL);
	}
	if (has(call, "song"))
	{
		char error[APP8_ERROR];
		int64_t song = 0;
		if (!app8_arg_int(call, "song", 0, 256, 0, &song, error, sizeof error))
		{
			fail(r, error);
			return;
		}
		spec.song = (uint32_t)song;
	}
	if (has(call, "sid_model"))
	{
		spec.has_sid_model = true;
		spec.sid_model = is(arg_text(call, "sid_model", NULL), "8580") ? (uint32_t)C64_SID_MOS8580
		                                                               : (uint32_t)C64_SID_MOS6581;
	}
	if (has(call, "load_address"))
	{
		char expr[APP8_EXPR];
		char error[APP8_ERROR];
		if (!app8_arg_address(call, "load_address", &spec.load_address, expr, sizeof expr, error, sizeof error))
		{
			fail(r, error);
			return;
		}
		spec.has_load_address = true;
	}
	if (has(call, "symbols_path"))
	{
		spec.symbols_path = arg_text(call, "symbols_path", NULL);
	}
	if (is(start_text, "pause"))
	{
		start = APP8_START_PAUSE;
	}
	else if (is(start_text, "assemble_only"))
	{
		start = APP8_START_ASSEMBLE_ONLY;
	}
	out = app8_open(&spec, start, rebind, export_path, ui_agent_arg_flag(call, cstr("basic_stub"), false));
	if (out->error[0] != 0)
	{
		open_failed(r, out);
		return;
	}
	open_succeeded(r, out, start);
}

/* ---- c64_list ---------------------------------------------------------------------------------------------------- */

static void list_disk(ui_agent_result* r, dd_view_u8 bytes)
{
	app8_state* a = app8();
	dd_pack pack = dd_pack_alloc(a->alloc);
	const c64_disk_directory* dir = NULL;
	const dd_status status = c64_read_disk_directory(bytes, &pack, &dir);
	txt_json_writer* j;
	c64_disk_entry_list entries;
	const char* format;
	dd_string name;
	dd_string id;
	char line[160];
	size_t i;
	if (status != DD_OK)
	{
		fail(r, app8_status_text(status));
		return;
	}
	format = dir->format == (uint32_t)C64_DISK_D64 ? "d64" : dir->format == (uint32_t)C64_DISK_D71 ? "d71" : "d81";
	name = dd_block_string(&dir->block, dir->name);
	id = dd_block_string(&dir->block, dir->id);
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_text(j, "kind", "disk");
	app8_json_text(j, "format", format);
	app8_json_string(j, "name", name);
	app8_json_string(j, "id", id);
	app8_json_int(j, "free_blocks", dir->free_blocks);
	app8_json_key(j, "entries");
	txt_json_writer_array(j);
	(void)snprintf(line, sizeof line, "%s \"%.*s\" %.*s (%u blocks free):", format, (int)name.len, (const char*)name.p,
	               (int)id.len, (const char*)id.p, (uint32_t)dir->free_blocks);
	app8_say(r, line);
	entries = c64_disk_directory_entries(dir);
	for (i = 0; i < entries.len; ++i)
	{
		const c64_disk_entry* e = &entries.p[i];
		const dd_string filename = dd_block_string(&dir->block, e->filename);
		const dd_string type = c64_disk_entry_type_name(e);
		txt_json_writer_object(j);
		app8_json_string(j, "name", filename);
		app8_json_string(j, "type", type);
		app8_json_int(j, "blocks", e->blocks);
		app8_json_bool(j, "closed", c64_disk_entry_closed(e));
		app8_json_bool(j, "locked", c64_disk_entry_locked(e));
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  %3u  \"%.*s\" %.*s", (uint32_t)e->blocks, (int)filename.len,
		               (const char*)filename.p, (int)type.len, (const char*)type.p);
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
	dd_block_free(&dir->block, a->alloc);
}

static void list_tape(ui_agent_result* r, dd_view_u8 bytes)
{
	app8_state* a = app8();
	dd_pack pack = dd_pack_alloc(a->alloc);
	const c64_tape_directory* dir = NULL;
	const dd_status status = c64_read_tape_directory(bytes, &pack, &dir);
	txt_json_writer* j;
	c64_tape_entry_list entries;
	dd_string name;
	char line[160];
	size_t i;
	if (status != DD_OK)
	{
		fail(r, app8_status_text(status));
		return;
	}
	name = dd_block_string(&dir->block, dir->name);
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_text(j, "kind", "tape");
	app8_json_string(j, "name", name);
	app8_json_key(j, "entries");
	txt_json_writer_array(j);
	(void)snprintf(line, sizeof line, "T64 \"%.*s\":", (int)name.len, (const char*)name.p);
	app8_say(r, line);
	entries = c64_tape_directory_entries(dir);
	for (i = 0; i < entries.len; ++i)
	{
		const c64_tape_entry* e = &entries.p[i];
		const dd_string filename = dd_block_string(&dir->block, e->filename);
		txt_json_writer_object(j);
		app8_json_string(j, "name", filename);
		app8_json_int(j, "start", e->start_address);
		app8_json_int(j, "length", e->length);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  \"%.*s\" $%04X (%" PRIu32 " bytes)", (int)filename.len,
		               (const char*)filename.p, e->start_address, e->length);
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
	dd_block_free(&dir->block, a->alloc);
}

static void list_tune(ui_agent_result* r, dd_view_u8 bytes)
{
	c64_sid_tune tune;
	const dd_status status = c64_read_sid_tune(bytes, &tune);
	txt_json_writer* j;
	dd_string title;
	dd_string author;
	dd_string released;
	char line[256];
	if (status != DD_OK)
	{
		fail(r, app8_status_text(status));
		return;
	}
	title = c64_sid_tune_title(&tune);
	author = c64_sid_tune_author(&tune);
	released = c64_sid_tune_released(&tune);
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_text(j, "kind", "sid");
	app8_json_text(j, "format", tune.rsid ? "RSID" : "PSID");
	app8_json_int(j, "version", tune.version);
	app8_json_string(j, "title", title);
	app8_json_string(j, "author", author);
	app8_json_string(j, "released", released);
	app8_json_int(j, "songs", tune.songs);
	app8_json_int(j, "start_song", tune.start_song);
	app8_json_text(j, "sid_model", tune.chip_8580 ? "8580" : "6581");
	app8_json_text(j, "clock", tune.ntsc ? "NTSC" : "PAL");
	app8_json_int(j, "load_address", tune.load_address);
	app8_json_int(j, "init_address", tune.init_address);
	app8_json_int(j, "play_address", tune.play_address);
	txt_json_writer_end_object(j);
	(void)snprintf(line, sizeof line, "%s \"%.*s\" by %.*s (%.*s) - %" PRIu32 " song(s), start %" PRIu32 ", %s %s",
	               tune.rsid ? "RSID" : "PSID", (int)title.len, (const char*)title.p, (int)author.len,
	               (const char*)author.p, (int)released.len, (const char*)released.p, tune.songs, tune.start_song,
	               tune.chip_8580 ? "8580" : "6581", tune.ntsc ? "NTSC" : "PAL");
	app8_say(r, line);
}

static void list_file(ui_agent_result* r, dd_string path)
{
	app8_state* a = app8();
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	app8_bytes bytes;
	char why[APP8_ERROR];
	dd_view_u8 view;
	c64_media_kind kind;
	if (!app8_read_file(path, &a->scratch, &bytes, why, sizeof why))
	{
		fail(r, why);
		return;
	}
	view = dd_view_u8_make(bytes.p, bytes.len);
	kind = c64_identify(view);
	if (kind == C64_MEDIA_G64 || kind == C64_MEDIA_LYNX)
	{
		const dd_status status = app8_unpack(&bytes, &a->scratch);
		if (status != DD_OK)
		{
			(void)snprintf(why, sizeof why, "No disk could be made of this file. %s", app8_status_text(status));
			fail(r, why);
			dd_arena_restore(&a->scratch, mark);
			return;
		}
		view = dd_view_u8_make(bytes.p, bytes.len);
		kind = C64_MEDIA_DISK;
	}
	switch (kind)
	{
	case C64_MEDIA_DISK: list_disk(r, view); break;
	case C64_MEDIA_TAPE: list_tape(r, view); break;
	case C64_MEDIA_SID: list_tune(r, view); break;
	case C64_MEDIA_UNKNOWN:
	case C64_MEDIA_PROGRAM:
	case C64_MEDIA_G64:
	case C64_MEDIA_LYNX:
	case C64_MEDIA_ZIPCODE:
	case C64_MEDIA_TAP:
	case C64_MEDIA_CARTRIDGE: fail(r, "path must be a .d64, .d71, .d81, .g64, .lnx, .t64 or .sid file."); break;
	}
	dd_arena_restore(&a->scratch, mark);
}

static void list_resolve(ui_agent_result* r, const ui_agent_call* call)
{
	const app8_symbols* syms = app8_syms();
	char expr[APP8_EXPR];
	char error[APP8_ERROR];
	char line[400];
	app8_name name;
	app8_where where;
	uint16_t address = 0;
	dd_string exact;
	dd_string nearest;
	bool located;
	txt_json_writer* j;
	int n;
	if (!app8_arg_address(call, "resolve", &address, expr, sizeof expr, error, sizeof error))
	{
		fail(r, error);
		return;
	}
	exact = app8_exact_symbol(syms, address);
	nearest = app8_format_symbol(syms, address, 0xFFFF, &name);
	located = app8_locate(syms, address, &where);
	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_int(j, "address", address);
	app8_json_hex(j, "hex", address);
	if (exact.len != 0)
	{
		app8_json_string(j, "exact_symbol", exact);
	}
	if (nearest.len != 0)
	{
		app8_json_string(j, "symbol", nearest);
	}
	app8_json_where(j, address, true);
	txt_json_writer_end_object(j);
	n = snprintf(line, sizeof line, "%s -> $%04X", expr, address);
	if (nearest.len != 0 && n > 0 && (size_t)n < sizeof line)
	{
		n += snprintf(line + n, sizeof line - (size_t)n, " (%.*s)", (int)nearest.len, (const char*)nearest.p);
	}
	if (located && n > 0 && (size_t)n < sizeof line)
	{
		(void)snprintf(line + n, sizeof line - (size_t)n, " [%.*s:%" PRId32 "] %.*s", (int)where.file.len,
		               (const char*)where.file.p, where.line, (int)where.text.len, (const char*)where.text.p);
	}
	app8_say(r, line);
}

static bool symbol_listed(const app8_symbol* s, dd_string kind, const char* filter)
{
	if (is(kind, "labels") && s->is_equate)
	{
		return false;
	}
	if (is(kind, "equates") && !s->is_equate)
	{
		return false;
	}
	return filter[0] == 0 || contains_ignoring_case(s->name, cstr(filter));
}

static void list_symbols(ui_agent_result* r, const ui_agent_call* call)
{
	const app8_symbols* syms = app8_syms();
	const dd_string kind = arg_text(call, "kind", "all");
	const double limit_arg = arg_number(call, "limit", 100.0);
	const size_t limit = limit_arg >= 1.0 ? (size_t)app8_whole(limit_arg, 1, 1000000) : 100;
	txt_json_writer* j = ui_agent_result_json(r);
	char filter[APP8_EXPR];
	char error[APP8_ERROR];
	char line[200];
	size_t matched = 0;
	size_t shown = 0;
	size_t i;
	if (!app8_copy_text(filter, sizeof filter, arg_text(call, "filter", NULL), "filter", error, sizeof error))
	{
		fail(r, error);
		return;
	}
	for (i = 0; i < syms->count; ++i)
	{
		matched += symbol_listed(&syms->all[i], kind, filter) ? 1u : 0u;
	}
	(void)snprintf(line, sizeof line, "%zu symbol(s) matched (showing %zu of %zu total)", matched,
	               matched < limit ? matched : limit, syms->count);
	app8_say(r, line);
	txt_json_writer_object(j);
	app8_json_int(j, "total", (int64_t)syms->count);
	app8_json_key(j, "symbols");
	txt_json_writer_array(j);
	for (i = 0; i < syms->count && shown < limit; ++i)
	{
		const app8_symbol* s = &syms->all[i];
		if (!symbol_listed(s, kind, filter))
		{
			continue;
		}
		shown += 1;
		txt_json_writer_object(j);
		app8_json_string(j, "name", s->name);
		app8_json_int(j, "address", s->address);
		app8_json_hex(j, "hex", s->address);
		app8_json_bool(j, "is_equate", s->is_equate != 0);
		app8_json_int(j, "line", s->line);
		if (s->file.len != 0)
		{
			app8_json_string(j, "file", s->file);
		}
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  %-24.*s $%04X  %s", (int)s->name.len, (const char*)s->name.p, s->address,
		               s->is_equate ? "equ" : "label");
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
	app8_json_int(j, "matched", (int64_t)matched);
	app8_json_int(j, "shown", (int64_t)shown);
	txt_json_writer_end_object(j);
}

void app8_tool_list(void* ctx, ui_agent_call* call)
{
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_string path = arg_text(call, "path", NULL);
	(void)ctx;
	if (path.len != 0)
	{
		list_file(r, path);
	}
	else if (has(call, "resolve"))
	{
		list_resolve(r, call);
	}
	else
	{
		list_symbols(r, call);
	}
}

/* ---- c64_type, c64_wait and c64_joystick ------------------------------------------------------------------------- */

void app8_tool_type(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_string text = arg_text(call, "text", NULL);
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	uint8_t* lines;
	uint8_t* petscii;
	size_t n = 0;
	size_t written = 0;
	size_t i;
	dd_status status;
	app8_wait* w;
	(void)ctx;
	/* The wait is taken first, so a call refused for want of one types nothing. */
	w = wait_take(APP8_WAIT_TYPE);
	if (w == NULL)
	{
		fail(r, "Too many calls are waiting: wait for one to answer first.");
		return;
	}
	lines = (uint8_t*)dd_arena_alloc(&a->scratch, text.len + 1, 1);
	petscii = (uint8_t*)dd_arena_alloc(&a->scratch, text.len + 1, 1);
	if (lines == NULL || petscii == NULL)
	{
		dd_arena_restore(&a->scratch, mark);
		wait_free(w);
		fail(r, "Out of memory.");
		return;
	}
	/* A line break is RETURN, whichever way it is written. */
	for (i = 0; i < text.len; ++i)
	{
		if (text.p[i] == '\r' && i + 1 < text.len && text.p[i + 1] == '\n')
		{
			continue;
		}
		lines[n++] = (uint8_t)(text.p[i] == '\n' ? '\r' : text.p[i]);
	}
	status = c64_to_petscii(dd_string_make(lines, n), dd_slice_u8_make(petscii, text.len + 1), &written);
	if (status == DD_OK)
	{
		sys_mutex_lock_exclusive(&a->machine_lock);
		status = c64_machine_type_text(a->machine, dd_view_u8_make(petscii, written));
		sys_mutex_unlock_exclusive(&a->machine_lock);
	}
	dd_arena_restore(&a->scratch, mark);
	if (status != DD_OK)
	{
		char why[160];
		wait_free(w);
		if (status == DD_LIMIT)
		{
			(void)snprintf(why, sizeof why,
			               "Too much to type: at most %d characters wait to be typed. Nothing was typed: wait for the "
			               "C64 to take what it has, or type less.",
			               (int)C64_TYPING_CAPACITY);
		}
		else
		{
			(void)snprintf(why, sizeof why, "The text could not be typed: %s", app8_status_text(status));
		}
		fail(r, why);
		return;
	}
	ui_agent_call_answer_when(call, typed_ready, w, 50, 10000, false, typed_answer, w);
}

void app8_tool_wait(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_string text = arg_text(call, "text", NULL);
	const dd_string gone = arg_text(call, "gone", NULL);
	const bool autostart_done = ui_agent_arg_flag(call, cstr("autostart_done"), false);
	const bool frames = has(call, "frames");
	char error[APP8_ERROR];
	int64_t frame_count = 0;
	app8_wait* w;
	(void)ctx;
	if (text.len == 0 && gone.len == 0 && !autostart_done && !frames)
	{
		fail(r, "Specify at least one condition: text, gone, autostart_done, or frames.");
		return;
	}
	if (!app8_arg_int(call, "frames", 0, INT64_C(1) << 40, 0, &frame_count, error, sizeof error))
	{
		fail(r, error);
		return;
	}
	w = wait_take(APP8_WAIT_SCREEN);
	if (w == NULL)
	{
		fail(r, "Too many calls are waiting: wait for one to answer first.");
		return;
	}
	if (!app8_copy_text(w->text, sizeof w->text, text, "text", error, sizeof error) ||
	    !app8_copy_text(w->gone, sizeof w->gone, gone, "gone", error, sizeof error))
	{
		wait_free(w);
		fail(r, error);
		return;
	}
	w->autostart_done = autostart_done;
	w->has_frames = frames;
	w->target_frame = (uint64_t)sys_atomic_load_uptr(&a->emu_frames) + (uint64_t)frame_count;
	ui_agent_call_answer_when(call, screen_ready, w, 0, to_ms(arg_number(call, "timeout_s", 10.0)), false,
	                          screen_answer, w);
}

/* The lines the direction names press as bits: false, with the name in error, when one of them is not a direction. */
static bool joystick_bits(dd_view_string names, uint8_t* bits, char* error, size_t error_cap)
{
	size_t i;
	*bits = 0;
	for (i = 0; i < names.len; ++i)
	{
		if (is(names.p[i], "up"))
		{
			*bits |= C64_JOYSTICK_UP;
		}
		else if (is(names.p[i], "down"))
		{
			*bits |= C64_JOYSTICK_DOWN;
		}
		else if (is(names.p[i], "left"))
		{
			*bits |= C64_JOYSTICK_LEFT;
		}
		else if (is(names.p[i], "right"))
		{
			*bits |= C64_JOYSTICK_RIGHT;
		}
		else if (is(names.p[i], "fire"))
		{
			*bits |= C64_JOYSTICK_FIRE;
		}
		else
		{
			(void)snprintf(error, error_cap, "Unknown joystick direction '%.*s': use up, down, left, right or fire.",
			               (int)names.p[i].len, (const char*)names.p[i].p);
			return false;
		}
	}
	return true;
}

/* The agent's joystick lines presented to the emulator, per port: what the port is held at continuously, what a script
   presses, and each timed hold's own lines until its deadline. Each holder's lines come and go with it alone. */
void app8_publish_agent_joy(void)
{
	app8_state* a = app8();
	uint32_t port;
	for (port = 0; port < 2; ++port)
	{
		uint32_t lines = a->joy_continuous[port] | a->joy_script[port];
		uint32_t i;
		for (i = 0; i < APP8_WAITS; ++i)
		{
			if (a->waits[i].kind == (uint32_t)APP8_WAIT_JOYSTICK && a->waits[i].port == port + 1)
			{
				lines |= a->waits[i].bits;
			}
		}
		sys_atomic_store_u32(port == 0 ? &a->agent_joy1 : &a->agent_joy2, lines);
	}
}

void app8_tool_joystick(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	dd_string names[8];
	char error[APP8_ERROR];
	int64_t port = 2;
	uint8_t bits = 0;
	size_t count;
	double hold;
	app8_wait* w;
	(void)ctx;
	if (!app8_arg_int(call, "port", 1, 2, 2, &port, error, sizeof error))
	{
		fail(r, error);
		return;
	}
	count = ui_agent_arg_texts(call, cstr("directions"), dd_slice_string_make(names, 8));
	if (!app8_check_limit(count, 8, "directions", error, sizeof error) ||
	    !joystick_bits(dd_view_string_make(names, count), &bits, error, sizeof error))
	{
		fail(r, error);
		return;
	}
	hold = arg_number(call, "hold_s", bits != 0 ? 0.2 : 0.0);
	if (!(hold >= 0.0 && hold <= 10.0))
	{
		fail(r, "hold_s must be from 0 to 10 seconds.");
		return;
	}
	/* A timed press takes its wait first, so a call refused for want of one leaves the port as it was. */
	if (bits != 0 && hold > 0.0)
	{
		w = wait_take(APP8_WAIT_JOYSTICK);
		if (w == NULL)
		{
			fail(r, "Too many calls are waiting: wait for one to answer first.");
			return;
		}
		w->port = (uint32_t)port;
		w->bits = bits;
		w->deadline = now_seconds() + hold;
		app8_publish_agent_joy();
		ui_agent_call_answer_when(call, held_ready, w, 0, to_ms(hold + 0.5), false, held_answer, w);
		return;
	}
	/* Held continuously, or released with no directions: the port keeps these lines until another call sets them. A
	   release also lets go of the lines a script left pressed, which nothing else would. */
	a->joy_continuous[port - 1] = bits;
	if (bits == 0)
	{
		a->joy_script[port - 1] = 0;
	}
	app8_publish_agent_joy();
	app8_answer_view(r, -1);
}

/* ---- c64_sid ----------------------------------------------------------------------------------------------------- */

/* The voices a mute_voices list names. */
static void muted_voices(const ui_agent_call* call, bool want[3])
{
	const txt_json* doc = app8_arg_tree(call, "mute_voices");
	txt_json_node root;
	size_t i;
	want[0] = false;
	want[1] = false;
	want[2] = false;
	if (doc == NULL)
	{
		return;
	}
	root = txt_json_root(doc);
	if (txt_json_kind_of(doc, root) == TXT_JSON_ARRAY)
	{
		for (i = 0; i < txt_json_element_count(doc, root); ++i)
		{
			const txt_json_node v = txt_json_element(doc, root, i);
			if (txt_json_is_int(doc, v))
			{
				const int64_t voice = txt_json_get_int64(doc, v);
				if (voice >= 0 && voice < 3)
				{
					want[voice] = true;
				}
			}
		}
	}
	app8_tree_free(doc);
}

void app8_tool_sid(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	c64_sid_snapshot snap;
	txt_json_writer* j;
	bool muted[3];
	bool playing;
	uint32_t song;
	uint32_t songs;
	uint32_t i;
	char error[APP8_ERROR];
	int64_t requested = 1;
	const char* model;
	char line[160];
	(void)ctx;
	if (has(call, "song") && !app8_arg_int(call, "song", 1, 256, 1, &requested, error, sizeof error))
	{
		fail(r, error);
		return;
	}
	sys_mutex_lock_exclusive(&a->machine_lock);
	if (has(call, "song"))
	{
		const dd_status status = c64_machine_sid_select_song(a->machine, (uint32_t)requested);
		if (status != DD_OK)
		{
			sys_mutex_unlock_exclusive(&a->machine_lock);
			fail(r, app8_status_text(status));
			return;
		}
	}
	if (has(call, "model"))
	{
		c64_machine_set_sid_model(a->machine,
		                          is(arg_text(call, "model", NULL), "8580") ? C64_SID_MOS8580 : C64_SID_MOS6581);
	}
	if (has(call, "mute_voices"))
	{
		bool want[3];
		muted_voices(call, want);
		for (i = 0; i < 3; ++i)
		{
			c64_machine_set_sid_voice_muted(a->machine, i, want[i]);
		}
	}
	c64_machine_capture_sid(a->machine, &snap);
	playing = c64_machine_sid_player_active(a->machine);
	song = c64_machine_sid_song(a->machine);
	songs = c64_machine_sid_song_count(a->machine);
	model = sid_name((uint32_t)c64_machine_sid_model(a->machine));
	for (i = 0; i < 3; ++i)
	{
		muted[i] = c64_machine_sid_voice_muted(a->machine, i);
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	app8_update_title();

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_bool(j, "sid_player_active", playing);
	app8_json_text(j, "model", model);
	app8_json_int(j, "song", song);
	app8_json_int(j, "songs", songs);
	app8_json_int(j, "volume", snap.regs[24] & 0x0F);
	app8_json_int(j, "filter_cutoff", ((int64_t)snap.regs[22] << 3) | (snap.regs[21] & 0x07));
	app8_json_int(j, "filter_res_routing", snap.regs[23]);
	app8_json_key(j, "voices");
	txt_json_writer_array(j);
	if (playing)
	{
		(void)snprintf(line, sizeof line, "SID %s tune: song %" PRIu32 " of %" PRIu32, model, song, songs);
	}
	else
	{
		(void)snprintf(line, sizeof line, "SID %s live state", model);
	}
	app8_say(r, line);
	for (i = 0; i < 3; ++i)
	{
		const uint32_t base = i * 7;
		const uint32_t freq = (uint32_t)snap.regs[base] | ((uint32_t)snap.regs[base + 1] << 8);
		const uint32_t pw = (uint32_t)snap.regs[base + 2] | (((uint32_t)snap.regs[base + 3] & 0x0Fu) << 8);
		const uint32_t control = snap.regs[base + 4];
		txt_json_writer_object(j);
		app8_json_int(j, "voice", i);
		app8_json_int(j, "frequency", freq);
		app8_json_int(j, "pulse_width", pw);
		app8_json_int(j, "control", control);
		app8_json_int(j, "attack_decay", snap.regs[base + 5]);
		app8_json_int(j, "sustain_release", snap.regs[base + 6]);
		app8_json_int(j, "envelope", snap.envelope[i]);
		app8_json_bool(j, "muted", muted[i]);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  voice %" PRIu32 ": freq $%04X, ctrl $%02X, env %u%s", i, freq, control,
		               (uint32_t)snap.envelope[i], muted[i] ? " (muted)" : "");
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
	txt_json_writer_end_object(j);
}

/* ---- c64_step ---------------------------------------------------------------------------------------------------- */

typedef enum step_mode
{
	STEP_FRAMES,
	STEP_INSTRUCTIONS,
	STEP_OVER,
	STEP_OUT,
	STEP_RASTER,
	STEP_CYCLES,
	STEP_UNTIL
} step_mode;

static step_mode step_mode_of(const ui_agent_call* call, dd_string* name)
{
	const dd_string mode = arg_text(call, "mode", NULL);
	static const char* const names[] = {"frames", "instructions", "step_over", "step_out", "raster", "cycles", "until"};
	uint32_t i;
	if (mode.len == 0)
	{
		const step_mode inferred = has(call, "until")          ? STEP_UNTIL
		                           : has(call, "raster")       ? STEP_RASTER
		                           : has(call, "instructions") ? STEP_INSTRUCTIONS
		                           : has(call, "cycles")       ? STEP_CYCLES
		                                                       : STEP_FRAMES;
		*name = cstr(names[inferred]);
		return inferred;
	}
	for (i = 0; i < sizeof names / sizeof names[0]; ++i)
	{
		if (is(mode, names[i]))
		{
			*name = cstr(names[i]);
			return (step_mode)i;
		}
	}
	*name = cstr(names[0]);
	return STEP_FRAMES;
}

/* The machine's state as c64_step and c64_run_script answer it: its own object, cpu. */
static void write_cpu(txt_json_writer* j, const c64_debug_snapshot* s)
{
	const app8_symbols* syms = app8_syms();
	app8_name name;
	char flags[9];
	const dd_string sym = app8_format_symbol(syms, s->pc, APP8_SYMBOL_REACH, &name);
	app8_flags_text(s->status, flags);
	app8_json_key(j, "cpu");
	txt_json_writer_object(j);
	app8_json_int(j, "pc", s->pc);
	app8_json_hex(j, "pc_hex", s->pc);
	app8_json_int(j, "a", s->a);
	app8_json_int(j, "x", s->x);
	app8_json_int(j, "y", s->y);
	app8_json_int(j, "sp", s->sp);
	app8_json_int(j, "status", s->status);
	app8_json_text(j, "flags", flags);
	app8_json_int(j, "raster", s->raster);
	app8_json_int(j, "cycles", s->cycles);
	app8_json_bool(j, "halted", s->halted);
	if (sym.len != 0)
	{
		app8_json_string(j, "symbol", sym);
	}
	if (s->disassembly_count > 0 && s->current < s->disassembly_count)
	{
		app8_json_text(j, "instruction", s->disassembly[s->current].text);
	}
	app8_json_where(j, s->pc, true);
	txt_json_writer_end_object(j);
}

static void step_say_cpu(ui_agent_result* r, const c64_debug_snapshot* s, int64_t cycles_run)
{
	const app8_symbols* syms = app8_syms();
	app8_name name;
	app8_where where;
	char flags[9];
	char line[512];
	char sym_part[112];
	const dd_string sym = app8_format_symbol(syms, s->pc, APP8_SYMBOL_REACH, &name);
	const char* instruction = s->disassembly_count > 0 && s->current < s->disassembly_count
	                              ? s->disassembly[s->current].text
	                              : "";
	int n;
	app8_flags_text(s->status, flags);
	sym_part[0] = 0;
	if (sym.len != 0)
	{
		(void)snprintf(sym_part, sizeof sym_part, " (%.*s)", (int)sym.len, (const char*)sym.p);
	}
	n = snprintf(line, sizeof line,
	             "PC $%04X%s  %s  A $%02X X $%02X Y $%02X SP $%02X %s  raster %u  (+%" PRId64 " cyc)", s->pc, sym_part,
	             instruction, s->a, s->x, s->y, s->sp, flags, (uint32_t)s->raster, cycles_run);
	if (app8_locate(syms, s->pc, &where) && n > 0 && (size_t)n < sizeof line)
	{
		(void)snprintf(line + n, sizeof line - (size_t)n, " [%.*s:%" PRId32 "] %.*s", (int)where.file.len,
		               (const char*)where.file.p, where.line, (int)where.text.len, (const char*)where.text.p);
	}
	app8_say(r, line);
}

/* The cycles a cap allows: the argument's, or a number of frames'. False, with why in error, when the argument is not a count of
   cycles. */
static bool step_cap(const ui_agent_call* call, int32_t frames, int32_t* cap, char* error, size_t error_cap)
{
	int64_t value = 0;
	if (!app8_arg_int(call, "max_cycles", 1, 10000000, (int64_t)C64_PAL_CYCLES_PER_FRAME * frames, &value, error,
	                  error_cap))
	{
		return false;
	}
	*cap = (int32_t)value;
	return true;
}

/* Runs the step asked for, with the machine held: false, with the words in error, where its arguments are wrong. */
static bool run_step_locked(app8_state* a, const ui_agent_call* call, step_mode mode, c64_debug_event* stop,
                            uint32_t* frames_run, char* error, size_t error_cap)
{
	uint32_t i;
	switch (mode)
	{
	case STEP_FRAMES:
	{
		int64_t frames = 0;
		if (!app8_arg_int(call, "frames", 1, 3000, 1, &frames, error, error_cap))
		{
			return false;
		}
		for (i = 0; i < (uint32_t)frames; ++i)
		{
			app8_apply_joystick_locked();
			*stop = c64_machine_exec_frame_debug(a->machine, i == 0);
			app8_discard_audio_locked();
			*frames_run += 1;
			if (c64_debug_event_stopped(*stop))
			{
				break;
			}
		}
		(void)sys_atomic_add_uptr(&a->emu_frames, *frames_run);
		return true;
	}
	case STEP_INSTRUCTIONS:
	{
		int64_t count = 0;
		if (!app8_arg_int(call, "instructions", 1, 100000, 1, &count, error, error_cap))
		{
			return false;
		}
		for (i = 0; i < (uint32_t)count; ++i)
		{
			*stop = c64_machine_step_instruction(a->machine);
			if (c64_debug_event_stopped(*stop))
			{
				break;
			}
		}
		app8_discard_audio_locked();
		return true;
	}
	case STEP_OVER:
	{
		int32_t cap = 0;
		if (!step_cap(call, 10, &cap, error, error_cap))
		{
			return false;
		}
		*stop = c64_machine_step_over(a->machine, cap);
		app8_discard_audio_locked();
		return true;
	}
	case STEP_OUT:
	{
		int32_t cap = 0;
		if (!step_cap(call, 10, &cap, error, error_cap))
		{
			return false;
		}
		*stop = c64_machine_step_out(a->machine, cap);
		app8_discard_audio_locked();
		return true;
	}
	case STEP_RASTER:
	{
		int64_t raster = 0;
		int32_t cap = 0;
		if (!has(call, "raster"))
		{
			(void)snprintf(error, error_cap, "mode='raster' requires 'raster' (0..311).");
			return false;
		}
		if (!app8_arg_int(call, "raster", 0, 311, 0, &raster, error, error_cap) ||
		    !step_cap(call, 2, &cap, error, error_cap))
		{
			return false;
		}
		*stop = c64_machine_run_to_raster(a->machine, (uint16_t)raster, cap);
		app8_discard_audio_locked();
		return true;
	}
	case STEP_CYCLES:
	{
		int64_t cycles = 0;
		if (!app8_arg_int(call, "cycles", 1, 5000000, 1, &cycles, error, error_cap))
		{
			return false;
		}
		*stop = c64_machine_exec_debug(a->machine, (int32_t)cycles, true);
		app8_discard_audio_locked();
		return true;
	}
	case STEP_UNTIL:
	{
		char expr[APP8_EXPR];
		uint16_t target = 0;
		uint32_t id;
		int32_t cap = 0;
		if (!app8_arg_address(call, "until", &target, expr, sizeof expr, error, error_cap) ||
		    !step_cap(call, 20, &cap, error, error_cap))
		{
			return false;
		}
		id = app8_add_breakpoint_locked(target, true, 0);
		*stop = c64_machine_exec_debug(a->machine, cap, true);
		if (id != 0)
		{
			(void)c64_machine_remove_breakpoint(a->machine, id);
		}
		if (!c64_debug_event_stopped(*stop))
		{
			c64_debug_snapshot s;
			c64_machine_capture_debug(a->machine, &s);
			stop->reason = C64_STOP_CYCLE_LIMIT;
			stop->pc = s.pc;
			stop->raster = s.raster;
			stop->cycles = c64_machine_cycles(a->machine);
		}
		app8_discard_audio_locked();
		return true;
	}
	}
	return true;
}

/* After a step or a script: the frame shown, the run resumed where it was asked to be, and the panel and title. */
static void after_run(app8_state* a, bool pause_after, bool stopped)
{
	app8_present_frame();
	if (!pause_after && !stopped)
	{
		sys_atomic_store_u32(&a->resume_skip_bp, 1);
		sys_atomic_store_u32(&a->paused, 0);
	}
	app8_redraw_panel();
	app8_update_title();
	app8_update_commands();
}

void app8_tool_step(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const bool pause_after = ui_agent_arg_flag(call, cstr("pause_after"), true);
	dd_string mode_name;
	const step_mode mode = step_mode_of(call, &mode_name);
	c64_debug_event stop;
	c64_debug_snapshot state;
	uint32_t frames_run = 0;
	uint32_t was_paused;
	int64_t start_cycles;
	int64_t cycles_run;
	char error[APP8_ERROR];
	char summary[400];
	txt_json_writer* j;
	bool ok;
	(void)ctx;
	memset(&stop, 0, sizeof stop);
	memset(&state, 0, sizeof state);
	was_paused = sys_atomic_load_u32(&a->paused);
	sys_atomic_store_u32(&a->paused, 1);
	sys_mutex_lock_exclusive(&a->machine_lock);
	start_cycles = c64_machine_cycles(a->machine);
	app8_apply_joystick_locked();
	ok = run_step_locked(a, call, mode, &stop, &frames_run, error, sizeof error);
	cycles_run = c64_machine_cycles(a->machine) - start_cycles;
	if (ok)
	{
		if (frames_run == 0 && cycles_run >= C64_PAL_CYCLES_PER_FRAME)
		{
			(void)sys_atomic_add_uptr(&a->emu_frames, (uintptr_t)(cycles_run / C64_PAL_CYCLES_PER_FRAME));
		}
		if (c64_debug_event_stopped(stop))
		{
			a->last_stop = stop;
		}
		else
		{
			memset(&a->last_stop, 0, sizeof a->last_stop);
		}
		c64_machine_capture_debug(a->machine, &state);
		app8_capture_frame_locked();
	}
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (!ok)
	{
		/* A step that did not run leaves the machine as it was, running or paused. */
		sys_atomic_store_u32(&a->paused, was_paused);
		fail(r, error);
		return;
	}
	after_run(a, pause_after, c64_debug_event_stopped(stop));

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_string(j, "mode", mode_name);
	app8_json_text(j, "stop_reason", app8_stop_reason_name(stop.reason));
	app8_json_int(j, "frames_run", frames_run);
	app8_json_int(j, "cycles_run", cycles_run);
	if (c64_debug_event_stopped(stop))
	{
		app8_json_key(j, "stop");
		app8_write_stop(j, &stop, summary, sizeof summary);
		app8_say(r, summary);
		app8_say(r, "\n");
	}
	write_cpu(j, &state);
	step_say_cpu(r, &state, cycles_run);
	app8_say(r, "\n");
	app8_agent_view(j, &r->text, 20);
	txt_json_writer_end_object(j);
}

/* ---- c64_run_script ---------------------------------------------------------------------------------------------- */

typedef struct script_input
{
	int64_t frame;
	uint32_t port;
	uint32_t key; /* c64_key */
	uint8_t joy;
	bool has_joy;
	bool restore;
	bool has_key;
	bool pressed;
} script_input;

typedef struct script_poke
{
	int64_t frame;
	uint32_t space; /* c64_memory_space */
	uint32_t first; /* its bytes in the script's array */
	uint32_t count;
	uint16_t address;
	bool repeat;
} script_poke;

typedef struct script_probe
{
	char label[APP8_EXPR];
	uint16_t address;
} script_probe;

typedef struct script
{
	script_input* inputs;
	uint32_t input_count;
	script_poke* pokes;
	uint32_t poke_count;
	uint8_t* bytes;
	uint32_t byte_count;
	script_probe probes[SCRIPT_PROBES];
	uint32_t probe_count;
	bool has_span;
	uint16_t span_start;
	uint16_t span_end;
	char span_start_label[APP8_EXPR];
	char span_end_label[APP8_EXPR];
} script;

/* A C64 key by the name a script gives it: a character, or the name of a key that types none. */
static bool key_named(dd_string name, c64_key* out)
{
	static const struct
	{
		const char* name;
		c64_key key;
	} names[] = {
		{"run_stop", C64_KEY_RUN_STOP},
		{"runstop", C64_KEY_RUN_STOP},
		{"esc", C64_KEY_RUN_STOP},
		{"escape", C64_KEY_RUN_STOP},
		{"return", C64_KEY_RETURN},
		{"enter", C64_KEY_RETURN},
		{"space", C64_KEY_SPACE},
		{"del", C64_KEY_INST_DEL},
		{"backspace", C64_KEY_INST_DEL},
		{"inst_del", C64_KEY_INST_DEL},
		{"home", C64_KEY_CLR_HOME},
		{"clr_home", C64_KEY_CLR_HOME},
		{"ctrl", C64_KEY_CTRL},
		{"control", C64_KEY_CTRL},
		{"commodore", C64_KEY_COMMODORE},
		{"cbm", C64_KEY_COMMODORE},
		{"shift", C64_KEY_LEFT_SHIFT},
		{"left_shift", C64_KEY_LEFT_SHIFT},
		{"right_shift", C64_KEY_RIGHT_SHIFT},
		{"up", C64_KEY_CURSOR_UP},
		{"cursor_up", C64_KEY_CURSOR_UP},
		{"down", C64_KEY_CURSOR_DOWN},
		{"cursor_down", C64_KEY_CURSOR_DOWN},
		{"left", C64_KEY_CURSOR_LEFT},
		{"cursor_left", C64_KEY_CURSOR_LEFT},
		{"right", C64_KEY_CURSOR_RIGHT},
		{"cursor_right", C64_KEY_CURSOR_RIGHT},
		{"f1", C64_KEY_F1},
		{"f2", C64_KEY_F2},
		{"f3", C64_KEY_F3},
		{"f4", C64_KEY_F4},
		{"f5", C64_KEY_F5},
		{"f6", C64_KEY_F6},
		{"f7", C64_KEY_F7},
		{"f8", C64_KEY_F8},
	};
	size_t i;
	if (name.len == 1)
	{
		return c64_key_for_character(name.p[0], out);
	}
	for (i = 0; i < sizeof names / sizeof names[0]; ++i)
	{
		if (txt_icmp(name, cstr(names[i].name)) == 0)
		{
			*out = names[i].key;
			return true;
		}
	}
	return false;
}

static txt_json_node member(const txt_json* doc, txt_json_node object, const char* key)
{
	return txt_json_find(doc, object, cstr(key));
}

static bool member_flag(const txt_json* doc, txt_json_node object, const char* key, bool fallback)
{
	const txt_json_node v = member(doc, object, key);
	if (v == TXT_JSON_NONE)
	{
		return fallback;
	}
	switch (txt_json_kind_of(doc, v))
	{
	case TXT_JSON_TRUE: return true;
	case TXT_JSON_FALSE: return false;
	case TXT_JSON_NULL:
	case TXT_JSON_OBJECT:
	case TXT_JSON_ARRAY:
	case TXT_JSON_STRING:
	case TXT_JSON_NUMBER: break;
	}
	return fallback;
}

/* A JSON array of direction names as joystick lines: false, with why in error, when it is not an array of directions. */
static bool node_joystick(const txt_json* doc, txt_json_node array, uint8_t* bits, char* error, size_t error_cap)
{
	dd_string names[8];
	size_t count;
	size_t i;
	if (txt_json_kind_of(doc, array) != TXT_JSON_ARRAY)
	{
		(void)snprintf(error, error_cap, "directions must be a JSON array of direction names.");
		return false;
	}
	count = txt_json_element_count(doc, array);
	if (!app8_check_limit(count, 8, "directions", error, error_cap))
	{
		return false;
	}
	for (i = 0; i < count; ++i)
	{
		const txt_json_node d = txt_json_element(doc, array, i);
		if (txt_json_kind_of(doc, d) != TXT_JSON_STRING)
		{
			(void)snprintf(error, error_cap, "Each direction must be a name: up, down, left, right or fire.");
			return false;
		}
		names[i] = txt_json_string(doc, d);
	}
	return joystick_bits(dd_view_string_make(names, count), bits, error, error_cap);
}

/* A JSON array of direction names as joystick lines: false, with why in error, when it is not an array of directions. */
static bool script_inputs(app8_state* a, const ui_agent_call* call, script* s, char* error, size_t error_cap)
{
	const txt_json* doc;
	txt_json_node root;
	size_t count;
	size_t i;
	bool ok = true;
	if (!app8_arg_array(call, "inputs", &doc, error, error_cap))
	{
		return false;
	}
	if (doc == NULL)
	{
		return true;
	}
	root = txt_json_root(doc);
	count = txt_json_element_count(doc, root);
	ok = app8_check_limit(count, SCRIPT_INPUTS, "inputs", error, error_cap);
	if (ok)
	{
		s->inputs = (script_input*)dd_arena_array(&a->scratch, count, sizeof(script_input), _Alignof(script_input));
		if (s->inputs == NULL && count != 0)
		{
			(void)snprintf(error, error_cap, "Out of memory.");
			ok = false;
		}
	}
	for (i = 0; i < count && ok; ++i)
	{
		const txt_json_node item = txt_json_element(doc, root, i);
		script_input* in = &s->inputs[s->input_count];
		txt_json_node key;
		int64_t frame = 0;
		int64_t port = 2;
		memset(in, 0, sizeof *in);
		ok = app8_node_int(doc, member(doc, item, "frame"), 0, INT64_C(1) << 40, "frame", &frame, error, error_cap);
		if (ok && member(doc, item, "port") != TXT_JSON_NONE)
		{
			ok = app8_node_int(doc, member(doc, item, "port"), 1, 2, "port", &port, error, error_cap);
		}
		if (!ok)
		{
			break;
		}
		in->frame = frame;
		in->port = (uint32_t)port;
		if (member(doc, item, "directions") != TXT_JSON_NONE)
		{
			in->has_joy = true;
			ok = node_joystick(doc, member(doc, item, "directions"), &in->joy, error, error_cap);
		}
		key = member(doc, item, "key");
		if (ok && key != TXT_JSON_NONE)
		{
			const dd_string name = txt_json_kind_of(doc, key) == TXT_JSON_STRING ? txt_json_string(doc, key)
			                                                                     : dd_string_make(NULL, 0);
			c64_key k;
			in->pressed = member_flag(doc, item, "pressed", true);
			if (txt_json_kind_of(doc, key) != TXT_JSON_STRING)
			{
				(void)snprintf(error, error_cap, "key must be a C64 key name.");
				ok = false;
			}
			else if (txt_icmp(name, cstr("restore")) == 0)
			{
				in->restore = true;
			}
			else if (key_named(name, &k))
			{
				in->has_key = true;
				in->key = (uint32_t)k;
			}
			else
			{
				(void)snprintf(error, error_cap, "Unknown C64 key name '%.*s'.", (int)name.len, (const char*)name.p);
				ok = false;
			}
		}
		s->input_count += 1;
	}
	app8_tree_free(doc);
	return ok;
}

/* One poke, read into s with each part checked before anything of it is kept: its frame, target, space and bytes, each byte a
   whole number from 0 to 255, and no byte past $FFFF. */
static bool script_poke_read(const txt_json* doc, txt_json_node item, script* s, char* error, size_t error_cap)
{
	const txt_json_node space = member(doc, item, "space");
	const txt_json_node bytes = member(doc, item, "bytes");
	script_poke* p = &s->pokes[s->poke_count];
	char expr[APP8_EXPR];
	c64_memory_space sp = C64_MEMORY_RAM;
	int64_t frame = 0;
	size_t n;
	size_t b;
	memset(p, 0, sizeof *p);
	if (!app8_node_int(doc, member(doc, item, "frame"), 0, INT64_C(1) << 40, "frame", &frame, error, error_cap) ||
	    !app8_node_address(doc, member(doc, item, "target"), &p->address, expr, sizeof expr, error, error_cap))
	{
		return false;
	}
	if (space != TXT_JSON_NONE &&
	    (txt_json_kind_of(doc, space) != TXT_JSON_STRING || !app8_parse_space(txt_json_string(doc, space), &sp)))
	{
		(void)snprintf(error, error_cap, "Unknown memory space.");
		return false;
	}
	if (bytes == TXT_JSON_NONE || txt_json_kind_of(doc, bytes) != TXT_JSON_ARRAY ||
	    txt_json_element_count(doc, bytes) == 0)
	{
		(void)snprintf(error, error_cap, "bytes must be a JSON array of at least one byte.");
		return false;
	}
	n = txt_json_element_count(doc, bytes);
	if ((size_t)p->address + n > 0x10000u)
	{
		(void)snprintf(error, error_cap, "A poke writes past $FFFF: its target and bytes must lie in $0000-$FFFF.");
		return false;
	}
	p->frame = frame;
	p->space = (uint32_t)sp;
	p->repeat = member_flag(doc, item, "repeat", false);
	if (s->bytes == NULL || s->byte_count > SCRIPT_POKE_BYTES - n)
	{
		(void)snprintf(error, error_cap, "The poke byte storage does not have room for every byte.");
		return false;
	}
	p->first = s->byte_count;
	p->count = (uint32_t)n;
	for (b = 0; b < n; ++b)
	{
		uint8_t value = 0;
		if (!app8_node_byte(doc, txt_json_element(doc, bytes, b), "Each poke byte", &value, error, error_cap))
		{
			return false;
		}
		s->bytes[s->byte_count++] = value;
	}
	s->poke_count += 1;
	return true;
}

static bool script_pokes(app8_state* a, const ui_agent_call* call, script* s, char* error, size_t error_cap)
{
	const txt_json* doc;
	txt_json_node root;
	size_t count;
	size_t total = 0;
	size_t i;
	bool ok;
	if (!app8_arg_array(call, "pokes", &doc, error, error_cap))
	{
		return false;
	}
	if (doc == NULL)
	{
		return true;
	}
	root = txt_json_root(doc);
	count = txt_json_element_count(doc, root);
	/* The bytes are counted before any is kept, so the room they need is known and refused whole if it is too much. */
	for (i = 0; i < count; ++i)
	{
		const txt_json_node bytes = member(doc, txt_json_element(doc, root, i), "bytes");
		if (bytes != TXT_JSON_NONE && txt_json_kind_of(doc, bytes) == TXT_JSON_ARRAY)
		{
			total += txt_json_element_count(doc, bytes);
		}
	}
	ok = app8_check_limit(count, SCRIPT_POKES, "pokes", error, error_cap) &&
	     app8_check_limit(total, SCRIPT_POKE_BYTES, "poke bytes", error, error_cap);
	if (ok)
	{
		s->pokes = count != 0
		               ? (script_poke*)dd_arena_array(&a->scratch, count, sizeof(script_poke), _Alignof(script_poke))
		               : NULL;
		s->bytes = total != 0 ? (uint8_t*)dd_arena_alloc(&a->scratch, total, 1) : NULL;
		if ((count != 0 && s->pokes == NULL) || (total != 0 && s->bytes == NULL))
		{
			(void)snprintf(error, error_cap, "Out of memory.");
			ok = false;
		}
	}
	for (i = 0; i < count && ok; ++i)
	{
		ok = script_poke_read(doc, txt_json_element(doc, root, i), s, error, error_cap);
	}
	app8_tree_free(doc);
	return ok;
}

static bool script_probes(const ui_agent_call* call, script* s, char* error, size_t error_cap)
{
	const txt_json* doc;
	txt_json_node root;
	size_t count;
	size_t i;
	bool ok;
	if (!app8_arg_array(call, "probes", &doc, error, error_cap))
	{
		return false;
	}
	if (doc == NULL)
	{
		return true;
	}
	root = txt_json_root(doc);
	count = txt_json_element_count(doc, root);
	ok = app8_check_limit(count, SCRIPT_PROBES, "probes", error, error_cap);
	for (i = 0; i < count && ok; ++i)
	{
		script_probe* p = &s->probes[s->probe_count];
		ok = app8_node_address(doc, txt_json_element(doc, root, i), &p->address, p->label, sizeof p->label, error,
		                       error_cap);
		if (ok)
		{
			s->probe_count += 1;
		}
	}
	app8_tree_free(doc);
	return ok;
}

static bool script_read(app8_state* a, const ui_agent_call* call, script* s, char* error, size_t error_cap)
{
	int64_t frames = 1;
	int64_t every = 1;
	memset(s, 0, sizeof *s);
	if (!app8_arg_int(call, "frames", 1, 30000, 1, &frames, error, error_cap) ||
	    !app8_arg_int(call, "probe_every", 1, 1000, 1, &every, error, error_cap) ||
	    !script_inputs(a, call, s, error, error_cap) || !script_pokes(a, call, s, error, error_cap) ||
	    !script_probes(call, s, error, error_cap))
	{
		return false;
	}
	if (has(call, "span_start"))
	{
		if (!app8_arg_address(call, "span_start", &s->span_start, s->span_start_label, sizeof s->span_start_label,
		                      error, error_cap))
		{
			return false;
		}
		s->has_span = true;
		s->span_end = s->span_start;
	}
	if (has(call, "span_end"))
	{
		if (!app8_arg_address(call, "span_end", &s->span_end, s->span_end_label, sizeof s->span_end_label, error,
		                      error_cap))
		{
			return false;
		}
	}
	return true;
}

/* The script's inputs and pokes for frame f. Under machine_lock. */
static void script_frame_locked(app8_state* a, const script* s, int64_t f)
{
	uint32_t i;
	for (i = 0; i < s->input_count; ++i)
	{
		const script_input* in = &s->inputs[i];
		if (in->frame != f)
		{
			continue;
		}
		if (in->has_joy)
		{
			a->joy_script[in->port - 1] = in->joy;
			app8_publish_agent_joy();
		}
		if (in->restore)
		{
			c64_machine_press_restore(a->machine);
		}
		if (in->has_key)
		{
			const c64_key_chord chord = c64_key_positions((c64_key)in->key);
			uint32_t k;
			for (k = 0; k < chord.count && k < 2; ++k)
			{
				c64_machine_set_key(a->machine, chord.positions[k].row, chord.positions[k].col, in->pressed);
			}
		}
	}
	for (i = 0; i < s->poke_count; ++i)
	{
		const script_poke* p = &s->pokes[i];
		if (p->frame == f || (p->repeat && f >= p->frame))
		{
			uint32_t k;
			for (k = 0; k < p->count; ++k)
			{
				c64_machine_poke(a->machine, (c64_memory_space)p->space, (uint16_t)(p->address + k),
				                 s->bytes[p->first + k]);
			}
		}
	}
}

/* ---- The profile's symbols --------------------------------------------------------------------------------------- */

typedef struct hotspot
{
	uint32_t key; /* kind << 16 | base, plus one: 0 is an empty slot */
	uint32_t reserved;
	uint64_t cycles;
	uint64_t hits;
} hotspot;

/* What a hotspot is named by: the label at its base, a segment, a ROM, or the page. */
enum
{
	HOT_LABEL = 1,
	HOT_SEGMENT,
	HOT_KERNAL,
	HOT_BASIC,
	HOT_PAGE
};

static size_t label_at_or_below(const app8_symbols* syms, uint16_t pc)
{
	size_t lo = 0;
	size_t hi = syms->by_address_count;
	while (lo < hi)
	{
		const size_t mid = lo + (hi - lo) / 2;
		if (syms->by_address[mid].address <= pc)
		{
			lo = mid + 1;
		}
		else
		{
			hi = mid;
		}
	}
	return lo;
}

/* The routine a PC belongs to: a label of the segment it lies in, so that labels of one ORG segment never take cycles
   from another or from ROM; else the segment; else a ROM or the page. */
static uint32_t hotspot_key(const app8_symbols* syms, uint16_t pc)
{
	const app8_segment* seg = NULL;
	size_t i;
	for (i = 0; i < syms->segment_count; ++i)
	{
		const app8_segment* s = &syms->segments[i];
		if (pc >= s->origin && (uint32_t)pc < (uint32_t)s->origin + s->bytes.len)
		{
			seg = s;
			break;
		}
	}
	if (syms->by_address_count != 0 && (syms->segment_count == 0 || seg != NULL))
	{
		const size_t at = label_at_or_below(syms, pc);
		if (at != 0)
		{
			const app8_label* best = &syms->by_address[at - 1];
			if (seg == NULL || best->address >= seg->origin)
			{
				return ((uint32_t)HOT_LABEL << 16) | best->address;
			}
		}
	}
	if (seg != NULL)
	{
		return ((uint32_t)HOT_SEGMENT << 16) | seg->origin;
	}
	if (pc >= 0xE000)
	{
		return ((uint32_t)HOT_KERNAL << 16) | 0xE000u;
	}
	if (pc >= 0xA000 && pc < 0xC000)
	{
		return ((uint32_t)HOT_BASIC << 16) | 0xA000u;
	}
	return ((uint32_t)HOT_PAGE << 16) | (pc & 0xFF00u);
}

static dd_string hotspot_name(const app8_symbols* syms, uint32_t key, app8_name* storage)
{
	const uint16_t base = (uint16_t)(key & 0xFFFFu);
	int n = 0;
	switch (key >> 16)
	{
	case HOT_LABEL: return app8_format_symbol(syms, base, 0, storage);
	case HOT_SEGMENT:
	{
		const dd_string exact = app8_exact_symbol(syms, base);
		if (exact.len != 0)
		{
			return exact;
		}
		n = snprintf(storage->text, sizeof storage->text, "SEG_$%04X", base);
		break;
	}
	case HOT_KERNAL: return cstr("KERNAL");
	case HOT_BASIC: return cstr("BASIC");
	default: n = snprintf(storage->text, sizeof storage->text, "$%04X", base); break;
	}
	return dd_string_make((const uint8_t*)storage->text, n > 0 ? (size_t)n : 0);
}

static void write_hotspots(app8_state* a, ui_agent_result* r, txt_json_writer* j, const c64_profile_data* data,
                           uint32_t frames, uint32_t top)
{
	const app8_symbols* syms = app8_syms();
	hotspot* table = (hotspot*)dd_arena_array(&a->scratch, HOT_SLOTS, sizeof(hotspot), _Alignof(hotspot));
	uint32_t* ranked;
	uint32_t used = 0;
	uint32_t pc;
	uint32_t i;
	char line[200];
	app8_json_key(j, "hotspots");
	txt_json_writer_array(j);
	ranked = (uint32_t*)dd_arena_array(&a->scratch, HOT_SLOTS, sizeof(uint32_t), _Alignof(uint32_t));
	if (table == NULL || ranked == NULL)
	{
		txt_json_writer_end_array(j);
		return;
	}
	memset(table, 0, (size_t)HOT_SLOTS * sizeof table[0]);
	for (pc = 0; pc < C64_PROFILE_PCS; ++pc)
	{
		const uint32_t key = a->profile_cycles[pc] != 0 ? hotspot_key(syms, (uint16_t)pc) + 1 : 0;
		uint32_t slot = (key * 2654435761u) & (HOT_SLOTS - 1);
		if (key == 0)
		{
			continue;
		}
		while (table[slot].key != 0 && table[slot].key != key)
		{
			slot = (slot + 1) & (HOT_SLOTS - 1);
		}
		if (table[slot].key == 0)
		{
			if (used >= HOT_SLOTS - 1)
			{
				continue;
			}
			table[slot].key = key;
			ranked[used++] = slot;
		}
		table[slot].cycles += a->profile_cycles[pc];
		table[slot].hits += a->profile_hits[pc];
	}
	/* The top of them, most cycles first. */
	for (i = 0; i < used && i < top; ++i)
	{
		uint32_t best = i;
		uint32_t k;
		for (k = i + 1; k < used; ++k)
		{
			if (table[ranked[k]].cycles > table[ranked[best]].cycles)
			{
				best = k;
			}
		}
		if (best != i)
		{
			const uint32_t t = ranked[i];
			ranked[i] = ranked[best];
			ranked[best] = t;
		}
	}
	for (i = 0; i < used && i < top; ++i)
	{
		const hotspot* h = &table[ranked[i]];
		const uint16_t base = (uint16_t)((h->key - 1) & 0xFFFFu);
		app8_name storage;
		const dd_string name = hotspot_name(syms, h->key - 1, &storage);
		const double pct = data->total_cycles > 0 ? 100.0 * (double)h->cycles / (double)data->total_cycles : 0.0;
		const double per_frame = (double)h->cycles / (double)frames;
		txt_json_writer_object(j);
		app8_json_string(j, "symbol", name);
		app8_json_int(j, "address", base);
		app8_json_hex(j, "hex", base);
		app8_json_number(j, "cycles_per_frame", per_frame);
		app8_json_int(j, "total_cycles", (int64_t)h->cycles);
		app8_json_number(j, "pct", pct);
		app8_json_int(j, "hits", (int64_t)h->hits);
		app8_json_where(j, base, false);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line, "\n  %-20.*s %6.0f c/f (%5.1f%%)", (int)name.len, (const char*)name.p,
		               per_frame, pct);
		app8_say(r, line);
	}
	txt_json_writer_end_array(j);
}

static void write_profile(app8_state* a, ui_agent_result* r, txt_json_writer* j, const script* s,
                          const c64_profile_data* data, uint32_t frames, uint32_t top)
{
	const double cycles_per_frame = (double)data->total_cycles / (double)frames;
	const double irq_per_frame = (double)data->irq_cycles / (double)frames;
	char line[400];
	app8_json_key(j, "profile");
	txt_json_writer_object(j);
	app8_json_int(j, "frames", frames);
	app8_json_int(j, "total_cycles", (int64_t)data->total_cycles);
	app8_json_number(j, "cycles_per_frame", cycles_per_frame);
	app8_json_int(j, "total_instructions", (int64_t)data->total_instructions);
	app8_json_int(j, "irq_count", (int64_t)data->irq_count);
	app8_json_number(j, "irq_cycles_per_frame", irq_per_frame);
	app8_json_int(j, "max_irq_cycles", (int64_t)data->max_irq_cycles);
	app8_json_int(j, "nmi_count", (int64_t)data->nmi_count);
	(void)snprintf(line, sizeof line,
	               "\nProfile (%" PRIu32 " frames): %.0f cyc/frame, %" PRIu64 " IRQs (%.0f cyc/frame, max %" PRIu64 ")",
	               frames, cycles_per_frame, data->irq_count, irq_per_frame, data->max_irq_cycles);
	app8_say(r, line);
	if (data->span.active)
	{
		const c64_span_profile* sp = &data->span;
		const double mean = sp->count > 0 ? (double)sp->total_cycles / (double)sp->count : 0.0;
		const double over = sp->count > 0 ? 100.0 * (double)sp->over_budget / (double)sp->count : 0.0;
		const char* end = s->span_end_label[0] != 0 ? s->span_end_label : s->span_start_label;
		app8_json_key(j, "span");
		txt_json_writer_object(j);
		app8_json_text(j, "start", s->span_start_label);
		app8_json_text(j, "end", end);
		app8_json_int(j, "count", (int64_t)sp->count);
		app8_json_number(j, "mean_cycles", mean);
		app8_json_int(j, "min_cycles", (int64_t)sp->min_cycles);
		app8_json_int(j, "max_cycles", (int64_t)sp->max_cycles);
		app8_json_int(j, "over_budget", (int64_t)sp->over_budget);
		app8_json_number(j, "over_budget_pct", over);
		txt_json_writer_end_object(j);
		(void)snprintf(line, sizeof line,
		               "\n  Span %s -> %s: %" PRIu64 " passes, mean %.0f cyc (min %" PRIu64 ", max %" PRIu64
		               "), %" PRIu64 " over 1-frame budget (%.1f%%)",
		               s->span_start_label, end, sp->count, mean, sp->min_cycles, sp->max_cycles, sp->over_budget,
		               over);
		app8_say(r, line);
	}
	write_hotspots(a, r, j, data, frames, top);
	txt_json_writer_end_object(j);
}

/* What a script's run left: the counts, the stop, the probes' samples. */
typedef struct script_run
{
	c64_debug_event stop;
	c64_profile_data profile;
	uint32_t frames_run;
	uint32_t profile_frames;
	int64_t cycles_run;
	bool stopped_by_text;
	bool profiled;
	uint32_t sample_count;
	uint32_t samples_dropped; /* the samples the probes made once SCRIPT_SAMPLES were kept, reported rather than lost */
	int64_t sample_frames[SCRIPT_SAMPLES];
	uint8_t* samples; /* SCRIPT_SAMPLES rows of probe_count values */
	uint8_t final_values[SCRIPT_PROBES];
} script_run;

static bool screen_has_locked(dd_string text)
{
	uint8_t storage[2048];
	return contains_ignoring_case(app8_screen_text_locked(dd_slice_u8_make(storage, sizeof storage)), text);
}

static void script_execute_locked(app8_state* a, const ui_agent_call* call, const script* s, script_run* run)
{
	const int64_t total = (int64_t)arg_number(call, "frames", 1.0);
	const bool stop_on_traps = ui_agent_arg_flag(call, cstr("stop_on_traps"), true);
	const dd_string stop_text = arg_text(call, "stop_on_text", NULL);
	const bool every = has(call, "probe_every");
	const int64_t probe_every = (int64_t)arg_number(call, "probe_every", 1.0);
	const bool profile = ui_agent_arg_flag(call, cstr("profile"), false);
	const int64_t profile_from = app8_whole(arg_number(call, "profile_from", 0.0), 0, total);
	const int64_t profile_to = app8_whole(arg_number(call, "profile_to", (double)total), 0, total);
	const int64_t start_cycles = c64_machine_cycles(a->machine);
	uint8_t last[SCRIPT_PROBES];
	bool have_last = false;
	bool active = false;
	int64_t f;
	uint32_t i;
	memset(last, 0, sizeof last);
	for (f = 0; f < total; ++f)
	{
		script_frame_locked(a, s, f);
		if (profile && !active && f >= profile_from && f < profile_to)
		{
			active = c64_machine_start_profile(a->machine, s->has_span, s->span_start, s->span_end) == DD_OK;
		}
		else if (active && f >= profile_to)
		{
			(void)c64_machine_stop_profile(a->machine, (dd_slice_u64){a->profile_cycles, C64_PROFILE_PCS},
			                               (dd_slice_u64){a->profile_hits, C64_PROFILE_PCS}, &run->profile);
			active = false;
			run->profiled = true;
		}
		app8_apply_joystick_locked();
		if (stop_on_traps)
		{
			run->stop = c64_machine_exec_frame_debug(a->machine, f == 0);
		}
		else
		{
			c64_machine_exec_frame(a->machine);
		}
		app8_discard_audio_locked();
		run->frames_run += 1;
		run->profile_frames += active ? 1u : 0u;
		if (s->probe_count != 0 && run->samples != NULL)
		{
			uint8_t now[SCRIPT_PROBES];
			bool want;
			for (i = 0; i < s->probe_count; ++i)
			{
				now[i] = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, s->probes[i].address);
			}
			want = every ? probe_every > 0 && f % probe_every == 0
			             : !have_last || memcmp(now, last, s->probe_count) != 0;
			if (want && run->sample_count == SCRIPT_SAMPLES)
			{
				run->samples_dropped += 1;
			}
			else if (want)
			{
				run->sample_frames[run->sample_count] = f;
				memcpy(run->samples + (size_t)run->sample_count * s->probe_count, now, s->probe_count);
				run->sample_count += 1;
				memcpy(last, now, s->probe_count);
				have_last = true;
			}
		}
		if (c64_debug_event_stopped(run->stop))
		{
			break;
		}
		if (stop_text.len != 0 && screen_has_locked(stop_text))
		{
			run->stopped_by_text = true;
			break;
		}
	}
	if (active)
	{
		(void)c64_machine_stop_profile(a->machine, (dd_slice_u64){a->profile_cycles, C64_PROFILE_PCS},
		                               (dd_slice_u64){a->profile_hits, C64_PROFILE_PCS}, &run->profile);
		run->profiled = true;
	}
	for (i = 0; i < s->probe_count; ++i)
	{
		run->final_values[i] = c64_machine_peek_space(a->machine, C64_MEMORY_RAM, s->probes[i].address);
	}
	run->cycles_run = c64_machine_cycles(a->machine) - start_cycles;
	(void)sys_atomic_add_uptr(&a->emu_frames, run->frames_run);
	if (c64_debug_event_stopped(run->stop))
	{
		a->last_stop = run->stop;
	}
	else
	{
		memset(&a->last_stop, 0, sizeof a->last_stop);
	}
	app8_capture_frame_locked();
}

static void write_probes(ui_agent_result* r, txt_json_writer* j, const script* s, const script_run* run)
{
	char line[160];
	uint32_t i;
	uint32_t k;
	app8_json_key(j, "final_probes");
	txt_json_writer_object(j);
	app8_say(r, "\nProbes:");
	for (i = 0; i < s->probe_count; ++i)
	{
		app8_json_int(j, s->probes[i].label, run->final_values[i]);
		(void)snprintf(line, sizeof line, " %s=$%02X", s->probes[i].label, run->final_values[i]);
		app8_say(r, line);
	}
	txt_json_writer_end_object(j);
	app8_json_key(j, "samples");
	txt_json_writer_array(j);
	for (k = 0; k < run->sample_count; ++k)
	{
		txt_json_writer_object(j);
		app8_json_int(j, "frame", run->sample_frames[k]);
		app8_json_key(j, "values");
		txt_json_writer_object(j);
		for (i = 0; i < s->probe_count; ++i)
		{
			app8_json_int(j, s->probes[i].label, run->samples[(size_t)k * s->probe_count + i]);
		}
		txt_json_writer_end_object(j);
		txt_json_writer_end_object(j);
	}
	txt_json_writer_end_array(j);
	app8_json_int(j, "samples_dropped", run->samples_dropped);
	if (run->samples_dropped != 0)
	{
		(void)snprintf(line, sizeof line, "\nSamples: %" PRIu32 " more not kept (the probes keep %d).",
		               run->samples_dropped, (int)SCRIPT_SAMPLES);
		app8_say(r, line);
	}
}

void app8_tool_run_script(void* ctx, ui_agent_call* call)
{
	app8_state* a = app8();
	ui_agent_result* r = ui_agent_call_result(call);
	const dd_arena_mark mark = dd_arena_save(&a->scratch);
	const bool pause_after = ui_agent_arg_flag(call, cstr("pause_after"), true);
	const double top_arg = arg_number(call, "profile_top", 20.0);
	const uint32_t top = top_arg >= 1.0 ? (uint32_t)app8_whole(top_arg, 1, 100) : 20u;
	script* s = (script*)dd_arena_alloc(&a->scratch, sizeof(script), _Alignof(script));
	script_run* run = (script_run*)dd_arena_alloc(&a->scratch, sizeof(script_run), _Alignof(script_run));
	char error[APP8_ERROR];
	char line[400];
	txt_json_writer* j;
	uint64_t t0;
	double elapsed_ms;
	bool stopped;
	(void)ctx;
	if (s == NULL || run == NULL)
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, "Out of memory.");
		return;
	}
	memset(run, 0, sizeof *run);
	if (!script_read(a, call, s, error, sizeof error))
	{
		dd_arena_restore(&a->scratch, mark);
		fail(r, error);
		return;
	}
	if (s->probe_count != 0)
	{
		run->samples = (uint8_t*)dd_arena_alloc(&a->scratch, (size_t)SCRIPT_SAMPLES * s->probe_count, 1);
		if (run->samples == NULL)
		{
			dd_arena_restore(&a->scratch, mark);
			fail(r, "Out of memory.");
			return;
		}
	}
	sys_atomic_store_u32(&a->paused, 1);
	t0 = sys_monotonic_ns();
	sys_mutex_lock_exclusive(&a->machine_lock);
	script_execute_locked(a, call, s, run);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	elapsed_ms = (double)(sys_monotonic_ns() - t0) / 1e6;
	stopped = c64_debug_event_stopped(run->stop);
	after_run(a, pause_after, stopped || run->stopped_by_text);

	j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	app8_json_int(j, "frames_run", run->frames_run);
	app8_json_int(j, "cycles_run", run->cycles_run);
	app8_json_number(j, "elapsed_ms", elapsed_ms);
	app8_json_text(j, "stop_reason", run->stopped_by_text ? "text" : app8_stop_reason_name(run->stop.reason));
	(void)snprintf(line, sizeof line, "Ran %" PRIu32 " frames (%" PRId64 " cycles) in %.1f ms", run->frames_run,
	               run->cycles_run, elapsed_ms);
	app8_say(r, line);
	if (stopped)
	{
		app8_json_key(j, "stop");
		app8_write_stop(j, &run->stop, line, sizeof line);
		app8_say(r, "\n");
		app8_say(r, line);
	}
	else if (run->stopped_by_text)
	{
		const dd_string text = arg_text(call, "stop_on_text", NULL);
		(void)snprintf(line, sizeof line, "\nStopped: matched screen text \"%.*s\"", (int)text.len,
		               (const char*)text.p);
		app8_say(r, line);
	}
	if (s->probe_count != 0)
	{
		write_probes(r, j, s, run);
	}
	if (ui_agent_arg_flag(call, cstr("profile"), false) && run->profiled && run->profile_frames > 0)
	{
		write_profile(a, r, j, s, &run->profile, run->profile_frames, top);
	}
	app8_say(r, "\n");
	app8_agent_view(j, &r->text, 20);
	txt_json_writer_end_object(j);
	dd_arena_restore(&a->scratch, mark);
}
