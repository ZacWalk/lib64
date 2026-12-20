# App8bit's open-source ROMs

App8bit loads three unmodified firmware images, distributed separately from
the emulator:

| Installed file | Upstream source and licence |
| --- | --- |
| `basic.rom`, `kernal.rom` | `basic_c64.bin` and `kernal_c64.bin` from [Pascual's BASIC at 84f96d05](https://github.com/Pascual-Candel-Palazon/Pascuals-BASIC/tree/84f96d0563d636bc8b4917653d4b6a0eae67864e), under MIT terms. See `pascual-basic-source/LICENSE` and `pascual-basic-source/upstream/LICENSE-microsoft`. |
| `char.rom` | `chargen_openroms.rom` from [MEGA65 Open ROMs at 5192c683](https://github.com/MEGA65/open-roms/tree/5192c683a098204e835b8c5529ecd24c808eba92), under LGPL-3.0-or-later. See `open-roms-source/LICENSE`, `COPYING`, and `COPYING.LESSER`. |

Keep this notice and the `pascual-basic-source` and `open-roms-source`
directories with a staged distribution. They contain the sources, build
scripts, and licence texts. To rebuild BASIC and KERNAL with Python and cc65,
create `bin/` under `pascual-basic-source` and run its `build.sh`. The Open ROMs
font source is `open-roms-source/assets/8x8font.png`; its Makefile builds
`build/chargen_openroms.rom`.

The ROM files can be replaced without rebuilding app8bit. Keep BASIC and
KERNAL from the same ROM set and use `LIB64_ROM_DIR` to select an alternate
set without modifying the installation. See [app.md](app.md) for filenames
and sizes. lib64 knows this KERNAL by its hash, and traps its LOAD and its
editor's wait at their own addresses; any other KERNAL gets the stock
addresses ([design.md](design.md#media-and-the-load-trap)).

## Where this lives

| What | Where |
| --- | --- |
| The pinned archives and their hashes | `cmake/dd-dependencies.json`: `open-roms`, `pascual-basic` |
| The fetch, the copies beside the app, and the install | `CMakeLists.txt`: `lib64_open_roms`, `lib64_pascual_basic` |
| Reading the ROMs at start-up, and `LIB64_ROM_DIR` | `app/machine.c`: `load_roms` |
| Knowing this KERNAL by its hash | `src/machine.c`: `c64_machine_init` |
