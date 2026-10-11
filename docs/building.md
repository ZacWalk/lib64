# Building and testing lib64

The library and its suites build on Windows with Visual Studio, x64 and x86, on Linux with GCC and on macOS with
Clang. The session library `lib64::host` and the app also need libdesktop's C libraries, from a sibling
`../libdesktop` checkout: `LIB64_APPS` defaults on only when `DD_SIBLINGS` is on and that sibling has
`include/libdesktop/platform/audio.h`, so a checkout without it builds the library alone.

## Windows

`dd.ps1` finds Visual Studio and uses the CMake and Ninja that ship with it:

```powershell
.\dd.ps1 build             # both configurations
.\dd.ps1 test -L lib64     # build both, then run the suites below
.\dd.ps1 test -L headless  # the same gate, no visible UI
.\dd.ps1 asan -L headless  # isolated ASan Debug build and CTest
```

`./dd asan -L headless` does the same on Linux and macOS. A sanitizer build keeps its executables and intermediate
files under `build/<platform>/asan/`, not the shared `bin/`. GCC adds fatal UBSan; Clang and MSVC use ASan alone.

dd drives x64 only, so a 32-bit build enters the x86 MSVC environment itself:

```powershell
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
& $env:ComSpec /c "call `"$vs\VC\Auxiliary\Build\vcvarsall.bat`" x64_x86 >nul && cmake -S . -B build\x86-windows\release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl && cmake --build build\x86-windows\release && ctest --test-dir build\x86-windows\release"
```

The `release` preset links the C runtime statically (`CMAKE_MSVC_RUNTIME_LIBRARY`), so app8bit needs no Visual C++
Redistributable. A host that builds lib64 as a subproject chooses its own.

Every first-party C target builds with `dd_c_target` (`cmake/dd-c.cmake`):
[dd's warnings](../../dd/docs/c.md#warnings), as errors. `-DDD_WERROR=OFF` reports them without stopping the build,
to see them all at once.

## Linux

`g++`, `cmake` and `ninja-build` build the library and its suites:

```bash
cmake --preset linux-release && cmake --build --preset linux-release
ctest --preset linux-release     # or ./dd test, for both configurations
```

The host and the app also need the packages libdesktop's Linux build needs
([its README](../../libdesktop/README.md#building-and-testing)). `-DLIB64_APPS=OFF` builds without them.

## What the build makes

The libraries - `lib64`, `lib64_roms`, `lib64_sid` and, with libdesktop, `lib64_host` - and the intermediates stay
under `build/<platform>/<config>/`, with `include/lib64/version.h`, which configuring generates from the version in
`CMakeLists.txt`'s `project()`; a host that builds lib64 as a subproject finds it on the include path lib64 exports.
Executables land in `bin/`, with `.exe` on Windows:

| | Release | Debug |
|---|---|---|
| The suites | `lib64_tests` | `lib64_testsd` |
| The app | `app8bit64r` | `app8bit64d` |
| The host library's suite | `lib64_host_tests` | `lib64_host_testsd` |

A 32-bit build names them `lib64_tests32*`, `app8bit32*` and `lib64_host_tests32*`. The host and the app build
against the libdesktop checkout beside this one, or against the revision in `cmake/dd-dependencies.json` when
configured with `-DDD_SIBLINGS=OFF`. That pin does not provide libdesktop's C libraries, so an app build needs the
sibling. `.\dd.ps1 run` (or `./dd run`) builds and starts the app with its [built-in open-source ROMs](open-roms.md).
Only the desktop build fetches them.

## Staging the desktop app

After building with `-DLIB64_APPS=ON`, run `cmake --install <build-dir> --prefix <staging-dir>`, and distribute the
whole staging folder: the executable or macOS bundle, the
[source and licences of its open-source ROMs](open-roms.md), lib64's `LICENSE`, `docs/app.md`, and libdesktop's
licence as `share/lib64/libdesktop.LICENSE`. It holds neither the Commodore ROM images of `lib64::roms` nor the test
media. libdesktop is under the MPL-2.0: whoever distributes the app tells its recipients where to get the libdesktop
source it is built from ([libdesktop's licence](../../libdesktop/README.md#licence)).

The **Build** workflow's desktop gate, dispatched with `desktop` on, configures `release` with
`-DLIB64_APPS=ON -DDD_SIBLINGS=OFF`, runs the headless tests and stages the app: it tests the recorded pin, not a
developer's sibling checkout. Against a pin without libdesktop's C libraries it stops at configuring.

## Tests

`.\dd.ps1 test -L headless` (or `-L lib64`) runs, in both configurations:

- `lib64-cpu`, `lib64-vic`, `lib64-cia`, `lib64-sid_audio`, `lib64-sid`, `lib64-asm`, `lib64-listing`,
  `lib64-machine`, `lib64-media`, `lib64-debug` and `lib64-sid_render`: one suite of `lib64_tests` each, reading its
  fixtures from `tests/data/` (`--data`), on dd's runner ([testing.md](../../dd/docs/testing.md#the-runner)).
  `lib64_tests --list` names the cases, and patterns pick them: `lib64_tests --data tests/data "media.*"`.
- `lib64-headers`: each public header, and `lib64/host/session.h` when the host builds, compiled alone, as C and as
  C++.
- `lib64-example`: `examples/embed`, the standalone C17 embedding example, on synthetic ROMs.
- `dd-h`: `include/dd.h` and `tests/dd_test.h` are dd's own.
- `alloc-sites`: nothing in `src/`, `include/`, `host/` or `app/` calls the C runtime's allocator.
- `lib64-icon`: `tools/test_generate_icon.py`, the app's icon drawn in memory ([below](#the-apps-icon)), where Python
  3.9 or later is found.

With the host and the app enabled, also:

- `lib64-host`, the host library's suite (`tests/host_tests.c`): a session running on its thread and publishing
  pictures, placed in its caller's block and refusing each allocation in turn, the file limit, and the host's keys as
  the C64's.
- `lib64_app_manifest`, on Windows: the app embeds its application manifest.
- `lib64_app_headless`: the app with `-test`, in its own offscreen window - its views, textures and picture, keys sent
  through the window, commands and menus, opening media, the emulator's thread, settings, the debug modes and the audio
  pacer against a fake stream. ctest runs it on SDL's offscreen video driver on Linux and its dummy one on macOS, so it
  needs no display.
- `app8bit-agent` and `app8bit-mcp` ([mcp.md](mcp.md), [libdesktop's](../../libdesktop/docs/mcp.md#tests)): the
  handshake, the generic and C64 tools, controls and commands, a screenshot and the end of the session, out of sight.
  They need Python 3.9 or later.

The app's tests run with `LIB64_ROM_DIR` empty, so they use the built-in ROMs. Presets show successful output too.
After building, `ctest --preset debug -L headless -V --no-tests=error` reruns without rebuilding (`release` or
`linux-release` as appropriate).

## The app's icon

`python tools\generate_icon.py` regenerates the app's artwork in `app\res\` - C64 lettering over five horizontal
rainbow bands that fill the circle: `c64.ico` in nine sizes from 16 to 256 pixels; `app-icon.bmp` at 128, which
libdesktop embeds as the window's icon off Windows; and `app-icon.icns` at 512, the macOS bundle's icon. `--check`
compares without writing; `--output icon-128.png --size 128` writes one file at another size. The generator needs
only Python's standard library and the vendored `tools\iconlib.py`. `python tools\test_generate_icon.py`, the
`lib64-icon` test, checks the rainbow's coverage and the lettering.

## Where this lives

| What | Where |
| --- | --- |
| The options, targets, tests, ROM fetch and install | `CMakeLists.txt` |
| The presets, and the wrappers that drive them | `CMakePresets.json`, `dd.ps1`, `dd` |
| dd's C settings and checks | `cmake/dd-c.cmake`, `cmake/dd-h.cmake`, `cmake/alloc-sites.cmake` |
| The pins and how they are fetched | `cmake/dd-dependencies.json`, `cmake/dependencies.cmake` |
| `lib64/version.h`, and the ROMs built into the app | `cmake/version.h.in`, `cmake/open_roms.c.in` |
| CI, and the desktop gate | `.github/workflows/build.yml` |
| The suites, fixtures and agent test | `tests/`, `tests/data/`, `tests/test_mcp_session.py` |
| The icon | `tools/generate_icon.py`, `tools/iconlib.py`, `tools/test_generate_icon.py` |
