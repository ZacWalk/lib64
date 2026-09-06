# lib64 design

How the emulator is put together, why, and what each part leaves out. The
[README](../README.md) shows how to embed it; [building.md](building.md) how to
build and test it.

## What it emulates

| Chip | Coverage |
|------|----------|
| 6510 CPU | Every opcode, the undocumented ones included; every addressing mode, with the indirect-`JMP` page-wrap bug; BCD arithmetic; `BRK`/`RTI`/`IRQ`/`NMI`; per-instruction cycle counts with page-crossing penalties |
| Memory | Full banking through the processor port at `$00`/`$01`; the BASIC, KERNAL and character ROMs; the I/O registers kept apart from the RAM beneath |
| VIC-II | A 384×272 raster: standard, multicolor and extended-colour text, standard and multicolor bitmap, 38-column and 24-row borders, 8 sprites with expansion, priority and collisions, raster interrupts, bad lines and sprite DMA shaping the display and taking the CPU's cycles; VICE's 16-colour palette |
| SID | 6581/8580: three voices with ADSR envelopes, each chip's own filter, band-limited output at the host's sample rate; `.sid` (PSID/RSID) tunes, PAL or NTSC, in an on-screen player |
| CIA ×2 | Timers, interrupts, time-of-day clocks and their alarms, the full keyboard matrix, two joysticks |
| Cartridge | `.crt` images in 8K, 16K and Ultimax modes, with bank switching for the common hardware types, EasyFlash among them |
| Disk | `.d64`/`.d71`/`.d81` as device 8: the KERNAL's LOAD is served from the image, so a program can load files as it runs, and `LOAD"$",8` lists the directory |

It also starts a disk's or a `.t64` tape's file, a `.prg` or a `.p00` as a user
would (`autostart_disk` types `LOAD"name",8,1` and `RUN` once BASIC is ready),
and lists a disk, tape, cartridge or program as the C64 lists a directory.

Not emulated: the IEC serial bus, so a program with its own fastloader gets no
disk; SAVE, and reading a disk file through `OPEN`; and cycle-exact timing
within an instruction, which some demos need. Each section below lists what its
part leaves out.

## Shape

