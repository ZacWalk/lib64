# The lib64 app

A small Commodore 64 for Windows, Linux and macOS on
[libdesktop](../../libdesktop/README.md): `app/`, a complete host of
the library in C17 on libdesktop's views. [building.md](building.md) says how to build and start it,
[design.md](design.md#app8bit) how it is put together.

The app boots with [open-source ROMs](open-roms.md) by default, loaded from
`roms/` beside the executable (inside `Contents/Resources/` on macOS). Some
programs expect the original Commodore ROMs and may behave differently.
To override the bundled set, set `LIB64_ROM_DIR` to a directory containing
`kernal.rom` and `basic.rom` (8,192 bytes each) and `char.rom` (4,096 bytes).

Open a `.asm`, `.s`, `.bas`, `.prg`, `.p00`, `.t64`, `.crt`, `.sid`, `.d64`,
`.d71` or `.d81` through **File > Open**, by dropping it on the window, or on
the command line. Assembly files (`.asm`/`.s`/`.a`/`.6502`) are assembled
directly by lib64's two-pass 6502 assembler and entered as `SYS` does; `.bas`
files are tokenized as Commodore BASIC V2. Binary media is told apart by its
contents, but as a PRG has no signature, a program starts only from a file named
`.prg` or `.p00` to `.p99`, or with no extension. Opening uses the library's
`c64_machine_autostart_basic`, as a user would: a program, or a disk's or a
tape's first program, loads and runs - by `SYS` to its address where it loads
above BASIC - and a cartridge left in, which would start in its place, is
removed only after the new medium is accepted. A disk stays in the drive, so a
game that loads more through the KERNAL as it runs finds it; one with no
program goes in all the same, for `LOAD"$",8`, unless the open names an entry.
A `.sid` tune comes up in a player screen with its details, a running clock,
live per-voice level meters and its sub-tunes: **1**-**9** pick a sub-tune and
**X** stops playback. A file that cannot be opened or read (missing, or a
folder), is empty, is too big to be C64 media or is none is refused with a
message saying so, leaving the running machine alone; one that cannot start
says why.

| Menu | Items |
|---|---|
| **File** | Open (Ctrl+O); Eject Media (Ctrl+E), while a disk or cartridge is in; Exit |
| **Machine** | Reset (Ctrl+R), leaving a disk and a cartridge in, as the C64's power switch does; Pause (F9) |
| **Debug** | Step Into (Ctrl+F10); Step Over (F10); Step Out (Ctrl+Shift+F10); Step Frame (Shift+F10); Reload Source (Ctrl+Shift+R) |
| **Input** | Cursor Keys, Joystick 1, Joystick 2: where the arrow keys go, Space firing too with a joystick |
| **View** | Play (no debugging); Simple Debugger (compact retro telemetry panel); Advanced Debugger (native tabbed workbench with source/disassembly, 64 KiB hex viewer, 8-sprite/VIC/CIA/SID inspector, traps/stack/trace and picture overlays); Cycle Debug Mode (F11); Raster & Sprite Overlays |
| **Help** | Keyboard; About (F12) |

Pause, the Input modes, the View mode and Overlays carry a tick when on. Keys
are mapped by position, as VICE maps them; **Help > Keyboard** lists the
mapping and the shortcuts, one `key: meaning` line each (`Esc: RUN/STOP`). The
title bar states the media, input mode, pause state and whether audio started.

## Debugger views

In **Simple** mode, the retro debug panel's text shrinks to fit rather than
being cut off, so dragging the divider can narrow the panel until the text is
at the character ROM's own size, leaving the picture room for a larger whole
multiple. In **Advanced** mode, a workbench of libdesktop's controls adds a step
toolbar, a telemetry card (the machine's state, the PC's symbol and source line,
the registers and flags, banking and vectors, the chips in a line), 6502 source
and disassembly (double-click a line, or press Enter on it, to toggle a
breakpoint), a live 64 KiB memory hex viewer, tables of the sprites, the VIC-II's
colours and the SID's voices beside the VIC-II's and CIAs' registers, a
traps/stack/trace view, and optional raster-line and sprite-box overlays over the
C64 picture.

![App8bit's Advanced Debugger paused at FRAME_LOOP in a small 6502 raster example](screenshot-debug.png)

The panel widths, view mode, overlays flag, and the window's
placement are kept in `%APPDATA%\lib64\lib64.ini` on Windows, in
`lib64/lib64.ini` under `$XDG_CONFIG_HOME` (`~/.config`) on Linux and in
`~/Library/Preferences/lib64/lib64.ini` on macOS, beside the app's log, `lib64.log`.

`app8bit64r -mcp [file]` serves the window to an agent - a test, or a model
working for you - as every libdesktop application does
([docs/mcp.md](mcp.md) and
[libdesktop's docs/mcp.md](../../libdesktop/docs/mcp.md)):
out of sight, silent, keeping no files - its log is in memory alone - and reading
none of the settings above, unless `-mcp-ui:visible` asks for the window; either
way a session changes none of them. See [docs/mcp.md](mcp.md) for the configuration, C64 tools (`c64_open`,
`c64_list`, `c64_type`, `c64_wait`, `c64_joystick`, `c64_sid`, `c64_step`,
`c64_run_script`, `c64_debug`, `c64_memory`, `c64_trap`, `c64_snapshot`),
tiers and tests.

## Where this lives

| File | What it holds |
| --- | --- |
| `app/app.h` | the state every file reaches through `app8()`, `app8_state`, and the constants |
| `app/main.c` | the start and end, the command and menu tables, the settings, the title, the host keys' C64 keys |
| `app/machine.c` | opening sources and media (`open_media`, `app8_read_file`), `load_roms`, the emulator's thread |
| `app/views.c` | the menu bar, the screen and its overlay, the Simple panel, the Advanced workbench |
| `app/agent.c` | the twelve tools' table and help |
| `app/tools.c`, `app/tools_debug.c` | the tools' handlers: opening and running; inspecting and changing the machine |
| `app/symbols.c` | an assembly's or a symbol file's names, for the debugger and the tools |
| `app/selftest.c` | `-test`, the checks run in an offscreen window |
| `app/res/` | the icons |
