# The lib64 app

A small Commodore 64 for Windows and Linux on
[libdesktop](https://github.com/ZacWalk/libdesktop): `app/app.cpp`, a complete
host of the library. [building.md](building.md) says how to build and start it,
[design.md](design.md#host-application) how it is put together.

Open a `.prg`, `.p00`, `.t64`, `.crt`, `.sid`, `.d64`, `.d71` or `.d81` through
**File > Open**, by dropping it on the window, or on the command line. Media is
told apart by its contents, but as a PRG has no signature, a program starts only
from a file named `.prg` or `.p00` to `.p99`, or with no extension. Opening uses
the library's `autostart`, as a user would: a program, or a disk's or a tape's
first program, loads and runs - by `SYS` to its address where it loads above
BASIC - and a cartridge left in, which would start in its place, is removed
first. A disk stays in the drive, so games that load more as they run work; one
with no program goes in all the same, for `LOAD"$",8`. A `.sid` tune comes up in
a player screen with its details, a running clock, live per-voice level meters
and its sub-tunes: **1**-**9** pick a sub-tune and **X** stops playback. A file
that cannot be opened or read (missing, or a folder), is empty, is too big to be
C64 media or is none is refused with a message saying so, leaving the running
machine alone; one that cannot start says why.

| Menu | Items |
|---|---|
| **File** | Open (Ctrl+O); Eject Media (Ctrl+E), while a disk or cartridge is in; Exit |
| **Machine** | Reset (Ctrl+R), leaving a disk and a cartridge in, as the C64's power switch does; Pause (F9) |
| **Input** | Cursor Keys, Joystick 1, Joystick 2: where the arrow keys go, Space firing too with a joystick |
| **View** | Debug Panel (F11) |
| **Help** | Keyboard; About (F12) |

Pause, the Input modes and Debug Panel carry a tick when on. Keys are mapped by
position, as VICE maps them; **Help > Keyboard** lists the mapping and the
shortcuts, one `key: meaning` line each (`Esc: RUN/STOP`). The title bar states
the media, input mode, pause state and whether audio started. The debug panel's
text shrinks to fit rather than being cut off, so dragging the divider can
narrow the panel until the text is at the character ROM's own size, leaving the
picture room for a larger whole multiple. The panel's width and visibility, and
the window's placement, are kept in `%APPDATA%\lib64\lib64.ini` on Windows and
in `lib64/lib64.ini` under `$XDG_CONFIG_HOME` (`~/.config`) on Linux.

`app8bit64r -mcp [file]` serves the window to an agent - a test, or a model
working for you - as every libdesktop application does
([libdesktop's docs/agent.md](https://github.com/ZacWalk/libdesktop/blob/main/docs/agent.md)):
out of sight, silent and reading none of the settings above, unless
`-mcp-ui:visible` asks for the window; either way a session changes none of
them. A session opens no file picker, so `c64_open` starts a file as
**File > Open** does; **File > Exit**, which would end the session, is refused
to the agent and left to the watching user. `ui_state` reports the media and its
kind, whether a disk and a cartridge are in, the arrow keys' mode, pause, the
debug panel, audio, a playing tune's sub-tune and, in a text mode, the screen's
text. `ui_input`'s keys reach the C64 by position, as the keyboard's do, so its
`press` steps type the C64's symbols on a US keyboard's keys - `(` for `*`, `[`
for `"` - while `c64_type` types the characters themselves at the screen editor:
a line of BASIC, quotes and all.
