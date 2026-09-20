/* lib64 by Zac Walker
 *
 * What app8bit tells an agent's session beside libdesktop's generic tools (docs/mcp.md): its twelve tools, as a table,
 * the help it gives, what status and the tools that act say the window shows, and what the tools share - arguments
 * that are addresses or symbols, a stop's words, the answer that says what the window shows.
 */

#include "app.h"

#include "libdesktop/sys/atomic.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static dd_string cstr(const char* s)
{
	return dd_string_cstr(s);
}

/* ---- The help ---------------------------------------------------------------------------------------------------- */

static const ui_agent_topic topics[] = {
	{DD_STR("overview"),
     DD_STR("Controlling and debugging the Commodore 64 in lib64:\n"
            "- status returns the loaded media, disk/cartridge flags, SID model, loaded symbol count, pause/trap state "
            "and (in text modes) the 40x25 text screen.\n"
            "- c64_open loads or assembles .asm/.s/.bas/.prg/.p00/.t64/.crt/.sid/.d64/.d71/.d81/.bin files or inline "
            "source text; reload=true re-reads and rebinds symbolic breakpoints/watchpoints.\n"
            "- c64_list inspects .d64/.d71/.d81/.t64 directories, .sid headers, or queries/resolves loaded symbols.\n"
            "- c64_trap sets symbolic breakpoints, read/write/change watchpoints (with value filters), BRK/JAM traps "
            "and "
            "the instruction trace ring buffer.\n"
            "- c64_step pauses and executes exact PAL frames, CPU instructions, step_over (JSR), step_out (RTS/RTI), "
            "run to VIC-II raster line, cycles, or until an address/symbol.\n"
            "- c64_run_script runs up to 30,000 PAL frames synchronously with scheduled joystick/key inputs, "
            "one-shot/repeating pokes, memory probes and a per-symbol cycle + IRQ + main-loop span profiler.\n"
            "- c64_debug inspects 6510 registers/flags, banking, IRQ/NMI vectors, full VIC-II + 8 sprites, "
            "symbol/source-annotated disassembly, stack call sites, trace, raw screen+colour dump and multi-space "
            "memory peek (cpu/ram/color/vic/cia1/cia2/sid).\n"
            "- c64_memory pokes bytes into any memory space, edits CPU registers, and snapshots/diffs ranges.\n"
            "- c64_snapshot saves and restores full in-memory C64 states without disturbing traps.\n"
            "- c64_type, c64_wait, c64_joystick and c64_sid handle interactive BASIC, waits, joysticks and SID.")},
	{DD_STR("assembly"),
     DD_STR("Developing and debugging 6502 assembly games:\n"
            "1. Call c64_open with path='...\\game.asm' (use start='pause' to break at entry, sid_model='8580' when "
            "needed, or start='assemble_only' to check syntax without resetting).\n"
            "2. Use c64_list to browse/resolve symbols and c64_trap to set breakpoints ('CHECK_HIT') or watchpoints "
            "('lives', kind='change') and enable trace_enabled=true.\n"
            "3. Drive gameplay deterministically with c64_run_script (inputs, pokes, probes, profile=true with "
            "span_start/span_end) or step with c64_step (frames/instructions/step_over/step_out/raster/until).\n"
            "4. Save checkpoints with c64_snapshot, inspect sprites/screen/stack/trace with c64_debug, edit the .asm "
            "file and call c64_open(reload=true) to re-assemble and rebind traps automatically.")},
	{DD_STR("keyboard"),
     DD_STR("Use c64_type for BASIC and KERNAL screen-editor input (ASCII mapped to PETSCII). For programs that scan "
            "the keyboard matrix directly, keys sends keys by position (Esc=RUN/STOP, PageUp=RESTORE, Tab=Commodore "
            "key, Home=CLR/HOME, F1..F8). Use c64_joystick or c64_run_script for joystick ports.")},
};

/* ---- The tools --------------------------------------------------------------------------------------------------- */

