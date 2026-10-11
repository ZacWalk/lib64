# lib64

A Commodore 64 emulator for Windows, Linux and macOS: a C17 library (prefix `c64_`) that runs a PAL C64 a frame at a
time, lib64::host, which runs one live over libdesktop's platform, and app8bit, an emulator and debugger on libdesktop's
views. The workspace's shared rules are in [dd's docs](../dd/README.md); this file holds what is particular to lib64.

## Commands

Run from the repository root: `.\dd.ps1 <command>` in PowerShell on Windows, `./dd <command>` on Linux and macOS.

| Task | Command |
| --- | --- |
| Build Debug and Release | `.\dd.ps1 build` |
| Test, headless | `.\dd.ps1 test-debug` (`test-release`, `test` for both); later arguments go to ctest |
| One suite | `ctest --preset debug -R lib64-media` (`linux-debug` on Linux), after a build |
| One case | `bin\lib64_testsd --data tests\data "media.*"`; `--list` names the cases |
| app8bit's tests | `ctest --preset debug -R app` (its self-test, manifest, agent and MCP tests) |
| Sanitizers | `.\dd.ps1 asan`; its programs stay in `build\x64-windows\asan\bin` |
| Format | `.\dd.ps1 fmt` (include, src, host, app and tests) |
| Build and start app8bit | `.\dd.ps1 run [file]` (`-gpu`, `-cpu`), with libdesktop checked out beside lib64 |
| Load the MSVC environment into this shell | `.\dd.ps1 env` |
| Remove the build folders | `.\dd.ps1 clean` |
| A 32-bit Windows build | [docs/building.md](docs/building.md#windows) |

## Layout

- `include/lib64/`: the public API, a header per subject; `machine.h` is the machine. `include/dd.h` is dd's.
- `src/`: the core, private to it and its suites. `machine_state.h` lays out the machine's block; `cpu.c` is the 6510,
  `machine_clock.c` the VIC-II's raster timing, `vic.c` its drawing, `machine_bus.c` the memory map and the CIAs,
  `sid.c` the SID, `machine_sid.c` the sound and the tune player, `machine_media.c` media and the LOAD trap,
  `cartridge.c` the cartridges. `sid_render.c` is lib64::sid; `rom-*.c` hold the ROM images lib64::roms ships.
- `host/`: lib64::host (`host/include/lib64/host/session.h`).
- `app/`: app8bit. `app.h` holds its state and says which thread owns each part.
- `tests/`: the core's suites, all in one program (`lib64_tests`), with their fixtures in `tests/data/`;
  `host_tests.c`, lib64::host's suite; `test_mcp_session.py`, app8bit's tools.
- `examples/embed/`: a standalone embedding, built and run as the `lib64-example` test.
- `tools/generate_icon.py` draws `app/res/`'s icons; `cmake/dd-dependencies.json` holds the pins.

## Rules

- **The core is bytes in, bytes out**: `src/` makes no system call, does no file I/O and starts no thread
  (`machine.h`); hosts read files and pass the bytes.
- **The caller's allocator**: nothing in `src`, `include`, `host` or `app` calls the C runtime's allocator; the
  `alloc-sites` test fails if one does ([memory.md](../dd/docs/memory.md#the-allocator)).
- **A machine is one block** (`c64_machine_size`, `c64_machine_init`). Its state refers inside the block by `dd_ref`
  offset, never by pointer (`src/machine_state.h`), so a snapshot is a copy of its bytes: keep new state pointer-free.
- **Lent bytes**: the machine reads the caller's ROMs and media in place and draws into the caller's picture;
  `machine.h` says how long each call holds what it is lent, and the caller keeps it alive, and the ROMs and media
  unchanged, until then.
- **One thread at a time per machine**; separate machines share nothing that changes. lib64::host's machine is its
  thread's alone; app8bit shares its machine under `machine_lock` ([design.md](docs/design.md#threads)).
- **Results**: every fallible call answers a `dd_status` ([dd-h.md](../dd/docs/dd-h.md#the-statuses)) and a failed
  call changes nothing; results of variable size are packed blocks ([memory.md](../dd/docs/memory.md#packed-blocks)).
- **Untrusted input**: a read of a disk, tape, cartridge, tune or program stays inside its bytes however damaged
  (`media.h`), and a restore checks each chip's state (`c64_vic_fits`, `c64_cart_fits`) before it takes any.
- **`C64_CHECK`** (`src/c64_base.h`) stops the program on a broken invariant, never on bad input
  ([c.md](../dd/docs/c.md#errors-and-checks)).
- **Public headers compile alone, as C and as C++** (`lib64-headers`): diffractor and imagewalker include them.
- **Layers**: lib64::sid uses the public API alone; lib64::host adds libdesktop's platform and sys; app8bit reaches the
  emulator through the public headers alone and is an application on libdesktop
  ([apps.md](../dd/docs/apps.md#the-design-in-brief)).
- **Timing**: the machine is a PAL C64; the CPU runs whole instructions and the VIC-II draws each line from its
  registers at cycle 35 ([design.md](docs/design.md#timing-and-accuracy)). A change to either reaches every raster
  effect.
- **The MSVC runtime is the consumer's**: never set `CMAKE_MSVC_RUNTIME_LIBRARY` in `CMakeLists.txt`. The `release`
  preset links it statically, so app8bit ships as one executable.
- **Consumers**: after a library change, build and test diffractor and imagewalker 3.0 too
  ([workspace.md](../dd/docs/workspace.md#what-depends-on-what)).

## Boundaries

- **Always:** keep dd's headers unchanged here (`dd-h`); run `.\dd.ps1 asan` after touching a chip, parser or snapshot.
- **Ask first:** changing a public header, the snapshot layout (`c64_machine_state` up to `dbg`), a packed block's
  magic, a pin in `cmake/dd-dependencies.json`, or the ROMs the app ships ([docs/open-roms.md](docs/open-roms.md)).
- **Never:** edit `src/rom-*.c`, which are frozen images; a host passes other ROMs in its `c64_config`.
- **Never:** include `src/` from `host/`, `app/` or a consumer; add what they need to a public header.
- **Never:** let an unseen run access the user's settings or app data (`app8_unseen_run`, `app.unseen`).

## Before finishing

1. Build: `.\dd.ps1 build`. Warnings are errors.
2. Test what the change touches: `ctest --preset debug -R lib64-<suite>`; then `.\dd.ps1 test`.
3. Format: `.\dd.ps1 fmt`.
4. After a change to the core or a public header, `.\dd.ps1 asan` and, on Linux or in WSL, `./dd asan`,
   then build and test diffractor and imagewalker.
   After a change to app8bit's tools, `docs/mcp.md` must still match `app/agent.c`; its tests need Python 3.9.
5. CI makes one Release build on Windows x64, Linux x64 and Linux ARM64. The sanitizers and the
   [32-bit build](docs/building.md) are run by hand; run both before a release.
6. Report the commands you ran, what failed, and the platforms you did not check.

## Documents

| Read | When |
| --- | --- |
| [docs/design.md](docs/design.md) | before changing how the parts fit together, the timing or the threads |
| [docs/app.md](docs/app.md) | before changing app8bit's menus, keys, opening or settings |
| [docs/mcp.md](docs/mcp.md) | before changing app8bit's agent tools |
| [docs/building.md](docs/building.md) | for the 32-bit build, Linux, staging the app and what each test covers |
| [docs/open-roms.md](docs/open-roms.md) | before changing the ROMs the app ships |
| [../dd/docs/memory.md](../dd/docs/memory.md) | before allocating, or handing data to another thread |
| [../dd/docs/threads.md](../dd/docs/threads.md) | before changing the emulator's thread, the session's, or a post |
| [../dd/docs/c.md](../dd/docs/c.md) | before writing C |
| [../dd/docs/testing.md](../dd/docs/testing.md) | before adding a test |
| [../dd/docs/apps.md](../dd/docs/apps.md) | before changing app8bit's views |
