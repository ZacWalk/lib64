# The lib64 app

A small Commodore 64 for Windows, Linux and macOS on
[libdesktop](https://github.com/ZacWalk/libdesktop): `app/app.cpp`, a complete
host of the library. [building.md](building.md) says how to build and start it,
[design.md](design.md#host-application) how it is put together.

Open a `.asm`, `.s`, `.bas`, `.prg`, `.p00`, `.t64`, `.crt`, `.sid`, `.d64`,
`.d71` or `.d81` through **File > Open**, by dropping it on the window, or on
the command line. Assembly files (`.asm`/`.s`/`.a`/`.6502`) are assembled
directly by lib64's two-pass 6502 assembler and entered as `SYS` does; `.bas`
files are tokenized as Commodore BASIC V2. Binary media is told apart by its
contents, but as a PRG has no signature, a program starts only from a file named
`.prg` or `.p00` to `.p99`, or with no extension. Opening uses the library's
`autostart`, as a user would: a program, or a disk's or a tape's first program,
loads and runs - by `SYS` to its address where it loads above BASIC - and a
cartridge left in, which would start in its place, is removed first. A disk
stays in the drive, so games that load more as they run work; one with no
program goes in all the same, for `LOAD"$",8`. A `.sid` tune comes up in a
player screen with its details, a running clock, live per-voice level meters
and its sub-tunes: **1**-**9** pick a sub-tune and **X** stops playback. A file
that cannot be opened or read (missing, or a folder), is empty, is too big to be
C64 media or is none is refused with a message saying so, leaving the running
machine alone; one that cannot start says why.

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
In **Simple** mode, the retro debug panel's text shrinks to fit rather than
being cut off, so dragging the divider can narrow the panel until the text is
at the character ROM's own size, leaving the picture room for a larger whole
multiple. In **Advanced** mode, a native `libdesktop` workbench adds a step
toolbar, CPU/banking/vector status strip, syntax-highlighted 6502 source and
disassembly (click a line to toggle a breakpoint), a live 64 KiB memory hex
viewer, a sprite/VIC/CIA/SID inspector, a traps/stack/trace view, and optional
raster-line and sprite-box overlays over the C64 picture. The panel widths,
view mode, overlays flag, and the window's placement are kept in
`%APPDATA%\lib64\lib64.ini` on Windows and in `lib64/lib64.ini` under
`$XDG_CONFIG_HOME` (`~/.config`) on Linux.

`app8bit64r -mcp [file]` serves the window to an agent - a test, or a model
working for you - as every libdesktop application does
([docs/mcp.md](mcp.md) and
[libdesktop's docs/mcp.md](https://github.com/ZacWalk/libdesktop/blob/main/docs/mcp.md)):
out of sight, silent and reading none of the settings above, unless
`-mcp-ui:visible` asks for the window; either way a session changes none of
them. See [docs/mcp.md](mcp.md) for the configuration, C64 tools (`c64_open`,
`c64_list`, `c64_type`, `c64_wait`, `c64_joystick`, `c64_sid`, `c64_step`,
`c64_run_script`, `c64_debug`, `c64_memory`, `c64_trap`, `c64_snapshot`),
tiers and tests.
