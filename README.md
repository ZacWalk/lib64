# lib64

[![Build](https://github.com/ZacWalk/lib64/actions/workflows/build.yml/badge.svg)](https://github.com/ZacWalk/lib64/actions/workflows/build.yml)

A compact Commodore 64 emulator packaged as a C++20 static library, plus a small
desktop app for Windows and Linux on the shared libdesktop platform layer.

The library is platform independent and does no file I/O: the host supplies
bytes and gets back a frame buffer and audio samples. Diffractor and ImageWalker
embed it to play SID tunes, run disks, tapes, cartridges and programs, and list
what they hold, sharing the [host library](#the-host-library) that runs it live
on a libdesktop desktop.

![lib64's host app playing Commando, a Commodore 64 game](docs/screenshot.png)

*Commando (Elite, 1985), started from its disk image, in play.*

## What it emulates

| Chip | Coverage |
|------|----------|
| 6510 CPU | Every opcode, the undocumented ones included, with per-instruction cycle counts and page-crossing penalties |
| Memory | Banking through the processor port, the BASIC, KERNAL and character ROMs, and the I/O registers apart from the RAM beneath |
| VIC-II | A 384×272 raster: every text and bitmap mode, 8 sprites with priority and collisions, the borders, raster interrupts and bad lines |
| SID | 6581 and 8580: three voices and each chip's own filter; `.sid` tunes play in an on-screen player |
| CIA ×2 | Timers, interrupts, time-of-day clocks, the keyboard matrix and two joysticks |
| Cartridge | `.crt` images in 8K, 16K and Ultimax modes, with the common bank-switching types |
| Disk | `.d64`, `.d71` and `.d81` as device 8, served through the KERNAL's LOAD |

It also starts a disk's file, a `.prg`, a `.p00` or a `.t64` as a user would,
and lists any of them as the C64 lists a directory. Not emulated: the IEC serial
bus, so a program that brings its own fastloader gets no disk; SAVE, and reading
a disk file through `OPEN`; and timing within an instruction.
[docs/design.md](docs/design.md#what-it-emulates) has the detail.

## Using it

Bring the repository in with `add_subdirectory` or `FetchContent` and link
`lib64::lib64`. It builds with the consumer's compiler, configuration and C
runtime, without the app or the test suite. A host sees `include/lib64/` alone;
the chips stay in `src/`.

```cmake
include(FetchContent)
FetchContent_Declare(lib64
    GIT_REPOSITORY https://github.com/ZacWalk/lib64.git
    GIT_TAG        <commit>)
FetchContent_MakeAvailable(lib64)
target_link_libraries(app PRIVATE lib64::lib64)
```

| Header | What it gives a host, in `namespace lib64` |
|--------|--------------------------------------------|
| `lib64/machine.h` | `machine`: a frame at a time, its picture and sound, keys and joysticks, starting a file as a user would (`autostart`, or `autostart_disk`, `autostart_prg`, `load_prg`, `load_crt`, `insert_disk`), SID tunes (`load_sid`, `sid_select_song`) and read-only snapshots for a monitor |
| `lib64/keyboard.h` | `key`, the C64's keys by name; `key_positions`, a key's place in the keyboard matrix - one position, or the left shift's and its own for a key the C64 types shifted, such as F2 or cursor up; `key_for_character`, the key that types a character |
| `lib64/media.h` | `identify`, telling a disk, tape, cartridge, program or SID tune apart; a disk's or a tape's directory, and its files in PRG form |
| `lib64/listing.h` | `list_media`, listing any of them as the C64 lists a directory; `draw_listing`, drawing the listing in the C64's characters |
| `lib64/sid.h` | `read_sid_tune`, a tune's header read without playing it; the clocks; `sid_snapshot`, what a SID monitor shows |
| `lib64/debug.h` | `debug_snapshot`, what a debugger shows: the CPU, banking, VIC-II, CIA and SID, and a disassembly window |
| `lib64/video.h` | The frame's size and format - 384x272 pixels of `0x00RRGGBB` - the palette and the character ROM |
| `lib64/result.h` | `result<T>` and `error`: how every call that can fail says why |
| `lib64/version.h` | `LIB64_VERSION_MAJOR`, `_MINOR`, `_PATCH` and `_STRING`, generated from the project's version |

```cpp
#include "lib64/keyboard.h"
#include "lib64/machine.h"

lib64::machine c64;
c64.set_render_enabled(true);                    // draw every VIC-II mode, not text alone
c64.set_audio_enabled(true);
c64.set_audio_sample_rate(48000);                // the audio device's rate

// A disk, tape, cartridge, program or SID tune, started as a user would.
if (const auto started = c64.autostart(file); !started)
	report(lib64::describe(started.error()));    // why it could not be: not a C64 file, cut short, ...

// A key the host pressed, as the C64 key it stands for: F2 holds left shift and F1.
for (const auto [row, col] : lib64::key_positions(lib64::key::f2))
	c64.queue_key(row, col, true);

std::vector<std::int16_t> samples(4096);
for (;;)                                         // the host's frame loop
{
	c64.exec_frame();                            // one PAL frame, to raster line 0
	const auto pixels = c64.framebuffer();       // 384x272, 0x00RRGGBB
	const auto count = c64.generate_audio(samples); // mono signed 16-bit, at the rate asked for
}
```

Every call that can fail answers a `lib64::result`, true on success and
otherwise holding an `error` - `unrecognised`, `truncated`, `malformed`,
`not_found` and the rest - that `lib64::describe` puts into words; nothing
throws but allocation. Bytes are copied where they are kept, and a machine is
used from one thread at a time ([the API's shape](docs/design.md#the-public-boundary)).
The headers document every call, and `app/app.cpp` is a complete host. A
prebuilt library needs the same architecture, configuration and C runtime as its
host.

### The host library

A desktop host on [libdesktop](https://github.com/ZacWalk/libdesktop) can also
link `lib64::host`, which Diffractor and ImageWalker share, in
`namespace lib64::host`:

- `lib64/host/session.h`: `session` runs a disk's or a tape's entry, a program
  or a cartridge live on a thread of its own, paced by libdesktop's sound
  output, each picture published whole; `keyboard` and `c64_key` make the host's
  keys the C64's joystick and keys.
- `lib64/host/sid_render.h`: `sid_tune_render` renders one tune of a `.sid` as a
  player reads it, kept so going back costs nothing, with each frame's registers
  for a SID monitor; `find_sid_tune_length` finds how long a tune lasts by
  running it apart; and the names a monitor shows.

CMake defines it wherever libdesktop's targets exist as lib64 is added - in
lib64's own build, and in a host that brings libdesktop in first - so the
library keeps no platform surface. [docs/design.md](docs/design.md#host-library)
has the detail.

## Building and testing

On Windows (Visual Studio, x64 and x86) the vendored
[dd](https://github.com/ZacWalk/dd) driver, run from PowerShell 7.4+, finds
Visual Studio; on Linux, GCC 13 builds through CMake's presets:

```powershell
.\dd.ps1 build                    # Debug and Release
.\dd.ps1 test --label headless    # build both, then run the suites with no visible UI
.\dd.ps1 run                      # build Release, then wait for the app to exit
```

```bash
cmake --preset linux-release && cmake --build --preset linux-release
ctest --preset linux-release
./bin/app8bit64r                  # start the app
```

[docs/building.md](docs/building.md) has the Linux packages the app needs, the
32-bit build, what each suite checks, the suite's toolbox and the app's icon.

## Documentation

- [docs/design.md](docs/design.md) - the public boundary, each chip, the
  execution model, the media readers and listing, the SID monitor hooks, the
  host library and app, and what each part leaves out.
- [docs/building.md](docs/building.md) - building and testing on Windows and
  Linux, and the test suite's toolbox.
- [docs/app.md](docs/app.md) - the desktop app: opening media, menus, keys,
  settings and its agent session.
- [AGENTS.md](AGENTS.md) - rules for contributors and coding agents.

## Licence

MIT; see [LICENSE](LICENSE). The licence does not cover the C64 ROM images -
`src/roms/` and the byte arrays in `src/rom-chars.cpp`,
`src/rom-kernal-basic.cpp` and `src/rom-kernal.cpp` - or the programs,
cartridges and tunes in `test/`, which belong to their copyright holders.

The app includes [libdesktop](https://github.com/ZacWalk/libdesktop), under the
Mozilla Public License 2.0: anyone distributing the app must tell its recipients
where to get libdesktop's source code, including any changes made to it.
`tools/iconlib.py` is vendored from libdesktop under the same licence.

lib64 is a native port of [turbo8bit](https://github.com/ZacWalk/turbo8bit), a
Commodore 64 emulator in JavaScript.
