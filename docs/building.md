# Building and testing lib64

The library, its test suites and the app build on Windows with Visual Studio,
x64 and x86, and on Linux with GCC 13.

## Windows

The vendored [dd](https://github.com/ZacWalk/dd) driver, run from PowerShell
7.4+, finds Visual Studio and uses the CMake and Ninja that ship with it:

```powershell
.\dd.ps1 build                  # both configurations
.\dd.ps1 test --label lib64     # build both, then run the suites below
.\dd.ps1 test --label headless  # the same gate, no visible UI, real console check counts
.\dd.ps1 run                    # build Release, then wait for the app to exit
```

An unfiltered `.\dd.ps1 test` also starts the app to check that its window opens
and closes.

dd drives x64 only, so a 32-bit build enters the x86 MSVC environment itself:

```powershell
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
& $env:ComSpec /c "call `"$vs\VC\Auxiliary\Build\vcvarsall.bat`" x64_x86 >nul && cmake -S . -B build\x86-windows\release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=cl && cmake --build build\x86-windows\release && ctest --test-dir build\x86-windows\release"
```

## Linux

Besides `g++`, `cmake` and `ninja-build`, the app needs the development packages
of libdesktop's Linux backend, which builds SDL3 itself:
[.github/workflows/build.yml](../.github/workflows/build.yml) installs them, and
`-DLIB64_BUILD_APP=OFF` builds the library and its suite without them. dd's GUI
targets are Windows-only, so the app is started from `bin/`.

```bash
cmake --preset linux-release && cmake --build --preset linux-release
ctest --preset linux-release     # or pwsh ./dd.ps1 test, for both configurations
./bin/app8bit64r                 # start the app
```

## What the build makes

Executables land in `bin/`, with `.exe` on Windows:

| | Release | Debug |
|---|---|---|
| The app | `app8bit64r` | `app8bit64d` |
| The emulator suite | `lib64_tests` | `lib64_testsd` |
| The host library's suite | `lib64_host_tests` | `lib64_host_testsd` |

A 32-bit build names them `app8bit32*`, `lib64_tests32*` and
`lib64_host_tests32*`. The host library and its suite are built only where
libdesktop is, so not with `-DLIB64_BUILD_APP=OFF`. The library and the
intermediates stay under `build/<platform>/<config>/`, with
`include/lib64/version.h`, which configuring generates from the version in
`CMakeLists.txt`'s `project()`; a host that builds lib64 as a subproject finds it
on the include path lib64 exports.

The app builds against the libdesktop revision pinned in
`cmake/dd-dependencies.json`, or a sibling `..\libdesktop` checkout when there is
one.

## Tests

`.\dd.ps1 test --label headless` (or `--label lib64`) runs, in both
configurations:

- `lib64_tests`, the emulator suite (`test/emulator-tests.cpp`,
  `test/listing-tests.cpp`): the chips, the machine, the media readers and the
  listing. It prints a `PASS` or `FAIL` line per check and a total of the checks
  actually executed, and exits non-zero on any failure. It reads its fixtures
  from `test/` through the source path compiled in, so nothing is copied beside
  the executable.
- `lib64_host_tests`, the host library's suite (`test/host-tests.cpp`): a
  session running on its thread and publishing pictures, the host's keys as the
  C64's, and a SID tune rendered, kept and ended where a scan says. It reports
  as the emulator suite does.
- On Windows, a check that the app embeds its application manifest.
- The app itself with `-test`: an offscreen run of its layout, presentation,
  input, menus, media opening, worker, settings and audio paths that never shows
  or focuses a window. On Linux, ctest runs it on SDL's offscreen video driver,
  which needs no display.
- `app8bit-agent`, libdesktop's smoke test of the app's agent session
  ([its docs/agent.md](https://github.com/ZacWalk/libdesktop/blob/main/docs/agent.md#tests)):
  the handshake, the tools, controls and commands, a screenshot and the end of
  the session, out of sight. It needs Python 3.9 or later.

Presets show successful output too. After building,
`ctest --preset debug -L headless -V --no-tests=error` reruns without rebuilding
(`release` or `linux-release` as appropriate). To await the app's `-test` run
directly, pipe it: `& .\bin\app8bit64r.exe -test 2>&1 | Out-Host; $LASTEXITCODE`.
On Linux, `SDL_VIDEODRIVER=offscreen ./bin/app8bit64r -test` runs it directly,
and `SDL_VIDEODRIVER=x11` or `wayland` against a display, still unseen.

The suite doubles as a small toolbox:

```powershell
.\bin\lib64_testsd.exe --list-disk .\test\1942.d64            # list a disk image
.\bin\lib64_testsd.exe --run-disk .\test\1942.d64 "1942*"     # mount, LOAD, RUN
.\bin\lib64_testsd.exe --run-prg .\test\example.prg           # boot, load, run a PRG
.\bin\lib64_testsd.exe --run-bin <file> <loadHex> <startHex>  # run a raw 6502 binary
.\bin\lib64_testsd.exe --asm <file.asm>                       # assemble 6502 source
.\bin\lib64_testsd.exe --render-sid <file.sid> <out.wav> [seconds] [song]  # render a tune
.\bin\lib64_testsd.exe --snap <file> <out.bmp> [seconds] [name]  # start it, save the picture
```

## The app's icon

`python tools\generate_icon.py` regenerates `app\res\c64.ico` - vector C64
lettering over five horizontal rainbow bands that fill the circle, in nine
desktop sizes - and `app\res\app-icon.bmp`, the icon at 128 pixels, the window's
icon on Linux under X11. Wayland takes an application's icon from its desktop
launcher, which the app does not install. `--check` verifies without writing;
`--output tmp\icon-128.png --size 128` writes another size. The generator needs
only Python 3.9+'s standard library and the vendored `tools\iconlib.py` - no
font, graphics package or sibling checkout. `python tools\test_generate_icon.py`
checks the stripe coverage and lettering.
