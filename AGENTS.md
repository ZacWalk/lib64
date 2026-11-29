# lib64 Repository Guidance

A C++20 Commodore 64 emulator: a platform-independent static library (API
`include/lib64/`, emulator `src/`), a host library over libdesktop shared by
desktop hosts (`host/`), a Windows and Linux app (`app/`) and command-line test
suites (`test/`). Docs: [README.md](README.md) (overview, embedding),
[docs/building.md](docs/building.md), [docs/app.md](docs/app.md) and
[docs/design.md](docs/design.md) (how it works, what it does not emulate). Read
the design before changing `src/`.

## Project Boundaries

- `include/lib64/` (`namespace lib64`) is the whole public API - machine, media,
  keyboard, disk and tape reading, SID tunes, listing - and exposes no chip.
  CMake exports `include/` alone; `src/` is private, so no host, the app
  included, can include a chip header or reach `machine_state` (behind
  `lib64::machine`'s opaque `impl`). Hosts get chip state only as deliberate
  read-only views (`sid_snapshot`, `debug_snapshot`). Only the test suite drives
  chips directly, via `detail::machine_access` in `src/machine_state.h`.
- Keep the API's [one shape](docs/design.md#the-public-boundary): bytes in as
  `std::span<const std::uint8_t>`, copied where kept; every fallible call
  answers `lib64::result<T>` with an `error` saying why; nothing throws but
  allocation; headers state formats, units, thread and lifetime contracts,
  numbers as constants. `CMakeLists.txt`'s project version is the library's;
  `lib64/version.h` is generated from it.
- lib64 owns the C64's media formats (identification, directories, listing) and
  keyboard (keys, matrix positions, the key a character needs: `keyboard.h`).
  Other libraries and hosts ask lib64 rather than parse them again.
- `src/` keeps the [rules in the design](docs/design.md#rules-that-keep-this-working)
  and must link into Diffractor and other hosts unchanged.
- `host/` is `lib64::host`, shared by Diffractor, ImageWalker and other desktop
  hosts: the machine live on its own thread (`session`), host keys as C64 keys,
  SID tunes rendered for a player. It uses the public API and libdesktop's
  platform layer only - never `src/` or libdesktop's UI. CMake builds it only
  where libdesktop's targets exist; the core library never depends on it. A
  host's presentation (drawing, menus, its own keys) stays in the host.
- `app/` owns media files, the host-to-C64 key map (Escape for RUN/STOP, say),
  presentation, menus, settings and the audio clock, all through libdesktop. No
  Windows SDK or SDL header and no GUI of its own: one source serves Windows and
  Linux.
- A new app capability is a platform-neutral operation in the public headers,
  never a reach into `src/`.

## Coding Guidelines

- C++20, existing naming (`snake_case` types and functions).
- Layout is `.clang-format` (tabs, Allman braces, 120 columns). `.\dd.ps1 fmt`
  needs clang-format on the PATH (Visual Studio ships one in
  `VC\Tools\Llvm\x64\bin`) and formats only `include`, `src` and `tests` at the
  top level - here `include` and `src` - so format `app/`, `host/` and `test/`
  yourself: `clang-format -i (Get-ChildItem app, host, test -Recurse -Include *.cpp, *.h).FullName`
  in PowerShell. `.clang-format-ignore` skips the ROM images; fence hand-laid
  tables with `// clang-format off` / `// clang-format on`.
- No warnings at MSVC's `/W4` or GCC's `-Wall -Wextra`; clean against
  `.clang-tidy`'s bug-finding and performance checks. A deliberate exception is
  `// NOLINTNEXTLINE(check): reason` above its line.
- Keep it compact - a small, fast emulator. Add an abstraction only if it
  improves the library API or removes real duplication.
- Never hand-edit `src/rom-*.cpp` (ROM images as byte arrays) or build output in
  `bin/` or `build/`.
- Never edit the vendored [dd](https://github.com/ZacWalk/dd) (`dd.ps1`,
  `.dd/`; hashes in [docs/dd-upstream.json](docs/dd-upstream.json)); project
  settings go in `dd.psd1`. dd documents its
  [commands](https://github.com/ZacWalk/dd/blob/main/docs/cli.md#commands) and
  [CLI and MCP modes](https://github.com/ZacWalk/dd/blob/main/docs/mcp.md#two-modes).
- Never set `CMAKE_MSVC_RUNTIME_LIBRARY`: the C runtime is the consumer's. A
  standalone build gets CMake's default DLL runtime; a host such as Diffractor
  builds the library with its own.

## Validation

- `.\dd.ps1 test --label lib64` builds both configurations and runs the suites.
  A green build alone proves nothing: check for `FAIL` lines.
- The library and suite ship wherever Diffractor does: a change to `src/`,
  `test/`, the build or a public header must also build warning-free and pass
  both configurations on Linux (GCC, `-Wall -Wextra`) and Release on 32-bit
  Windows ([docs/building.md](docs/building.md) has the commands). dd's `--json`
  result counts warnings under `diagnostics`; the x86 build prints them inline.
- CI ([.github/workflows/build.yml](.github/workflows/build.yml)) builds and
  tests Debug and Release on Windows x64 and Linux x64 and ARM64, and Release on
  Windows x86, on every push and pull request.
- Verify `app/` changes with `.\dd.ps1 test --label headless` (adding the app's
  offscreen `-test` run with console check counts, and its agent-session smoke
  test), and on Linux with `ctest --preset linux-debug` or `pwsh ./dd.ps1 test`,
  which run the same on SDL's offscreen video driver. Launching the app is an
  explicit interactive check, never unattended verification.

## What The Tests Pin

`test/emulator-tests.cpp` and `test/listing-tests.cpp` are the contract;
`test/host-tests.cpp` is the host library's (a session's thread, pictures and
stop; the host keys it maps, Escape left to the host; a tune rendered, kept and
ended where a scan says). Before "fixing" emulation, check whether a test
encodes the current behaviour:

- **CPU**: results and flags for loads, binary and decimal arithmetic, logic,
  shifts, addressing modes, stack and branches; cycle counts with the
  page-crossing penalty; undocumented opcodes' results and flags, and their PC
  advance by table length.
- **Memory**: I/O registers and colour RAM apart from the RAM beneath.
- **VIC-II**: exact pixels for standard and multicolor text, bitmap mode and
  sprites; collisions and their interrupts; DEN blanking; 38-column and 24-row
  borders, the side border over sprites, an invalid mode's black, the character
  ROM in the VIC's view; the cycles bad lines and sprites take; sprite DMA
  starting only on the line a sprite's Y names; each sprite's pointer fetch in
  its own cycles (0-2 as a line ends, 3-7 as the next begins); the rows bad
  lines fetch across a mid-frame YSCROLL change, and idle state's byte at
  `$3FFF`; a register write showing on its line or the next by where in the
  line it lands; register read-back; the raster interrupt, also raised by
  writing the compare with the current line; `exec_frame` running to raster
  line 0, its picture one whole frame wherever the last run stopped.
- **CIA**: timer counting, reload, one-shot, force-load, cascade, interrupt
  latching; the time-of-day clock's latch, stop and alarm.
- **SID**: aliasing, filter resonance, both chips' cutoff ranges, output level,
  an NTSC tune's tempo and pitch.
- **Cartridge**: a 4K Ultimax ROM's reset vector; bank switching for EasyFlash,
  Simons' BASIC, Westermann, Zaxxon and RGCD.
- **Disk**: the KERNAL LOAD contract (carry, `X`/`Y` end address, RAM
  contents), relocating loads, `LOAD"$",8`, `FILE NOT FOUND`, PETSCII names,
  `.t64` archives, starting a disk's file or a `.prg` as a user would.
- **Media**: `identify` telling disk, tape, cartridge, program and tune apart;
  the readers' and loaders' errors.
- **Listing**: each row's text and screen codes for D64, D71 and D81
  directories (where it starts; chains that loop, stray or leave the disk; the
  512-row cap), T64 tapes, CRT cartridges, P00s and PRGs; each image's title;
  which rows run; the pixels drawn from the character ROM.
- **Full machine**: KERNAL cold boot to `READY.`; `PRINT 6*7` typed through the
  keyboard matrix; taps shorter than a frame through `queue_key`;
  RUN/STOP+RESTORE; the keys `keyboard.h` names (every character
  `key_for_character` knows typed at its `key_positions`, and shifted, function,
  cursor and modifier keys read by a running program); SID audio; the `.sid`
  player and monitor hooks; `example.prg`, `1942.d64` and the `.crt` fixtures.

Three conventions are pinned as the code has them - the `$D011` YSCROLL
baseline, the sprite Y offset, the Timer B cascade period (see
[docs/design.md](docs/design.md)). Change one only deliberately, with its test,
in the same commit.

Untested: CIA2's interrupts and the other cartridge types' bank switching.
Klaus Dormann's 6502 functional test is not in the suite; run it by hand with
`--run-bin`.
