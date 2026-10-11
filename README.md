# lib64

[![Build](https://github.com/ZacWalk/lib64/actions/workflows/build.yml/badge.svg)](https://github.com/ZacWalk/lib64/actions/workflows/build.yml)

A compact Commodore 64 emulator in C17, with an embeddable library and
App8bit, a desktop emulator and 6502 debugger for Windows, Linux and macOS.

![App8bit in Play mode at the bundled Pascual's BASIC READY prompt](docs/screenshot.png)

## Desktop app

App8bit boots with Pascual's BASIC and KERNAL and the MEGA65 character ROM.
No ROM setup is needed. For software that requires the original Commodore ROMs,
use the [`LIB64_ROM_DIR` override](docs/app.md).

App8bit runs disks, tapes, cartridges, PRGs and P00s; plays SID tunes; assembles
6502 source; and tokenizes BASIC V2 listings. The
[Advanced Debugger](docs/app.md#debugger-views) shows source, disassembly,
memory and chip state, with breakpoints, watchpoints, tracing and profiling.
The [MCP server](docs/mcp.md) exposes these tools to agents.

A standalone checkout builds the core and tests without libdesktop. The
desktop app needs a compatible C libdesktop checkout beside lib64: the
current pin does not provide the C API. With that sibling in place, run
`.\dd.ps1 run` on Windows or `./dd run` on Linux or macOS. See
[building and staging](docs/building.md) for distribution.

## Embed lib64

The platform-independent core emulates the 6510, VIC-II, both SID models,
two CIAs and common cartridge hardware. It serves D64, D71 and D81 images
through the KERNAL's `LOAD`, unpacks G64, Zipcode and Lynx files into them, and
plays TAP tapes to the KERNAL. It does not emulate the IEC bus, disk fastloaders,
`SAVE`, disk reads through `OPEN`, or cycle-exact timing within an instruction.
See [the design](docs/design.md) for coverage and API contracts.

Add a checkout with `add_subdirectory` or `FetchContent`. The host supplies
ROMs, media, output buffers and an allocator; the library does no system
calls, file I/O or threading. See the [public headers](include/lib64/) and
link `lib64::sid` as well if you need streamed SID playback.

```cmake
add_subdirectory(lib64)
target_link_libraries(app PRIVATE lib64::lib64)
```

The [runnable embedding example](examples/embed/main.c) uses synthetic ROMs
to execute a program and produce pixels and audio without libdesktop.

```sh
cmake -S examples/embed -B build/embed
cmake --build build/embed
ctest --test-dir build/embed -C Debug -V
```

## Build and test

Run `.\dd.ps1 test -L headless` on Windows or `./dd test -L headless` on
Linux or macOS. [Build instructions](docs/building.md) cover toolchains,
x86, sanitizers and the headless suites.

## Licence

lib64 is [MIT-licensed](LICENSE). App8bit ships the
[replacement ROMs and their sources](docs/open-roms.md) under their own
licences and uses [libdesktop](../libdesktop/README.md)
(MPL-2.0). The reference Commodore ROMs in `lib64::roms` and third-party
test media are not covered by lib64's MIT licence or included in the app package.