static const ui_agent_tool tools[] = {
	{.name = DD_STR("c64_open"),
     .title = DD_STR("Open, assemble or reload C64 code and media"),
     .description = DD_STR(
		 "Loads a game or program from a file path (.asm/.s/.a/.6502 assembly, .bas BASIC, .prg/.p00, .t64, .crt, "
		 ".sid, .d64/.d71/.d81, or raw .bin with load_address), from inline source text (source + "
		 "format='asm'|'basic'), "
		 "or by reloading the last opened file (reload=true, which automatically rebinds symbolic breakpoints and "
		 "watchpoints). Supports start='run' (default), 'pause' (break at entry before first instruction), or "
		 "'assemble_only' (validate/export without touching the running C64)."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"path\":{\"type\":\"string\",\"minLength\":1,\"description\":\"Full path of the C64 media, .asm, .bas or "
		 ".bin "
		 "file\"},"
		 "\"source\":{\"type\":\"string\",\"minLength\":1,\"description\":\"Inline 6502 assembly or BASIC source text "
		 "to "
		 "assemble/tokenize and load\"},"
		 "\"format\":{\"type\":\"string\",\"enum\":[\"asm\",\"basic\"],\"description\":\"Source language when inline "
		 "source is given (default 'asm')\"},"
		 "\"reload\":{\"type\":\"boolean\",\"description\":\"Re-read and reload the last opened file from disk, "
		 "rebinding symbolic traps\"},"
		 "\"entry\":{\"type\":\"string\",\"description\":\"Disk/tape program name or pattern, OR entry address/symbol "
		 "for "
		 ".asm/.bin/.prg\"},"
		 "\"song\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":256,\"description\":\"Optional 1-based sub-tune for "
		 "a "
		 ".sid file\"},"
		 "\"sid_model\":{\"type\":\"string\",\"enum\":[\"6581\",\"8580\"],\"description\":\"Select SID chip model "
		 "(6581 "
		 "or 8580) before starting\"},"
		 "\"load_address\":{\"type\":[\"integer\",\"string\"],\"description\":\"Load address (e.g. 2064 or '$0810') "
		 "when "
		 "opening a raw .bin file\"},"
		 "\"symbols_path\":{\"type\":\"string\",\"description\":\"Optional external symbol file (.lbl, .sym, "
		 ".sym.json) "
		 "to load alongside binary media\"},"
		 "\"start\":{\"type\":\"string\",\"enum\":[\"run\",\"pause\",\"assemble_only\"],\"description\":\"run "
		 "(default), "
		 "pause (break at entry PC), or assemble_only (check/export only)\"},"
		 "\"export_prg\":{\"type\":\"string\",\"description\":\"Optional output path to save assembled/tokenized code "
		 "as "
		 "a .prg (requires write tier)\"},"
		 "\"basic_stub\":{\"type\":\"boolean\",\"description\":\"When exporting an assembled .prg, prepend a '10 SYS "
		 "<origin>' BASIC header at $0801\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_open},
	{.name = DD_STR("c64_list"),
     .title = DD_STR("List disk/tape contents, SID header, or loaded symbols"),
     .description = DD_STR("Non-destructively inspects a .d64/.d71/.d81 disk directory, .t64 tape archive or .sid "
                           "tune header (pass path), OR queries the active assembly/external symbol table "
                           "(symbols=true with optional filter/kind, or resolve='<addr_or_symbol>')."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"path\":{\"type\":\"string\",\"minLength\":1,\"description\":\"Optional path to a .d64/.d71/.d81/.t64/.sid "
		 "file to inspect\"},"
		 "\"symbols\":{\"type\":\"boolean\",\"description\":\"List symbols currently loaded from assembly or an "
		 "external "
		 "symbol file\"},"
		 "\"filter\":{\"type\":\"string\",\"description\":\"Case-insensitive substring filter for symbol names\"},"
		 "\"kind\":{\"type\":\"string\",\"enum\":[\"all\",\"labels\",\"equates\"],\"description\":\"Filter symbol kind "
		 "(default 'all')\"},"
		 "\"resolve\":{\"type\":[\"integer\",\"string\"],\"description\":\"Resolve an address or symbol expression to "
		 "address, label and source location\"},"
		 "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":500,\"description\":\"Maximum symbols to return "
		 "(default 100)\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_READ_ONLY | UI_AGENT_TOOL_IDEMPOTENT | UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_list},
	{.name = DD_STR("c64_type"),
     .title = DD_STR("Type at the C64's screen editor"),
     .description = DD_STR("Types text into the KERNAL's keyboard buffer as the screen editor asks for keys - at "
                           "BASIC's READY. or an INPUT - with a line break as RETURN and lower case typed as the C64's "
                           "upper case. Answers once the screen editor has taken it (with the updated screen), or "
                           "after "
                           "five seconds of machine time drops what it did not ask for. For games that scan the "
                           "keyboard matrix directly, use keys or c64_joystick."),
     .input_schema = DD_STR("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\",\"description\":\"Text "
                            "to type (newlines press RETURN)\"}},\"required\":[\"text\"],"
                            "\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_type},
	{.name = DD_STR("c64_wait"),
     .title = DD_STR("Wait for C64 screen or frames"),
     .description = DD_STR("Waits until text appears (text) or disappears (gone) on the 40x25 C64 text screen, "
                           "autostarting finishes (autostart_done), or a number of PAL frames elapse (frames), then "
                           "returns the updated state and screen."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"text\":{\"type\":\"string\",\"description\":\"Substring to wait for on the C64 text screen "
		 "(case-insensitive)\"},"
		 "\"gone\":{\"type\":\"string\",\"description\":\"Substring to wait to disappear from the text screen\"},"
		 "\"autostart_done\":{\"type\":\"boolean\",\"description\":\"Wait until any queued typing/autostart "
		 "finishes\"},"
		 "\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":3000,\"description\":\"Wait until at least this "
		 "many "
		 "PAL frames have elapsed\"},"
		 "\"timeout_s\":{\"type\":\"number\",\"minimum\":0,\"maximum\":60,\"description\":\"Max seconds to wait "
		 "(default "
		 "10)\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_READ_ONLY | UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_wait},
	{.name = DD_STR("c64_joystick"),
     .title = DD_STR("Control a C64 joystick port"),
     .description = DD_STR("Drives joystick port 1 or 2 directly (independent of the Input menu arrow-key mode): pass "
                           "directions from up, down, left, right, fire (empty to release). With hold_s > 0 (default "
                           "0.2 when directions are given), holds for that long then releases; with hold_s = 0, leaves "
                           "the port in that state."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"port\":{\"type\":\"integer\",\"enum\":[1,2],\"description\":\"Joystick port (1 or 2, default 2)\"},"
		 "\"directions\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"up\",\"down\",\"left\","
		 "\"right\","
		 "\"fire\"]},\"description\":\"Lines pressed simultaneously; empty releases all\"},"
		 "\"hold_s\":{\"type\":\"number\",\"minimum\":0,\"maximum\":10,\"description\":\"Seconds to hold before "
		 "releasing (0 keeps state; default 0.2 when pressing)\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_joystick},
	{.name = DD_STR("c64_sid"),
     .title = DD_STR("Inspect or control SID audio, model and sub-tunes"),
     .description = DD_STR("Reads the live SID chip state (3 voices: frequency, pulse width, control/waveform, ADSR, "
                           "envelope level, muted; filter cutoff, resonance, volume; active sub-tune and chip model). "
                           "Optionally selects a 1-based sub-tune (song), switches chip model ('6581' or '8580'), or "
                           "mutes voices (mute_voices)."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"song\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":256,\"description\":\"Optional 1-based SID sub-tune "
		 "to select\"},"
		 "\"mute_voices\":{\"type\":\"array\",\"items\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":2},"
		 "\"description\":\"Optional list of voices (0..2) to mute; unmentioned voices are unmuted\"},"
		 "\"model\":{\"type\":\"string\",\"enum\":[\"6581\",\"8580\"],\"description\":\"Optional SID chip model to "
		 "switch to (6581 or 8580)\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_sid},
	{.name = DD_STR("c64_step"),
     .title = DD_STR("Step C64 frames, instructions, subroutines or raster lines"),
     .description = DD_STR("Pauses the background worker and steps synchronously while honouring breakpoints, "
                           "watchpoints, BRK and JAM traps. Supports PAL frames (default), exact CPU instructions, "
                           "step_over (skips JSR calls), step_out (runs until RTS/RTI), raster (runs to VIC-II raster "
                           "line 0..311), cycles, or until (one-shot breakpoint at an address or symbol). Leaves "
                           "paused "
                           "by default (pause_after=true)."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"mode\":{\"type\":\"string\",\"enum\":[\"frames\",\"instructions\",\"step_over\",\"step_out\",\"raster\","
		 "\"cycles\",\"until\"],\"description\":\"Stepping mode (inferred from parameters if omitted; defaults to "
		 "'frames')\"},"
		 "\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":3000,\"description\":\"PAL frames to execute when "
		 "mode='frames' (default 1)\"},"
		 "\"instructions\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":100000,\"description\":\"Exact 6510 "
		 "instructions to step\"},"
		 "\"cycles\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":5000000,\"description\":\"Exact CPU cycles to "
		 "run\"},"
		 "\"raster\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":311,\"description\":\"Target VIC-II raster line "
		 "to "
		 "run to\"},"
		 "\"until\":{\"type\":[\"integer\",\"string\"],\"description\":\"One-shot breakpoint address or symbol "
		 "expression to run until\"},"
		 "\"max_cycles\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":10000000,\"description\":\"Safety cycle cap "
		 "for "
		 "step_over/step_out/raster/until\"},"
		 "\"pause_after\":{\"type\":\"boolean\",\"description\":\"Leave paused after stepping (default true)\"}},"
		 "\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_step},
	{.name = DD_STR("c64_run_script"),
     .title = DD_STR("Run deterministic C64 input script, memory probes and cycle profiler"),
     .description = DD_STR("Executes up to 'frames' PAL frames synchronously at full native speed with frame-keyed "
                           "joystick/key inputs, optional one-shot or per-frame pokes, memory probes (sampled "
                           "periodically or on change), optional early stop on text or debug traps, and an optional "
                           "cycle profiler that aggregates CPU cycles per symbol/routine, measures IRQ time, and "
                           "tracks "
                           "main-loop span budgets (e.g. span_start='MAIN_LOOP' or span_start='SCREEN_WORK', "
                           "span_end='WAIT_FRAME')."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":30000,\"description\":\"Maximum PAL frames to "
		 "run\"},"
		 "\"pause_after\":{\"type\":\"boolean\",\"description\":\"Leave paused after finishing (default true)\"},"
		 "\"inputs\":{\"type\":\"array\",\"description\":\"Frame-scheduled joystick or keyboard events\",\"items\":{"
		 "\"type\":\"object\",\"properties\":{\"frame\":{\"type\":\"integer\",\"minimum\":0},\"port\":{\"type\":"
		 "\"integer\",\"enum\":[1,2]},\"directions\":{\"type\":\"array\",\"items\":{\"type\":\"string\","
		 "\"enum\":[\"up\","
		 "\"down\",\"left\",\"right\",\"fire\"]}},\"key\":{\"type\":\"string\"},\"pressed\":{\"type\":\"boolean\"}},"
		 "\"required\":[\"frame\"],\"additionalProperties\":false}},"
		 "\"pokes\":{\"type\":\"array\",\"description\":\"Frame-scheduled memory writes (set repeat=true to re-apply "
		 "every frame from 'frame' onward)\",\"items\":{\"type\":\"object\",\"properties\":{\"frame\":{\"type\":"
		 "\"integer\",\"minimum\":0},\"target\":{\"type\":[\"integer\",\"string\"]},\"bytes\":{\"type\":\"array\","
		 "\"items\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"minItems\":1},"
		 "\"space\":{\"type\":\"string\","
		 "\"enum\":[\"ram\",\"cpu\",\"color\",\"vic\",\"cia1\",\"cia2\",\"sid\"]},\"repeat\":{\"type\":\"boolean\"}},"
		 "\"required\":[\"frame\",\"target\",\"bytes\"],\"additionalProperties\":false}},"
		 "\"probes\":{\"type\":\"array\",\"items\":{\"type\":[\"integer\",\"string\"]},\"description\":\"Addresses or "
		 "symbols to read during and after the run\"},"
		 "\"probe_every\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000,\"description\":\"Record probe sample "
		 "every N frames (if omitted, records only when a probe value changes)\"},"
		 "\"stop_on_text\":{\"type\":\"string\",\"description\":\"Stop early when this case-insensitive substring "
		 "appears on the 40x25 text screen\"},"
		 "\"stop_on_traps\":{\"type\":\"boolean\",\"description\":\"Stop early on breakpoints/watchpoints/BRK/JAM "
		 "(default true)\"},"
		 "\"profile\":{\"type\":\"boolean\",\"description\":\"Collect per-symbol cycle profile and IRQ/span "
		 "metrics\"},"
		 "\"profile_from\":{\"type\":\"integer\",\"minimum\":0,\"description\":\"Start profiling at this relative "
		 "frame "
		 "(default 0)\"},"
		 "\"profile_to\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"Stop profiling at this relative frame "
		 "(default frames)\"},"
		 "\"span_start\":{\"type\":[\"integer\",\"string\"],\"description\":\"Optional label/address marking start of "
		 "a "
		 "measured loop/update span\"},"
		 "\"span_end\":{\"type\":[\"integer\",\"string\"],\"description\":\"Optional label/address marking end of the "
		 "span (defaults to span_start for loop period)\"},"
		 "\"profile_top\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":100,\"description\":\"Top hotspot symbols to "
		 "return (default 20)\"}},\"required\":[\"frames\"],\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_run_script},
	{.name = DD_STR("c64_debug"),
     .title = DD_STR("Inspect C64 CPU, VIC-II sprites, vectors, disassembly, stack, trace and memory"),
     .description = DD_STR("Side-effect-free snapshot of 6510 registers/flags, banking port $01, IRQ/NMI vectors, "
                           "VIC-II mode/raster/scroll/all 8 sprites/collisions, CIA timers, symbol-annotated "
                           "disassembly "
                           "(with source file:line), optional multi-space memory peek (cpu/ram/color/vic/cia1/cia2/sid "
                           "by address or symbol), optional stack decode (stack=true), instruction flight-recorder "
                           "trace "
                           "(trace=true), and raw 40x25 screen-code + colour-RAM dump (screen_dump=true)."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"address\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":65535,\"description\":\"Optional 16-bit C64 "
		 "address to peek\"},"
		 "\"symbol\":{\"type\":\"string\",\"description\":\"Optional symbol or address expression (e.g. 'lives', "
		 "'F_X+2', '$D800') to peek\"},"
		 "\"length\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":4096,\"description\":\"Bytes to peek when address "
		 "or symbol is given (default 64)\"},"
		 "\"space\":{\"type\":\"string\",\"enum\":[\"cpu\",\"ram\",\"color\",\"vic\",\"cia1\",\"cia2\",\"sid\"],"
		 "\"description\":\"Address space to peek (default 'cpu')\"},"
		 "\"disasm_target\":{\"type\":[\"integer\",\"string\"],\"description\":\"Optional address or symbol to "
		 "disassemble instead of around PC\"},"
		 "\"disasm_lines\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":64,\"description\":\"Instructions to "
		 "disassemble (default 12)\"},"
		 "\"stack\":{\"type\":\"boolean\",\"description\":\"Decode the 6502 hardware stack ($0100+SP..$01FF) with "
		 "candidate JSR call sites\"},"
		 "\"trace\":{\"type\":\"boolean\",\"description\":\"Include recent instructions from the flight-recorder trace "
		 "buffer\"},"
		 "\"trace_limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":256,\"description\":\"Maximum trace entries "
		 "to include (default 32)\"},"
		 "\"screen_dump\":{\"type\":\"boolean\",\"description\":\"Include raw 40x25 screen-code hex rows and "
		 "colour-RAM "
		 "nibble rows\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_READ,
     .flags = UI_AGENT_TOOL_READ_ONLY | UI_AGENT_TOOL_IDEMPOTENT | UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_debug},
	{.name = DD_STR("c64_memory"),
     .title = DD_STR("Write C64 memory or registers, and diff memory regions"),
     .description = DD_STR("Mutates emulated memory (ram/cpu/color/vic/cia1/cia2/sid by address or symbol) and/or "
                           "6510 CPU registers (pc/a/x/y/sp/status) to set up test states or unit-test routines. Also "
                           "supports diff_action='snapshot'|'diff'|'clear' to capture and compare byte-level changes "
                           "across a memory range (e.g. zero page $00-$FF)."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"writes\":{\"type\":\"array\",\"description\":\"Byte sequences to write\",\"items\":{\"type\":\"object\","
		 "\"properties\":{\"target\":{\"type\":[\"integer\",\"string\"]},\"bytes\":{\"type\":\"array\",\"items\":{"
		 "\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"minItems\":1},\"space\":{\"type\":\"string\",\"enum\":["
		 "\"ram\",\"cpu\",\"color\",\"vic\",\"cia1\",\"cia2\",\"sid\"]}},\"required\":[\"target\",\"bytes\"],"
		 "\"additionalProperties\":false}},"
		 "\"registers\":{\"type\":\"object\",\"description\":\"Optional CPU registers to set\",\"properties\":{\"pc\":{"
		 "\"type\":[\"integer\",\"string\"]},\"a\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
		 "\"x\":{\"type\":"
		 "\"integer\",\"minimum\":0,\"maximum\":255},\"y\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
		 "\"sp\":{"
		 "\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"status\":{\"type\":\"integer\",\"minimum\":0,"
		 "\"maximum\":"
		 "255}},\"additionalProperties\":false},"
		 "\"diff_action\":{\"type\":\"string\",\"enum\":[\"snapshot\",\"diff\",\"clear\"],\"description\":\"Capture or "
		 "compare a named byte snapshot of a memory region\"},"
		 "\"diff_name\":{\"type\":\"string\",\"description\":\"Name for the memory diff snapshot (default "
		 "'default')\"},"
		 "\"diff_target\":{\"type\":[\"integer\",\"string\"],\"description\":\"Start address or symbol for diff "
		 "snapshot "
		 "(default '$0000')\"},"
		 "\"diff_length\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":65536,\"description\":\"Bytes to capture for "
		 "diff snapshot (default 256)\"},"
		 "\"diff_space\":{\"type\":\"string\",\"enum\":[\"cpu\",\"ram\",\"color\",\"vic\",\"cia1\",\"cia2\",\"sid\"],"
		 "\"description\":\"Memory space for diff snapshot (default 'ram')\"}},\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_memory},
	{.name = DD_STR("c64_trap"),
     .title = DD_STR("Manage C64 breakpoints, watchpoints, BRK/JAM traps and trace"),
     .description = DD_STR("Adds, lists, removes or clears execution breakpoints and memory watchpoints (read, write, "
                           "change, rw, read_change with optional byte value filter), and configures break_on_brk, "
                           "break_on_jam, and the instruction trace flight recorder. Symbolic targets (e.g. 'IRQ_HUD', "
                           "'lives', 'F_X+1') automatically rebind to their new addresses when an assembly file is "
                           "reloaded."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"add_breakpoint\",\"add_watchpoint\",\"remove\","
		 "\"clear\","
		 "\"configure\"],\"description\":\"Operation to perform\"},"
		 "\"target\":{\"type\":[\"integer\",\"string\"],\"description\":\"Address or symbol expression for "
		 "add_breakpoint or start of add_watchpoint\"},"
		 "\"end\":{\"type\":[\"integer\",\"string\"],\"description\":\"Optional inclusive end address/symbol for "
		 "add_watchpoint\"},"
		 "\"length\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":65536,\"description\":\"Optional byte length for "
		 "add_watchpoint (default 1)\"},"
		 "\"kind\":{\"type\":\"string\",\"enum\":[\"write\",\"read\",\"change\",\"rw\",\"read_change\"],"
		 "\"description\":"
		 "\"Memory access kind for add_watchpoint (default 'write')\"},"
		 "\"value\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255,\"description\":\"Optional byte value filter "
		 "for "
		 "add_watchpoint\"},"
		 "\"ignore_count\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":1000000,\"description\":\"Skip first N hits "
		 "before breaking (add_breakpoint)\"},"
		 "\"temporary\":{\"type\":\"boolean\",\"description\":\"Auto-remove breakpoint once hit (add_breakpoint)\"},"
		 "\"id\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"Breakpoint or watchpoint id for "
		 "action='remove'\"},"
		 "\"clear_kind\":{\"type\":\"string\",\"enum\":[\"all\",\"breakpoints\",\"watchpoints\",\"trace\"],"
		 "\"description\":\"What action='clear' removes (default 'all')\"},"
		 "\"break_on_brk\":{\"type\":\"boolean\",\"description\":\"Break before executing BRK ($00) "
		 "(action='configure')\"},"
		 "\"break_on_jam\":{\"type\":\"boolean\",\"description\":\"Break on illegal JAM opcode (action='configure')\"},"
		 "\"trace_enabled\":{\"type\":\"boolean\",\"description\":\"Enable/disable instruction flight-recorder ring "
		 "buffer (action='configure')\"},"
		 "\"trace_size\":{\"type\":\"integer\",\"minimum\":16,\"maximum\":16384,\"description\":\"Trace ring buffer "
		 "capacity (action='configure', default 256)\"}},\"required\":[\"action\"],\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_trap},
	{.name = DD_STR("c64_snapshot"),
     .title = DD_STR("Save or restore in-memory C64 state snapshots"),
     .description = DD_STR("Saves or restores complete emulated C64 hardware state (RAM, colour RAM, CPU, VIC-II, "
                           "CIAs, SID, cartridge, disk) under a named slot without disturbing active "
                           "breakpoints/watchpoints. Useful for checkpointing gameplay states, branching tests, and "
                           "reproducing bugs deterministically."),
     .input_schema = DD_STR(
		 "{\"type\":\"object\",\"properties\":{"
		 "\"action\":{\"type\":\"string\",\"enum\":[\"save\",\"restore\",\"list\",\"delete\"],"
		 "\"description\":\"Snapshot "
		 "action\"},"
		 "\"name\":{\"type\":\"string\",\"minLength\":1,\"description\":\"Snapshot slot name (required for save, "
		 "restore, delete)\"}},\"required\":[\"action\"],\"additionalProperties\":false}"),
     .tier = UI_AGENT_TIER_WRITE,
     .flags = UI_AGENT_TOOL_NEEDS_WINDOW,
     .run = app8_tool_snapshot},
};

/* ---- What the tools share ---------------------------------------------------------------------------------------- */

void app8_say(ui_agent_result* r, const char* text)
{
	ui_agent_result_say(r, cstr(text));
}

void app8_json_text(txt_json_writer* j, const char* key, const char* value)
{
	txt_json_writer_member_text(j, cstr(key), cstr(value));
}

void app8_json_string(txt_json_writer* j, const char* key, dd_string value)
{
	txt_json_writer_member_text(j, cstr(key), value);
}

void app8_json_int(txt_json_writer* j, const char* key, int64_t value)
{
	txt_json_writer_member_integer(j, cstr(key), value);
}

void app8_json_number(txt_json_writer* j, const char* key, double value)
{
	txt_json_writer_member_number(j, cstr(key), value);
}

void app8_json_bool(txt_json_writer* j, const char* key, bool value)
{
	txt_json_writer_member_boolean(j, cstr(key), value);
}

void app8_json_hex(txt_json_writer* j, const char* key, uint32_t value)
{
	char text[8];
	(void)snprintf(text, sizeof text, "$%04X", value & 0xFFFFu);
	txt_json_writer_member_text(j, cstr(key), cstr(text));
}

void app8_json_key(txt_json_writer* j, const char* key)
{
	txt_json_writer_key(j, cstr(key));
}

void app8_json_where(txt_json_writer* j, uint16_t address, bool with_text)
{
	app8_where where;
	if (!app8_locate(app8_syms(), address, &where))
	{
		return;
	}
	if (where.file.len != 0)
	{
		app8_json_string(j, "file", where.file);
	}
	app8_json_int(j, "line", where.line);
	if (with_text && where.text.len != 0)
	{
		app8_json_string(j, "source_line", where.text);
	}
}

static bool address_of_number(double value, uint16_t* out, char* expr, size_t expr_cap, char* error, size_t error_cap)
{
	if (!(value >= 0.0 && value <= 65535.0 && (double)(uint16_t)value == value))
	{
		(void)snprintf(error, error_cap, "Address must be a whole number from $0000 to $FFFF.");
		return false;
	}
	*out = (uint16_t)value;
	(void)snprintf(expr, expr_cap, "$%04X", *out);
	return true;
}

static bool address_of_text(dd_string text, uint16_t* out, char* expr, size_t expr_cap, char* error, size_t error_cap)
{
	(void)snprintf(expr, expr_cap, "%.*s", (int)text.len, (const char*)text.p);
	return app8_resolve(app8_syms(), text, out, error, error_cap);
}

bool app8_arg_address(const ui_agent_call* call, const char* name, uint16_t* out, char* expr, size_t expr_cap,
                      char* error, size_t error_cap)
{
	const dd_string key = cstr(name);
	double value = 0.0;
	if (!ui_agent_arg_has(call, key))
	{
		(void)snprintf(error, error_cap, "Missing required argument '%s'.", name);
		return false;
	}
	if (ui_agent_arg_number(call, key, &value))
	{
		return address_of_number(value, out, expr, expr_cap, error, error_cap);
	}
	return address_of_text(ui_agent_arg_text(call, key, dd_string_make(NULL, 0)), out, expr, expr_cap, error,
	                       error_cap);
}

bool app8_node_address(const txt_json* doc, txt_json_node node, uint16_t* out, char* expr, size_t expr_cap, char* error,
                       size_t error_cap)
{
	switch (node == TXT_JSON_NONE ? TXT_JSON_NULL : txt_json_kind_of(doc, node))
	{
	case TXT_JSON_NUMBER:
		return address_of_number(txt_json_get_double(doc, node), out, expr, expr_cap, error, error_cap);
	case TXT_JSON_STRING: return address_of_text(txt_json_string(doc, node), out, expr, expr_cap, error, error_cap);
	case TXT_JSON_NULL:
	case TXT_JSON_FALSE:
	case TXT_JSON_TRUE:
	case TXT_JSON_OBJECT:
	case TXT_JSON_ARRAY: break;
	}
	(void)snprintf(error, error_cap, "Address must be an integer or a symbol/hex string.");
	return false;
}

int64_t app8_whole(double value, int64_t lo, int64_t hi)
{
	if (!(value > (double)lo))
	{
		return lo;
	}
	return value >= (double)hi ? hi : (int64_t)value;
}

/* A double that is a whole number from lo to hi, into out; false, with why in error, when it is not. The range is checked
   before the conversion, so no value is converted that does not fit. */
static bool whole_in(double value, int64_t lo, int64_t hi, const char* what, int64_t* out, char* error,
                     size_t error_cap)
{
	if (!(value >= (double)lo && value <= (double)hi && (double)(int64_t)value == value))
	{
		(void)snprintf(error, error_cap, "%s must be a whole number from %" PRId64 " to %" PRId64 ".", what, lo, hi);
		return false;
	}
	*out = (int64_t)value;
	return true;
}

bool app8_node_int(const txt_json* doc, txt_json_node node, int64_t lo, int64_t hi, const char* what, int64_t* out,
                   char* error, size_t error_cap)
{
	if (node == TXT_JSON_NONE || txt_json_kind_of(doc, node) != TXT_JSON_NUMBER)
	{
		(void)snprintf(error, error_cap, "%s must be a whole number from %" PRId64 " to %" PRId64 ".", what, lo, hi);
		return false;
	}
	return whole_in(txt_json_get_double(doc, node), lo, hi, what, out, error, error_cap);
}

bool app8_node_byte(const txt_json* doc, txt_json_node node, const char* what, uint8_t* out, char* error,
                    size_t error_cap)
{
	int64_t value = 0;
	if (!app8_node_int(doc, node, 0, 255, what, &value, error, error_cap))
	{
		return false;
	}
	*out = (uint8_t)value;
	return true;
}

bool app8_arg_int(const ui_agent_call* call, const char* name, int64_t lo, int64_t hi, int64_t fallback, int64_t* out,
                  char* error, size_t error_cap)
{
	const dd_string key = cstr(name);
	double value = 0.0;
	if (!ui_agent_arg_has(call, key))
	{
		*out = fallback;
		return true;
	}
	if (!ui_agent_arg_number(call, key, &value))
	{
		(void)snprintf(error, error_cap, "%s must be a whole number from %" PRId64 " to %" PRId64 ".", name, lo, hi);
		return false;
	}
	return whole_in(value, lo, hi, name, out, error, error_cap);
}

bool app8_check_limit(size_t count, size_t limit, const char* what, char* error, size_t error_cap)
{
	if (count <= limit)
	{
		return true;
	}
	(void)snprintf(error, error_cap, "%s: at most %zu are allowed, and %zu were given.", what, limit, count);
	return false;
}

bool app8_copy_text(char* to, size_t cap, dd_string from, const char* what, char* error, size_t error_cap)
{
	if (from.len >= cap)
	{
		(void)snprintf(error, error_cap, "%s is too long: at most %zu characters.", what, cap - 1);
		return false;
	}
	if (from.len != 0)
	{
		memcpy(to, from.p, from.len);
	}
	to[from.len] = 0;
	return true;
}

const txt_json* app8_arg_tree(const ui_agent_call* call, const char* name)
{
	app8_state* a = app8();
	const dd_string text = ui_agent_arg_json(call, cstr(name));
	dd_pack pack = dd_pack_alloc(a->alloc);
	const txt_json* doc = NULL;
	dd_error error;
	memset(&error, 0, sizeof error);
	if (text.len == 0 || txt_json_parse(text, &a->scratch, &pack, &doc, &error) != DD_OK)
	{
		return NULL;
	}
	return doc;
}

bool app8_arg_array(const ui_agent_call* call, const char* name, const txt_json** doc, char* error, size_t error_cap)
{
	const txt_json* tree;
	*doc = NULL;
	if (!ui_agent_arg_has(call, cstr(name)))
	{
		return true;
	}
	tree = app8_arg_tree(call, name);
	if (tree == NULL || txt_json_kind_of(tree, txt_json_root(tree)) != TXT_JSON_ARRAY)
	{
		app8_tree_free(tree);
		(void)snprintf(error, error_cap, "%s must be a JSON array.", name);
		return false;
	}
	*doc = tree;
	return true;
}

void app8_tree_free(const txt_json* doc)
{
	if (doc != NULL)
	{
		dd_block_free(&doc->block, app8()->alloc);
	}
}

void app8_write_stop(txt_json_writer* j, const c64_debug_event* ev, char* summary, size_t cap)
{
	const app8_symbols* syms = app8_syms();
	app8_name pc_name;
	app8_name address_name;
	app8_where where;
	const dd_string pc_sym = app8_format_symbol(syms, ev->pc, APP8_SYMBOL_REACH, &pc_name);
	const bool located = app8_locate(syms, ev->pc, &where);
	const char* reason = app8_stop_reason_name(ev->reason);
	int n;
	txt_json_writer_object(j);
	app8_json_text(j, "reason", reason);
	app8_json_int(j, "id", ev->id);
	app8_json_int(j, "pc", ev->pc);
	app8_json_hex(j, "pc_hex", ev->pc);
	app8_json_int(j, "raster", ev->raster);
	app8_json_int(j, "cycles", ev->cycles);
	if (pc_sym.len != 0)
	{
		app8_json_string(j, "symbol", pc_sym);
	}
	if (located)
	{
		if (where.file.len != 0)
		{
			app8_json_string(j, "file", where.file);
		}
		app8_json_int(j, "line", where.line);
		if (where.text.len != 0)
		{
			app8_json_string(j, "source_line", where.text);
		}
	}
	n = snprintf(summary, cap, "Stopped (%s) at $%04X", reason, ev->pc);
	if (pc_sym.len != 0 && n > 0 && (size_t)n < cap)
	{
		n += snprintf(summary + n, cap - (size_t)n, " (%.*s)", (int)pc_sym.len, (const char*)pc_sym.p);
	}
	if (located && n > 0 && (size_t)n < cap)
	{
		n += snprintf(summary + n, cap - (size_t)n, " [%.*s:%" PRId32 "]", (int)where.file.len,
		              (const char*)where.file.p, where.line);
	}
	if (ev->reason == C64_STOP_WATCHPOINT)
	{
		const dd_string address_sym = app8_format_symbol(syms, ev->address, 0x40, &address_name);
		app8_json_int(j, "address", ev->address);
		app8_json_hex(j, "address_hex", ev->address);
		app8_json_bool(j, "is_write", ev->is_write);
		app8_json_int(j, "old_value", ev->old_value);
		app8_json_int(j, "new_value", ev->new_value);
		if (address_sym.len != 0)
		{
			app8_json_string(j, "address_symbol", address_sym);
		}
		if (n > 0 && (size_t)n < cap)
		{
			if (ev->is_write)
			{
				n += snprintf(summary + n, cap - (size_t)n, " wrote $%04X: $%02X -> $%02X", ev->address, ev->old_value,
				              ev->new_value);
			}
			else
			{
				n += snprintf(summary + n, cap - (size_t)n, " read $%04X: $%02X", ev->address, ev->new_value);
			}
		}
		if (address_sym.len != 0 && n > 0 && (size_t)n < cap)
		{
			(void)snprintf(summary + n, cap - (size_t)n, " (%.*s)", (int)address_sym.len, (const char*)address_sym.p);
		}
	}
	txt_json_writer_end_object(j);
}

void app8_answer_view(ui_agent_result* r, int32_t matched)
{
	txt_json_writer* j = ui_agent_result_json(r);
	txt_json_writer_object(j);
	if (matched >= 0)
	{
		app8_json_bool(j, "matched", matched != 0);
	}
	app8_agent_view(j, &r->text, 20);
	txt_json_writer_end_object(j);
}

/* ---- What the window shows --------------------------------------------------------------------------------------- */

static const char* mode_name(app8_mode mode)
{
	switch (mode)
	{
	case APP8_PLAY: return "play";
	case APP8_SIMPLE: return "simple";
	case APP8_ADVANCED: return "advanced";
	}
	return "play";
}

static void add_text(ld_string_buf* text, const char* s)
{
	ld_string_buf_add(text, cstr(s));
}

/* What the title says, what is in the drive and the port, a tune's sub-tune, and in a text mode the screen's text. */
void app8_agent_view(txt_json_writer* json, ld_string_buf* text, size_t listed)
{
	app8_state* a = app8();
	const app8_arrows arrows_mode = (app8_arrows)sys_atomic_load_u32(&a->arrows);
	const app8_mode mode = (app8_mode)sys_atomic_load_u32(&a->mode);
	const bool paused = sys_atomic_load_u32(&a->paused) != 0;
	const bool playing = sys_atomic_load_u32(&a->sid_playing) != 0;
	const char* arrows;
	const char* kind = app8_media_kind_name(a->media_kind);
	uint8_t storage[2048];
	dd_string screen = dd_string_make(NULL, 0);
	c64_debug_event stop;
	uint32_t song = 0;
	uint32_t songs = 0;
	c64_sid_model sid_model = C64_SID_MOS6581;
	char line[320];
	switch (arrows_mode)
	{
	case APP8_JOYSTICK1: arrows = "joystick 1"; break;
	case APP8_JOYSTICK2: arrows = "joystick 2"; break;
	case APP8_CURSOR:
	default: arrows = "cursor keys"; break;
	}
	memset(&stop, 0, sizeof stop);
	if (a->machine != NULL)
	{
		sys_mutex_lock_exclusive(&a->machine_lock);
		stop = a->last_stop;
		sid_model = c64_machine_sid_model(a->machine);
		if (playing)
		{
			song = c64_machine_sid_song(a->machine);
			songs = c64_machine_sid_song_count(a->machine);
		}
		screen = app8_screen_text_locked(dd_slice_u8_make(storage, sizeof storage));
		sys_mutex_unlock_exclusive(&a->machine_lock);
	}
	app8_json_text(json, "media", a->media);
	app8_json_text(json, "kind", kind);
	app8_json_bool(json, "disk", a->disk_inserted);
	app8_json_bool(json, "cartridge", a->cart_inserted);
	app8_json_text(json, "arrow_keys", arrows);
	app8_json_bool(json, "paused", paused);
	app8_json_text(json, "debug_mode", mode_name(mode));
	app8_json_bool(json, "debug_panel", mode != APP8_PLAY);
	app8_json_bool(json, "overlays", sys_atomic_load_u32(&a->overlays) != 0);
	app8_json_bool(json, "audio", sys_atomic_load_u32(&a->audio_ok) != 0);
	app8_json_int(json, "frame", (int64_t)sys_atomic_load_uptr(&a->emu_frames));
	app8_json_text(json, "sid_model", sid_model == C64_SID_MOS8580 ? "8580" : "6581");
	app8_json_int(json, "symbols", (int64_t)app8_syms()->count);
	if (a->media[0] == 0)
	{
		add_text(text, "No media");
	}
	else
	{
		(void)snprintf(line, sizeof line, "%s (%s)", a->media, kind);
		add_text(text, line);
	}
	if (playing)
	{
		app8_json_int(json, "song", song);
		app8_json_int(json, "songs", songs);
		(void)snprintf(line, sizeof line, ", sub-tune %" PRIu32 " of %" PRIu32, song, songs);
		add_text(text, line);
	}
	(void)snprintf(line, sizeof line, ", arrow keys as %s", arrows);
	add_text(text, line);
	if (paused)
	{
		add_text(text, ", paused");
	}
	if (c64_debug_event_stopped(stop))
	{
		app8_json_text(json, "last_stop_reason", app8_stop_reason_name(stop.reason));
		app8_json_int(json, "last_stop_pc", stop.pc);
		(void)snprintf(line, sizeof line, " (%s at $%04X)", app8_stop_reason_name(stop.reason), stop.pc);
		add_text(text, line);
	}
	if (screen.len != 0)
	{
		app8_json_string(json, "screen", screen);
		if (listed > 0)
		{
			add_text(text, ". The screen:\n");
			ld_string_buf_add(text, screen);
		}
	}
}

/* ---- The hooks --------------------------------------------------------------------------------------------------- */

static void agent_update(void* ctx)
{
	(void)ctx;
	app8_update_commands();
}

static void agent_status(void* ctx, ui_agent_out* out)
{
	(void)ctx;
	ld_string_buf_add(out->text, cstr("\n"));
	app8_agent_view(out->json, out->text, 20);
}

static void agent_view(void* ctx, ui_agent_out* out, size_t listed)
{
	(void)ctx;
	app8_agent_view(out->json, out->text, listed);
}

/* What waits out wait_until_idle and a screenshot: a program still loading or typing. */
static void agent_busy(void* ctx, ui_agent_list* out)
{
	app8_state* a = app8();
	bool autostarting = false;
	(void)ctx;
	if (a->machine == NULL)
	{
		return;
	}
	sys_mutex_lock_exclusive(&a->machine_lock);
	autostarting = c64_machine_autostarting(a->machine);
	sys_mutex_unlock_exclusive(&a->machine_lock);
	if (autostarting && sys_atomic_load_u32(&a->paused) == 0)
	{
		ui_agent_list_add(out, cstr("autostarting"));
	}
}

static const ui_agent_app agent_app = {
	.name = DD_STR("lib64"),
	.version = DD_STR("0.2.0"),
	/* What the model is told of the application as a whole. */
	.instructions = DD_STR(
		"lib64 is a PAL Commodore 64 emulator and 6502 assembly development/debugging workbench (6510 CPU, VIC-II, SID "
		"6581/8580, dual CIAs, disk device 8, cartridge slot, built-in two-pass 6502 assembler and BASIC V2 "
		"tokenizer). "
		"Start with status to read media state and the 40x25 text screen (or screenshot for graphics/sprites). Use "
		"c64_open to load/assemble .asm/.s/.bas/.prg/.p00/.t64/.crt/.sid/.d64/.d71/.d81/.bin files or inline source "
		"(with "
		"start='run'|'pause'|'assemble_only', reload=true to rebind symbolic traps, sid_model='6581'|'8580', "
		"symbols_path, "
		"and optional export_prg). Use c64_list to browse disk/tape directories, SID headers or loaded symbols. Use "
		"c64_trap for symbolic breakpoints, read/write/change watchpoints, BRK/JAM traps and the instruction flight "
		"recorder; c64_step for frames, instructions, step_over, step_out, raster line or until; c64_run_script for "
		"fast "
		"deterministic input/poke/probe scripts and per-symbol cycle profiling; c64_debug for registers, vectors, all "
		"8 "
		"VIC-II sprites, symbol-annotated disassembly with source lines, stack, trace, screen dump and multi-space "
		"memory "
		"peeks; c64_memory for pokes, register edits and memory diffs; c64_snapshot for instant save/restore states; "
		"plus "
		"c64_type, c64_wait, c64_joystick and c64_sid."),
	.topics = topics,
	.topic_count = sizeof topics / sizeof topics[0],
	.tools = tools,
	.tool_count = sizeof tools / sizeof tools[0],
	.update = agent_update,
	.busy = agent_busy,
	.status = agent_status,
	.view = agent_view,
};

const ui_agent_app* app8_agent_app(void)
{
	return &agent_app;
}