| Path | Role |
|---|---|
| `include/lib64/` | The public API, in `namespace lib64` |
| `src/` | The emulator: the `lib64` static library, built with MSVC or GCC. Platform independent: no Windows headers, file system or threads |
| `host/` | The [host library](#host-library), `lib64::host`, which desktop hosts share over libdesktop |
| `app/` | A Windows, Linux and macOS host on libdesktop. Owns media and source files, host-to-C64 key mapping, Play/Simple/Advanced debugger views, menus, settings, MCP tools, and the emulation thread and audio clock |
| `test/` | A console harness that drives the library headlessly, and its fixtures |

`host/` and `app/` use the public headers alone, a hard boundary around the
library. The library takes and returns bytes: the host reads files and presents
the frame and PCM buffers the library fills. Nothing in `src/` knows what a file
or a window is.

### The public boundary

`lib64::machine` is the embeddable façade over `machine_state`
(`src/machine_state.h`), the whole machine as plain data, held behind an opaque
`machine::impl` that also keeps the host's queued keys. CMake exports only
`include/`, so a host cannot name a chip or the state: it gets copies -
`capture_sid()`'s `sid_snapshot`, `capture_debug()`'s `debug_snapshot`,
`peek()`, `cycles()`, `key_held()`, `joystick()` - and cannot perturb the
machine. The test suite reaches the state through `detail::machine_access`,
which only `src/` defines. Every source is in `namespace lib64` but the ROM
images, which keep their dumped names.

The API keeps one shape:

- Bytes go in as `std::span<const std::uint8_t>`, copied where they are kept.
- A call that can fail answers a `lib64::result<T>` (`result<>` if it only
  acts): true on success, else holding an `error` - `empty`, `unrecognised`,
  `truncated`, `malformed`, `not_found`, `out_of_range`, `no_media` or
  `too_small` - that `describe()` puts into words. Nothing throws but
  allocation.
- The frame's size and format, the audio's and the clocks are constants in the
  headers.
- A machine is used from one thread at a time; separate machines share nothing
  that changes (the SID's tables are built once, under a function-local static).
- `lib64/version.h` is generated from the version in `CMakeLists.txt`'s
  `project()`.

## Execution model

`cpu_exec(machine_state*, cycles)` drives everything. Each pass of its loop is
one instruction, and the chips advance by exactly the cycles it took:

```
while (budget remains)
    service NMI / IRQ           (7 cycles, at the instruction boundary)
    KERNAL LOAD trap            (see "Disk" below)
    fetch opcode, execute
    clock_ticks += ticktable[opcode]  (+1 if a page cross earns a penalty)
    step_hardware(cycles just spent) -> tick CIA1, CIA2, VIC
```

There is no scheduler and no event queue. A chip sees time only at instruction
granularity - but for the CPU's writes to the VIC, which it applies in the cycle
the instruction makes them ([VIC-II](#vic-ii)) - and the whole machine is one
function call with no allocation, which keeps it embeddable.

`clock_ticks` is the single clock: audio, raster position and CIA timers are all
measured against it, so they cannot drift apart.

A PAL frame is 63 cycles × 312 raster lines = 19656 cycles
(`pal_cycles_per_frame`). Hosts call `exec_frame()` once per frame. It runs to
the end of the frame the raster is in, as RASTER comes round to line 0 above the
picture, so the frame buffer holds one whole frame. A run overshoots by the rest
of the instruction it ends in, and `exec_frame` takes those cycles off the next
frame: fixed runs of `pal_cycles_per_frame` would end later each frame, until
the seam between frames crept down the picture and tore whatever moved.

## Memory bus and banking

`ram_read`/`ram_write` are the only way into memory, each a table lookup on the
address's high byte:

- `read_map[256]`: `0` RAM, `1` BASIC, `2` KERNAL, `3` character ROM, `4` I/O,
  `5` cartridge ROML, `6` cartridge ROMH.
- `write_map[256]`: `0` RAM, `1` I/O. Writes always reach the RAM under a ROM,
  so only the `$D0-$DF` pages are ever `1`.

`update_memory_map()` rebuilds both from the processor port at `$00`/`$01`
(LORAM/HIRAM/CHAREN, honouring the data direction register) and the cartridge's
`/EXROM` and `/GAME` lines. It runs on every write to `$00`/`$01` and every
`$DE00-$DFFF` access, so it early-outs on a cached `memory_map_key`.
Consequences:

- Cartridge ROM is visible only while the processor port *asks* for ROM, so a
  cartridge can write `$34` to `$01` to reach the RAM underneath itself.
- Ultimax (`/GAME` asserted, `/EXROM` not) is its own case: the cartridge owns
  the map, there is no BASIC, KERNAL or character ROM, and I/O is visible
  regardless of CHAREN.
- The I/O chips keep their registers apart from `RAM[]` - the VIC's 64 in
  `vic.regs`, colour RAM in `color_ram`, each CIA's 16 in `regs` - so with I/O
  banked out a write to `$D000-$DFFF` reaches the RAM beneath, where programs
  keep sprites and bitmaps, and banking I/O back in finds the chips unchanged.
  Colour RAM's high nybble reads as `0`, not open bus. With no cartridge,
  `$DE00-$DFFF` reads `$FF` and ignores writes.

## CPU

`src/cpu.cpp` is a switch-per-opcode interpreter over `machine_state::cpu`.

- Every opcode and addressing mode, with correct zero-page and pointer wrapping
  and the indirect-`JMP` page-boundary bug. The undocumented opcodes, which
  crunchers, loaders and games use, run as a 6510 runs them: the stable ones
  (`SLO`, `RLA`, `SRE`, `RRA`, `SAX`, `LAX`, `DCP`, `ISC`, `ANC`, `ALR`, `ARR`,
  `SBX`, `LAS` and the NOPs) exactly, and the unstable ones (`ANE`, `LXA`,
  `SHA`, `SHX`, `SHY`, `TAS`) with the `$EE` constant and the address behaviour
  most C64s show.
- Cycle counts come from `ticktable[256]`; `penalty_op()` gives the
  page-crossing penalty only to the indexed reads that earn it.
- Read-modify-write instructions make the dummy write, which is what makes
  `INC $D019` and `DEC $DC0D` acknowledge an interrupt.
- Instruction lengths come from `opcodes[256].length` in `opcodes.cpp`, the
  single source of truth the disassembler and the assembler share; `0` marks a
  JAM.
- NMI is edge-triggered and always taken; IRQ is level-triggered and gated on
  the interrupt-disable flag. `machine::irq()` raises the expansion port's IRQ
  line, a third source beside the CIA and VIC, released once taken.

Not emulated:

- A JAM leaves the CPU spinning on itself, as a halted 6510 would, until reset.
- Indexed addressing makes none of the 6510's dummy reads, which only an I/O
  register with a read side effect can notice.
- Interrupts are sampled at the instruction boundary rather than in the
  penultimate cycle, and `CLI`, `SEI` and `PLP` act without the one-instruction
  delay. Only cycle-exact raster code notices.

## VIC-II

`vic_render_scanline(s, line)` renders one raster line into
`machine_state::framebuffer`, 384×272 pixels of packed `0x00RRGGBB`. Rendering
is opt-in (`set_render_enabled`), so headless use stays cheap.

`tick_vic` runs each raster line's events as `step_hardware` gives it the
cycles, counting from the cycle in which RASTER moves on:

| Cycle | Event |
|---|---|
| 0 | The raster interrupt is raised if its compare matches the new line |
| 11, on a bad line | BA falls for the 40 character fetches; VC is loaded from VCBASE and RC cleared |
| 15 | Each sprite's MCBASE takes its next row; one that has fetched its 21 rows ends its DMA |
| 35 | Halfway through the character fetches, the line is drawn |
| 54 | Sprite DMA starts for each enabled sprite whose Y is this line |
| 57 | The next line's sprites are chosen; after a row's eighth line VCBASE moves on to the next row and the display idles, unless a bad line follows at once |
| 57, 59, 61, then 0, 2, 4, 6, 8 of the next line | Sprites 0-7 whose DMA is on fetch their pointer from the video matrix as it then stands, and the row the next line shows. A `$D018` store as a line ends, as River Raid's panel makes, comes after sprites 0-2 fetch and, unless BA holds it past them, before 3-7 do |

It answers the cycles the VIC took the bus for: 40 on a bad line; for sprites
whose DMA is on, two each and the three as BA falls before them, shared where
sprites are fetched back to back, each run taken from where BA falls for it.
Sprites 0-2 are fetched at the end of a line and 3-7 at the start of the next,
so all eight, in one run, take 19. `step_hardware` charges them to the CPU by
running the other chips on through them. A frame has bad lines only if DEN was
set on raster `$30`.

The bad lines direct the character display as on the chip: a bad line fetches
the next 40 cells of the video matrix and colour RAM, which the lines after it
draw, in the pixel row RC counts, until the next bad line; a line in idle state
draws the byte at `$3FFF` (`$39FF` with ECM) in black. So a mid-frame YSCROLL
change - a status panel's, or FLD - moves the rows below it as it moves the bad
lines. A sprite's DMA starts only on the line its Y names and runs for its 21
rows, each fetched for two lines when Y-expanded, the sprite shown on the lines
after: a multiplexer that moves a sprite to a line already passed has it wait,
unfetched, for the next frame.

The raster interrupt is raised when the compare comes to match the line - as
RASTER moves on, or when `$D011` or `$D012` is written with the current line -
at most once a line. A CPU access to a VIC register comes in its instruction's
last cycle, which the chip has yet to run when the instruction executes: a write
waits in `vic.pending` until `tick_vic` reaches that cycle - after the chip's own
work in it, and later by any cycles the VIC takes the bus for meanwhile - and
`$D011` and `$D012` read the raster as it then stands. So a write in a line's
first half shows on that line, and one in its second half - where a raster
interrupt reached through the KERNAL makes its first - from the next.

All five graphics modes and all eight sprites are covered: expansion, priority,
collisions, and an X near `$1F8` showing at the left edge, as the PAL X counter
wraps. Sprite-background collision uses a per-scanline foreground mask. Every
fetch goes through the VIC's own view of memory: the character ROM at
`$1000-$1FFF` of banks 0 and 2, and an Ultimax cartridge's ROMH at
`$3000-$3FFF`. The borders, 38-column and 24-row too, cover the sprites; an
invalid mode draws black while its sprites still show and collide.

The registers live in `machine_state::vic.regs`, mirrored through
`$D000-$D3FF`, with the raster counter, `$D019` latch and `$D01A` mask beside
them, so `read_vic`/`write_vic` model read-to-clear and write-1-to-acknowledge.

Tests pin two conventions: YSCROLL 3 is the neutral position, starting character
row 0 on raster 51, and a sprite at Y is drawn from raster Y + 1.

Not emulated:

- A line is drawn in one go, from the registers as they stand halfway along it,
  so a change partway along a line - a split colour, a mid-line mode change -
  shows on the whole of this line or the next, whichever it is nearer.
- Stolen cycles are counted where the VIC takes the bus, not placed where the
  CPU would stop: it loses as many as it would, a bad line's all at once from
  cycle 11 and the sprites' from where BA falls for each run of fetches, and of
  the instruction under way only a write still to come waits through them.
- The bad line condition is tested once a line, at cycle 11, and RC moves on at
  cycle 57, so a YSCROLL write that makes or cancels a bad line later in the
  line - FLI's, line crunch's - takes effect on the next.
- The border is drawn where the window is, not where the chip's flip-flops leave
  it, so a program cannot open it.
- A `$D019` collision bit latches whenever a collision register gains a sprite
  during a line, not only on the first collision after `$D01E` or `$D01F` is
  read. Only a program that acknowledges `$D019` without reading the collision
  register can tell.
- DEN blanks every line on which it is clear, not once at raster `$30`: a game
  that clears it to blank the screen while loading blanks at once, and a
  mid-frame DEN effect is not exact. Bad lines do follow the raster-`$30` latch.

## SID

`src/sid.cpp` is a cycle-driven 6581/8580 model. Its waveform generators, with
their combined-waveform tables, and its ADSR envelopes follow reSIDfp. Their
output goes through a two-integrator state-variable filter with each chip's own
cutoff curve - the 6581's steep, offset S-curve, the 8580's straight line - and
resonance; the chip's output stage, where the 6581's DC offset makes a `$D418`
volume write sound as a sample; and the C64's own audio filter, a 16 kHz
low-pass and a 16 Hz high-pass. A band-limited, two-stage resampler brings the
chip's 985 kHz output down to the host's rate: 44100 Hz unless
`set_audio_sample_rate` asks for another, from 8000 to 96000 Hz. Peaks past
three quarters of full scale are soft-clipped, not wrapped. The chip is a 6581
unless the host or a tune's header asks for an 8580.

While audio is enabled, register writes are stamped with `clock_ticks`, and
`generate_audio()` replays them at cycle accuracy over the span since its last
call, so a host can run a whole frame and *then* ask for its audio without
losing sub-frame register changes. With audio disabled, writes apply at once and
no samples are made.

### The `.sid` player

`load_sid()` parses the PSID/RSID header, copies the tune image into RAM and
hand-assembles a driver that calls the tune's `init`, then its `play` from an
interrupt - a CIA timer or a raster IRQ, as the header's speed word asks. The
driver and its IRQ and NMI handlers live in `$0334-$03FF`, leaving the text
screen at `$0400` free. An NTSC tune clocks the SID at NTSC's 1022727 Hz, and
one timed by the vertical blank plays every 263 × 65 cycles, NTSC's frame, so it
keeps its pitch and tempo on the PAL machine; `reset()` returns the SID to PAL.

That screen is the player's front end. `sid_player_state` (`machine_state.h`)
keeps the tune image, its metadata and the selected sub-tune, and `exec()`
repaints the 40×25 display each call: name, author, release, chip, timing,
elapsed time, the sub-tune row, per-voice level meters from
`sid_chip::envelope_level()`, and the master volume. It writes screen codes and
colour nybbles straight into the memory the VIC reads, and re-asserts
`$D011`/`$D016`/`$D018`/`$D020`/`$D021` and the CIA2 bank bits so a tune that
programs the VIC cannot blank the display. If the tune image occupies
`$0400-$07FF`, the screen moves to another free 1 KB page of VIC bank 0.

Input comes from the emulated keyboard matrix, edge-detected against the
previous frame: `1`-`9` restart the tune on another sub-tune and `X` resets the
machine. Nothing here is host specific: a host only feeds keys and shows the
frame buffer, as for any other program.

### Monitor hooks

`capture_sid()` answers a `sid_snapshot` without side effects: the last value
the CPU wrote to each register, since the chip's registers are write-only; each
voice's live envelope level, which advances only while audio is generated; and
per-register write counts over the machine's lifetime, so a host diffs two
snapshots to see what a tune drove in between. `set_sid_voice_muted()` drops a
voice in `sid_filter::route_voices`, after it has been clocked through
`output()`, so the waveform generator's state is unchanged and unmuting picks it
up mid-note. A mute is a listening aid, not chip state: it survives `reset()`
and a change of tune. `read_sid_tune()` reads a header through the same
`read_sid_image()` as `load_sid()`, so both accept exactly the same files and
refuse the rest for the same reason.

## CIA

One `cia_chip` struct used twice: CIA1 drives IRQ and CIA2 NMI, the caller
deciding which line an underflow pulls. It covers timer latch and reload,
one-shot, the force-load strobe, Timer B counting Timer A underflows, and ICR
latch/mask/read-to-clear.

A timer clocked by φ2 underflows when its counter reaches zero; Timer B counting
Timer A underflows only when its counter passes zero, one count later. A test
pins that cascade period.

CIA1 also carries the keyboard matrix (8 rows × 8 columns, active low, scanned
in both directions) and the two joystick ports. `keyboard.h` names the matrix's
keys, a row at a time: `key_positions` answers one position, or two - the left
shift's first - for a host key the C64 types with shift held (cursor up and
left, F2-F8 and INST); `key_for_character` finds the key that types a character.
CIA2 port A selects the VIC bank through its data direction register, so
undriven lines float high. RESTORE is not in the matrix:
`machine::press_restore()` pulses the NMI line CIA2's interrupt output shares,
so it makes no edge while CIA2 holds the line low.

The time-of-day clocks count tenths, seconds, minutes and hours in BCD, with an
AM/PM flag, from the 50 Hz mains: CRA bit 7 set divides it by five, clear by
six, as a CIA expecting 60 Hz does. Reading the hours freezes the read-out until
the tenths are read; writing the hours stops the clock until the tenths are
written; with CRB bit 7 set, writes set the alarm instead, which raises ICR
bit 2 when the time reaches it. A clock is stopped from reset until its tenths
are first written. Timer A counts φ2 only while CRA bit 5 is clear; counting the
CNT pin, it holds.

Not emulated: writing CIA1's interrupt mask also recomputes the IR flag (ICR
bit 7), which a 6526 clears only when the ICR is read; CIA2's mask write leaves
the flag alone. Nothing drives CNT, so a timer counting it never moves.

## Cartridge

`cartridge` parses a `.crt` image into `chip_bank`s and exposes the banked
ROML/ROMH. Bank switching is per hardware type, driven from the `$DE00-$DFFF`
I/O window, after which `machine_state` re-derives the page tables. The `/EXROM`
and `/GAME` lines it reports select 8K, 16K or Ultimax.

The types with a handler are Ocean type 1, Fun Play, Super Games, C64 Game
System, Dinamic, Magic Desk, Final Cartridge III, Action Replay, Atomic Power,
Simons' BASIC, Comal 80, Warpspeed, Ross, Westermann, Zaxxon, RGCD and
EasyFlash, with EasyFlash's 256 bytes of RAM at `$DF00`. Any other type -
Epyx FastLoad and Final Cartridge I among them, which `cart_type` names - runs
as a plain cartridge in the mode its header sets. Every CHIP packet is ROM,
whatever its type field says. A chip smaller than its window repeats through
it, which is how a 4 KB Ultimax ROM at `$F000` supplies the reset vector, and in
Ultimax mode the VIC sees ROMH at `$3000-$3FFF` of every bank.

## Disk (device 8)

There is no IEC bus and no 1541: a host-side model serves the KERNAL's own LOAD
routine.

- `machine::insert_disk()` copies a `.d64`/`.d71`/`.d81` image into
  `machine_state::disk`, where it survives reset.
- `cpu_exec` compares the PC with **`$F4A5`** before each fetch: the default
  target of the LOAD vector at `$0330`, reached by `JMP ($0330)` from `$F49E`,
  so `$C3`/`$C4` are already set and the top of the stack is the *caller's*
  return address - a simulated `RTS` is correct.
- `machine_state::kernal_load()` honours the documented ABI: secondary address 0
  is a relocating load; success returns carry clear with the end address in
  `X`/`Y` and `$AE`/`$AF`; failure returns carry set with `A` = 4.
- It **declines** anything not ours - a verify, a device other than 8, an empty
  filename - so the ROM's own error handling still runs.
- `LOAD"$",8` synthesises a listable BASIC directory at `$0801`, and `LOAD"*"`
  takes the disk's first PRG.

Trapping at the vector's *target* rather than at `$FFD5` is the point: a program
that installs its own fastloader over `$0330` is deliberately not intercepted
and gets no disk, since pretending to serve it would misstate what is emulated.

`src/disk.cpp` identifies the format by file size alone and rejects anything not
exactly sized; every offset then comes from a validated geometry, so a malformed
image cannot read outside the caller's buffer. The directory is read from its
first sector - track 18 sector 1, or a 1581's track 40 sector 3 - whatever the
header's link says, as a drive reads it; a chain that loops, names a sector its
track does not have or leaves the disk ends there, keeping the entries before
it. One walk of the directory serves `read_disk_directory` and `read_disk_file`.

A directory keeps each name's PETSCII bytes, and names match them byte for byte,
so a name holding graphics characters still loads; `to_petscii` makes a name of
typed text, folding lower case to the upper case a C64 types.
`name_match::pattern` takes a name as `LOAD` does, `*` and `?` as wildcards and
an empty name as the first program; `name_match::exact` reads one entry by its
stored name, its `*` and `?` taken as themselves. `.t64` tape archives read the
same way: the directory lists every entry in use - the first, when it says it
uses none, as many archives do - and a file is read from the entries whose data
the archive holds, cut to that data.

### Starting a program as a user would

`autostart_disk` and `autostart_prg` cold-start the machine and drive it as a
user at the keyboard would; `autostart` starts any file so - a disk's or a
tape's entry, a program file, a cartridge or a SID tune, told apart by
`identify`.

- A disk is inserted and, once the screen editor waits for input at `$E5CD`,
  `LOAD"name",8,1` is typed a line at a time into the keyboard buffer, then
  `RUN`, or `SYS` to the load address of a file that loads above BASIC's start.
- A `.prg`, or a `.p00`'s program, is put in memory as that `LOAD` would put
  it, once BASIC is ready, then run the same way.
- A character that cannot be typed between quotes is sent as `?`, but the typed
  `LOAD` still reads the entry it was typed for: `autostart_disk` keeps the
  directory's stored name in `machine_state::autostart_entry`, and `kernal_load`
  reads that entry by its exact name (`name_match::exact`) when the `LOAD` names
  it as typed. Otherwise a `?` for an untypeable character, or a `*` or `?` in
  the stored name itself, would be a pattern a file listed earlier might match.
  A name no entry has is taken as a pattern, as `LOAD` takes one, and no name
  at all is the first program.
- Typing the editor has not taken within five seconds is dropped, so a program
  that has taken over the machine never receives it; a cold start that has not
  reached the editor in ten seconds is given up the same way. `autostarting()`
  is true until the last line is typed or dropped, so a host can run those
  frames as fast as it likes.

Not emulated: SAVE, and a disk file read through `OPEN` and `GET#`; G64 images
and a tape drive; the time a load takes, since the trap charges no cycles, which
a loader with a timing watchdog could notice; and a drive's refusal of unclosed
("splat") files, which load like any other.

## Media and their listing

`identify()` tells files apart as the C64 would: a P00 by `C64File`, a T64 by
`C64` and a description that says `tape`, a cartridge by `C64 CARTRIDGE`, a disk
by its size, a tune by `PSID` or `RSID`, and anything else of at most 65,538
bytes - a C64's memory and a load address - as a PRG, which has no signature.
`autostart` and `list_media` both start from it, so a file runs as its listing
shows.

`list_media()` (`src/listing.cpp`) lays a file out as the C64 lists a
directory: a disk's or a tape's entries as `read_disk_directory` and
`read_tape_directory` read them, a cartridge as one row by its name, a P00 or a
PRG as one program. Each row is the size in blocks, the name's whole field in
quotes and the type, as plain text and as screen codes, with the stored name
`autostart` takes and whether it runs; at most 512 rows, however long a damaged
directory runs. The title is the name the image gives itself - a disk's or a
tape's header, a cartridge's ASCII name in its own case, a P00's - without its
padding and graphics characters. `draw_listing()` draws the screen codes from
the character ROM's upper-case and graphics set into pixels in the frame's
format, graphics characters as the C64 draws them.

## Introspection, debugging and assembly

`capture_debug()` answers a `debug_snapshot` of the CPU, banking, interrupt
vectors, VIC-II (including all eight sprites), CIA and SID state and a
disassembly window around the PC. It is strictly side-effect free: latching
registers are read from the emulated chip state, never through the bus, so a
debug overlay can never acknowledge an interrupt out from under a program.
`peek()` reads memory through the current banking or from a named space
(`cpu`, `ram`, `color`, `vic`, `cia1`, `cia2`, `sid`), the same way; `poke()`,
`load_ram()` and `set_registers()` mutate state for testing.

Execution debugging (`step_instruction`, `step_over`, `step_out`, `exec_debug`,
`exec_frame_debug`, `run_to_raster`), breakpoints, read/write/change
watchpoints, `BRK`/`JAM` traps, the instruction trace ring buffer and the
per-PC/span cycle profiler all run through a separate debug instantiation of
`cpu_exec`, so normal emulation keeps zero overhead when none are active.
`save_snapshot()` and `restore_snapshot()` copy the full hardware state
independently of active debugger traps.

`include/lib64/assembler.h` (`src/assembler.cpp`), a two-pass 6502 assembler
over the shared opcode table, and `include/lib64/basic.h` (`src/basic.cpp`),
a Commodore BASIC V2 tokenizer, are part of the platform-independent public
API so hosts can assemble `.asm` projects (returning segments, symbols and a
source-line map) and tokenize `.bas` programs without doing file I/O inside
`src/`.

## Host library

`host/` builds `lib64::host`, which Diffractor and ImageWalker share, from the
public headers and libdesktop's `platform` library - not its `ui`, so each host
keeps its own drawing, menus and keys. CMake makes it only where
`libdesktop::platform` exists, so the library never depends on it. Its headers
are `host/include/lib64/host/`, in `namespace lib64::host`.

`session` runs a disk's or a tape's entry, a program or a cartridge live:

- Its thread - `platform::start_thread`'s, unless the host makes its own, as
  Diffractor's tests do to run it under their scheduler - reads the file and
  starts it as a user would (`autostart`, with the entry named), runs the boot
  and the load unpaced and silent, showing one frame in eight, then emulates a
  PAL frame at a time.
- While a sound device plays, writing a frame's samples waits for room in its
  short ring, so the device's clock keeps the C64's time; without one, or once
  it is lost, the wall clock does.
- Each finished picture is published whole, into one of two buffers written in
  turn - one the UI still holds is replaced, not reused - and an optional
  callback says when, so a host can present it at once.
- Joystick, key and RESTORE input from the UI thread is latched and applied at
  the start of the next frame, so a tap shorter than a frame is still seen.
- `keyboard` maps the host's keys: the arrows and Space are the joystick, Space
  the space bar too; the C64's other keys are pressed where `key_positions` has
  them, with its shift for one it types shifted; Page Up is RESTORE, and Pause
  and F9 RUN/STOP, since Escape is left to the host to leave the machine. As
  key-ups are not delivered, a key is released once the host's keyboard reports
  it up.

`sid_tune_render` renders one tune of a `.sid` as a player reads it: mono
samples at `sid_sample_rate`, kept as they are rendered so going back is a copy,
with each PAL frame's register values, envelope levels and write counts beside
them for a monitor, and voice mutes and solos applied as the samples are made.
`find_sid_tune_length` runs a tune apart, silently and far faster than it plays,
until its last note dies away or it starts again where it first began to repeat,
and remembers the answer for the file as it is; `sid_heard_seconds` turns that
into how long a player presents the tune, and `set_length` ends the render
there.

## Host application

`app/app.cpp` is a `ui::shell` application linked to libdesktop's `core`,
`platform`, `render` and `ui` libraries. The shell makes the window, its menu
bar and the element tree, and offers keys to the menus' accelerators before the
app; the app makes the content - the C64's picture, its optional raster/sprite
overlay, the splitter, and either the retro Simple debug panel or the native
Advanced debugger workbench - and handles drops and splitter input. What runs
apart from the window - the menus' commands, the frames handed to the UI thread
- keeps the window's and the content's ids and finds them as it uses them, so
it never reaches either once it has gone.

The emulator runs on its own thread, a `platform::start_thread` loop that
emulates one PAL frame at a time, publishes a triple-buffered snapshot and hands
it to the UI thread as a task. There the snapshot is presented as a view of its
pixels (`core::packed_view`), which the `ui::surface_element` showing the
picture copies into a surface it keeps, scaled by whole multiples with point
sampling: in Play and Simple modes the texture is updated in place and only the
picture presented again, nothing painted. In Simple mode the retro debug panel,
drawn with the C64's own character ROM, is a picture of its own; in Advanced
mode a native `libdesktop` workbench (`ui::tab_view`, syntax-highlighted
`ui::doc_view`, 64 KiB `ui::hex_view`, telemetry and sprite/VIC cards) sits
beside the picture, and a translucent `ui::canvas_element` overlay draws raster
lines and sprite bounding boxes directly over `screen().picture_bounds()`. The
host mutex only serialises machine control operations against the thread;
presenting never takes it and never touches the machine.

A `ui::step_pacer` says when the thread's next frame is due:

- While a device plays, it paces by the app's `platform::audio_stream`: a frame
  whenever the stream has room for another PCM block, so the sound card's clock
  keeps the C64's time. The stream's bounded block queue is deliberately checked
  again before `generate_audio()`, so a full ring cannot advance the SID clock
  and discard that frame.
- Without a device, or once a stream refuses a block after the capacity check,
  it keeps the wall clock's time at PAL's frame rate - the clock over a frame's
  cycles, about 50.12 frames a second - dropping rather than catching up a stall
  of more than five frames, and the title bar says "(no audio)". A refused block
  ends audio for the rest of the session.
- Paused, the thread stands still, and the time it stood is not caught up after.

On a thread of its own rather than in the shell's loop, the emulator runs on
through a menu, a dialog or a window being dragged, so the app keeps its own
loop, which only waits for events and for the frames the thread hands over. The
offscreen `-test` path runs its frames back to back, and pins both refusal paths
with a small fake `platform::audio_stream`, opening no audio device.

Key presses and releases reach the machine through `ui::app::key_down`,
`ui::app::key_up` and `machine::queue_key`, at the `key_positions` of the C64
key the host key stands for, and each `exec()` applies at most one queued change
per key, so every press and release lasts a whole frame: a frame is emulated in
a burst of about a millisecond, and writing the matrix directly would lose any
tap between two bursts - every key the On-Screen Keyboard or a macro tool types.
Joystick presses are latched the same way until the next frame reads them.
Losing the keyboard, to another window or an open menu, releases matrix and
joystick alike. While paused nothing runs a frame, so keys go straight to the
matrix. RESTORE is a separate NMI pulse.

An agent's session (`-mcp`, [docs/mcp.md](mcp.md) and libdesktop's
[docs/mcp.md](https://github.com/ZacWalk/libdesktop/blob/main/docs/mcp.md))
is served from the same loop, as `platform::pump_events` hands its calls over.
Its window, out of sight, opens no audio device and reads and writes no
settings, as `-test`'s does. Twelve domain tools (`c64_open`, `c64_list`,
`c64_type`, `c64_wait`, `c64_joystick`, `c64_sid`, `c64_step`,
`c64_run_script`, `c64_debug`, `c64_memory`, `c64_trap` and `c64_snapshot`)
drive loading, assembly/reload, deterministic stepping, profiling, symbolic
traps, snapshots and inspection through the same public library API.

## Rules that keep this working

1. `src/` stays platform independent: no `windows.h`, no file access, no
   libdesktop types and no `wchar_t` in the API. A host reaches it only
   through `include/lib64/`.
2. `ram_read`/`ram_write` are the only path to memory; anything that bypasses
   them bypasses banking and I/O.
3. Chips advance only from `step_hardware`, and only by cycles actually spent.
   Never advance a chip out of band.
4. One source of truth per fact: `clock_ticks` for time, `opcodes[].length` for
   instruction length, the page tables for banking.
