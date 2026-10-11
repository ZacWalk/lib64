# lib64 design

lib64 is a PAL Commodore 64 for a host to embed: `lib64::lib64`, a C17 library that runs the machine a frame at a time
on bytes the host lends it; three libraries beside it; and app8bit, an emulator and debugger on libdesktop's views.
[machine.h](../include/lib64/machine.h) is the contract. The libraries keep dd's rules for
[memory](../../dd/docs/memory.md#the-rules), [threads](../../dd/docs/threads.md#the-rules) and
[C](../../dd/docs/c.md#the-language); app8bit keeps
[the applications' design](../../dd/docs/apps.md#the-design-in-brief).

## The parts

| Part | Where | What it does |
| --- | --- | --- |
| `lib64::lib64` | `include/lib64/`, `src/` | The machine (`machine.h`, `debug.h`): the 6510, the VIC-II, two CIAs, the SID, the cartridge port, the LOAD trap and the debugger. Beside it, functions of bytes alone: media and their listings (`media.h`, `listing.h`), a two-pass 6502 assembler (`assembler.h`), the BASIC V2 tokenizer (`basic.h`), tunes and their lengths (`sid.h`, `sid_analysis.h`), the keyboard (`keyboard.h`), the picture and its colours (`video.h`) |
| `lib64::roms` | `include/lib64/roms.h`, `src/roms.c`, `src/rom-*.c` | `c64_roms_builtin`: the Commodore 64's KERNAL, BASIC V2 and character ROMs, as static bytes, which a host links when it brings no ROMs of its own. The images belong to their copyright holders and are not covered by lib64's licence |
| `lib64::sid` | `include/lib64/sid_render.h`, `src/sid_render.c` | A tune as a seekable stream of mono samples, with each frame's chip state and the length a player hears; on the public API alone |
| `lib64::host` | `host/` | A session (`session.h`): a machine on a thread of its own, paced by a sound device or the clock, publishing whole pictures; on libdesktop's platform |
| app8bit | `app/` | The emulator and debugger ([app.md](app.md)) and its agent tools ([mcp.md](mcp.md)). It runs its machine itself, not through lib64::host, and boots [the open ROMs](open-roms.md) from files |
| The example | `examples/embed/main.c` | An embedding in one file, with its own ROMs and allocator, run as the `lib64-example` test |
| The tests | `tests/` | The suites, and what each covers: [building.md](building.md#tests) |

Diffractor links all four libraries; ImageWalker 3.0 links lib64, sid and host, and host's public link brings roms
([workspace.md](../../dd/docs/workspace.md#what-depends-on-what)). What they rely on:

- **The headers compile alone, as C and as C++** ([c.md](../../dd/docs/c.md#public-headers)); the `lib64-headers` test
  checks it.
- **lib64, roms and sid make no system call, do no file I/O and start no thread.** A host reads a file and lends its
  bytes; lib64::sid reads a tune through a `dd_file_reader` its caller opens.
- **A failed call changes nothing**, and answers a `dd_status` ([dd-h.md](../../dd/docs/dd-h.md#the-statuses)).
- **Damaged media are safe**: every read stays inside the bytes it is given, and every header is untrusted.
- **A snapshot is the state's own bytes**, versioned; it is no interchange format.

## Data

### The machine

A machine is one block ([memory.md](../../dd/docs/memory.md#instances-one-block)). `c64_machine_size` answers the block
a config needs, or 0 for ROMs of the wrong size or a trace ring past `C64_TRACE_MAX_CAPACITY`. `c64_machine_init` lays
a machine out in the caller's block, aligned to `C64_MACHINE_ALIGN`; `c64_machine_create` and `c64_machine_destroy` are
one allocation and one free. A new machine has just been switched on: its KERNAL is about to boot, nothing is mounted,
and it makes no sound and draws no picture.

`layout_for` places the block's regions:

| Region | Holds | In a snapshot |
| --- | --- | --- |
| `struct c64_machine`, before the state | a magic number, the KERNAL's LOAD and editor addresses, the config and its ROMs, the media views, the picture, the key queue (`C64_KEY_QUEUE_CAPACITY`) | no |
| `c64_machine_state` up to `dbg` | the CPU, RAM, colour RAM and the banking, the interrupt lines, both CIAs, the VIC-II, the SID and its timed writes, the cartridge, the media's prints, the tape deck, the program and text waiting to start, the tune player, the joysticks and the key matrix | yes |
| `dbg`, the state's last member | the debugger: breakpoints, watchpoints, traps, and the refs of the trace and the profile | no |
| the scratch | `C64_SCRATCH_BYTES` (128 KiB) | no |
| the trace ring | the config's `trace_capacity` entries | no |
| the profile | with `config.profiler`: cycles and hits for each of the 65,536 addresses | no |

The state holds no pointer: the regions after it are named by `dd_ref` offsets, the lent bytes are reached through the
header, and a cartridge's chips are offsets into its CRT, so a snapshot is a copy of the state's bytes
([memory.md](../../dd/docs/memory.md#references)). Keep new state pointer-free, and put what a snapshot must not carry
in the header or in `dbg`.

The scratch serves the LOAD trap and `c64_machine_autostart_disk`, each as an arena from its start. A reset leaves it
alone: `c64_machine_autostart_disk` builds the text it types there, then resets the machine.

### Lent bytes

The machine reads its ROMs and its media in place, and draws into its picture there
([memory.md](../../dd/docs/memory.md#references)); the caller keeps each alive, and the ROMs and media unchanged, until
the machine lets it go:

| Lent | Held until |
| --- | --- |
| the ROMs | the machine is destroyed |
| the picture | another picture, an empty one, or the machine is destroyed |
| a disk or a CRT | it is ejected or replaced; both stay through a reset, as in a real machine |
| a tune | a reset or another tune |
| a TAP | a reset or another tape |
| a program to start, or a tape's | it is placed in RAM, or a reset |

`c64_machine_load_prg` copies the program at once. Each line is drawn into the picture as the raster passes it; with no
picture nothing is drawn, and a sprite neither fetches nor collides, so a machine that only plays a tune or runs text
runs faster. lib64::sid lends none.

`c64_media_hold` records each held medium's print: its length and a 64-bit FNV-1a hash. A restore needs the same media,
and answers `DD_CHANGED` otherwise, because a cartridge's chips are offsets into its CRT and the player restarts a
sub-tune from the tune's bytes.

### Results

- **Packed blocks** ([memory.md](../../dd/docs/memory.md#packed-blocks)): a disk's or a tape's directory,
  `c64_list_media`'s listing and `c64_assemble`'s output.
- **Size, then fill** ([memory.md](../../dd/docs/memory.md#making-sizes-knowable)): a snapshot, a frame's sound, a file
  from a disk or a tape, a tokenized program, a PRG, the profile's counts, and the lists of breakpoints, watchpoints and
  trace entries. `DD_TOO_SMALL` writes nothing.
- **Scratch arenas** ([memory.md](../../dd/docs/memory.md#arenas-scratch)): `c64_list_media`, `c64_assemble`,
  `c64_tokenize_basic_size`, `c64_tokenize_basic` and `c64_sid_scan_length` work in the caller's. A length scan needs
  about 10 MB at its longest, so a growable arena suits it.
- **Hostile source** (`c64_assemble`): an expression nested past 64 levels, more than 16384 INCLUDE statements, more than
  4 MiB of included files or 65536 source lines after expansion is a diagnostic on its line, and the expansion stops
  there; nothing overflows the stack or grows without bound.

### Input

- `c64_machine_set_key` acts at once: a press and a release between two runs are never seen.
- `c64_machine_queue_key` keeps them. Each run first applies the changes queued for it, at most one for each key, so
  every press and release lasts a whole run, and with a frame a run no tap is lost. Past `C64_KEY_QUEUE_CAPACITY`, more
  than any typist or paste queues between two frames, the queue is applied at once, for a host that has stopped running
  the machine.
- `c64_machine_flush_keys` applies the queue at once, as a paused host does; `c64_machine_clear_keys` lets every key
  go, as losing the keyboard to another window should. A restore drops the queue.
- `c64_machine_press_restore` is a pulse on the NMI line, queued as a key is, unless CIA2 holds the line low.

### The other instances

- **A render** (lib64::sid) is one block, aligned to 8. What it grows comes from its config's allocator: its machine,
  the tune's bytes (`DD_TOO_LARGE` past `C64_SID_FILE_MAX`), and sample and frame pages in a `dd_arena` that keep all
  it has rendered, so seeking back is a copy. `c64_sid_render_close` gives them back once every user has finished, and
  takes no lock. `c64_sid_render_load` keeps its first result and answers it again.
- **The length cache** (`c64_sid_length_cache`) is plain data the caller places: `C64_SID_LENGTH_CACHE` lengths keyed by
  the tune's FNV-1a hash, its size and the song, the newest replacing the oldest.
- **A session** (lib64::host) is one block: the machine, the picture being drawn and the one published, and the input
  waiting for the next frame. The file's bytes, read from its path or copied from the config's `file`, under
  `C64_SESSION_FILE_LIMIT`, and the sound device's output come from
  the config's allocator on the session's thread, so it must be safe on any thread. The config's strings are copied;
  its ROMs are held for the session's life.
- **app8bit** keeps the bytes its machine holds in `held`, a slot for each role (`role_of`): a disk, a cartridge, a
  tune, and the program slot for a tape, a program or anything else. A slot's old bytes are freed once the machine takes
  the new; a file the machine refuses has its own bytes freed, and the machine runs on.

## Threads

| Part | What runs where |
| --- | --- |
| lib64::lib64 | the caller's thread, one at a time for each machine. Machines share nothing that changes; ROMs and media lent to several are only read |
| lib64::sid | the callers' threads: a player, a monitor and a length scan share a render through locks the caller provides |
| lib64::host | the host's thread makes, starts and ends a session; the session's thread, "emulator", alone touches its machine; input, the state, the pictures and stopping are for any thread |
| app8bit | the window's thread, and "lib64-emulator", a dedicated thread that runs the machine in real time |

### lib64::sid's locks

`c64_sid_lock` is a reader-writer lock the caller provides, with both functions or neither; `c64_sid_render_size`
refuses one alone. A render holds `rendering` exclusive while it reads and emulates the tune. It holds `data` exclusive
while it publishes samples, frames and the mix, and shared while they are read, never while emulating, so a reader of
what is rendered never waits for the emulator. `rendering` comes before `data`. The length cache's lock is shared to
find a length and exclusive to keep one; a scan holds none, a cancelled scan is not kept, and a null cache keeps
nothing.

### A session

- **The session's thread** (`run_machine`) reads the file and starts it as a user would, the boot and the load unpaced
  and silent with one picture in eight shown, then runs a PAL frame at a time, paced by the sound device, or silent by
  the clock where the device cannot be opened or is lost.
- **Input** waits for the next frame, and `apply_input` takes it at the frame's start. The joystick's lines are an
  atomic and its taps are taken by exchange, so a press shorter than a frame is still seen; key changes wait under
  `input_lock`, up to `C64_SESSION_KEY_QUEUE`, and are copied out and queued on the machine; RESTORE is taken by
  exchange; the volume is an atomic.
- **Pictures**: `publish` copies the drawn picture to the published one and numbers it under `frame_lock`, counts it in
  an atomic, then calls the config's `picture_ready` holding no lock, so a window shows each picture as it comes. A
  picture left for the window's own timer, which keeps no step with the 50 Hz machine, is at times replaced before it is
  shown, and the scroll stutters. The callback must be quick, and may only ask its own thread to draw.
  `c64_session_read_picture` copies under `frame_lock`.
- **Sound**: `audio_lock` guards only the output's handle, so a stop from any thread can wake the session's thread from
  a wait on the device. No session lock is taken inside another.
- **Stopping**: `c64_session_stop` sets the stopping flag, signals the thread's wake event and wakes the output
  (`pf_audio_output_wake`) under `audio_lock`; it is safe to repeat, from any thread. `c64_session_end` joins the
  thread.
- The thread is made by the config's `c64_session_threads`, whose start and join run on the host's thread, or by sys.
- The host's keys (`c64_host_keys`) are kept on the host's thread. Escape stays the host's, to leave the machine, so
  RUN/STOP is on Pause and F9.

### app8bit's threads

`app/app.h` says who owns each part of `app8_state`. The window's thread reaches the machine too - to open media, for
the debugger and for the agent's tools - and holds `machine_lock` to do so.

| Guard | What it guards |
| --- | --- |
| `machine_lock` | the ROMs, the machine, its picture and a frame's sound, `held`, `last_stop`, and the pacer, whose sink is the sound stream the emulator writes to |
| `frame_lock` | which of the three frames is being written, ready and read, whether one is fresh, and the screen generation and pending frame notification |
| an atomic each | the stop and pause flags, a trap's pause and a resume past a breakpoint; the mode, where the arrow keys go, and the overlays; the joystick, its taps and the agent's two joysticks; whether sound plays and why it stopped; a tune's playing and its end, and the media's generation; the frame count |
| the window's thread alone | opening and closing the sound stream, the held keys, the title's media, the symbols, the snapshots, the agent's waits, the settings |

- **Frames**: the emulator fills the frame at `frame_write` while the window shows the one at `frame_read`, and neither
  waits for the other. Every frame, the emulator's and the window's own, is captured by `app8_capture_frame_locked`,
  which copies the picture under `machine_lock` and swaps the write and ready frames under `frame_lock` taken inside
  it, so `frame_write` changes only while both are held; `app8_take_frame` swaps ready and read under `frame_lock`
  alone. Where both locks are held, `machine_lock` comes first; nothing is taken inside `frame_lock`.
- **Posts** ([threads.md](../../dd/docs/threads.md#posting)): `post_frame` reserves a notification under `frame_lock`
  and posts with the recorded screen generation after releasing the lock. The post carries no payload; `screen_posted`
  ignores it if the screen has since been shown again. `frame_arrived` clears the pending notification and takes the
  newest frame and its flags. `screen_refresh` also does this four times a second, so a refused, stale or undelivered
  post cannot strand a frame or a breakpoint pause.
- **Currency** ([threads.md](../../dd/docs/threads.md#currency)): File > Open's dialog answers with `APP8_POST_OPEN`,
  carrying the screen view's generation, and `screen_posted` drops an answer whose generation differs, or a cancelled
  or empty one. Opening, resetting and ejecting advance the media generation under `machine_lock`, so a new tune
  cannot end before its generation is set. `frame_arrived` clears the title's media only for the current generation.
- **The agent's waits** (`app/tools.c`) answer through `ui_agent_call_answer_when`
  ([apps.md](../../dd/docs/apps.md#agent-mode)). Typed text waits until no autostart is pending; a screen until what it
  asks for holds - enough frames run, the autostart done, a text shown, a text gone; each tests the machine under
  `machine_lock`. A held joystick waits for its deadline, and the answer lets it go.

## Timing and accuracy

The machine is a PAL C64: `C64_PAL_CLOCK_HZ` (985,248 Hz), 312 lines of 63 cycles, `C64_PAL_CYCLES_PER_FRAME` (19,656)
cycles a frame, about 50.12 frames a second. `C64_NTSC_CLOCK_HZ` clocks only an NTSC tune's SID.

- **The CPU runs whole instructions**; `c64_state_step_hardware` then steps CIA1, CIA2 and the VIC-II through the
  instruction's cycles. The cycles the VIC-II takes the bus for pass for every chip but the CPU, which waits through
  them.
- **The VIC-II acts in a cycle's first half**, before the CPU's access in the second. A write to the VIC-II waits in a
  queue of `C64_VIC_PENDING_WRITES` and lands at the cycle of the instruction's operand access (`bus_delay`); a read of
  RASTER or $D011 answers as of its cycle. A read that crosses a page takes the extra cycle before it reads, so an indexed read
  of RASTER that crosses a page answers a cycle later than one that does not.

A line's events, from `src/machine_clock.c`:

| Cycle | Event |
| --- | --- |
| 11 | BA falls for the character fetches; VC is loaded and RC cleared; a bad line steals 40 cycles |
| 15 | each sprite's MCBASE takes its next row |
| 35 | halfway through the character fetches, the line is drawn |
| 54 | sprite DMA turns on at its Y; BA falls for sprite 0 |
| 57 | RC moves on or the display idles; the sprites for the next line |

- **A bad line** is one of $30-$F7 whose low three bits equal YSCROLL, with DEN set on line $30.
- **Sprites** take 19 bus cycles from cycle 54, in overlapping runs of five: nine on this line and the rest on the next.
  A sprite's DMA starts only on the line its Y names, so one moved to a line already passed waits for the next frame.
- **A line is drawn at cycle 35** from the registers as they stand halfway across it, so raster splits work: a change
  before cycle 35 shows on the whole line, one after it from the next.
- **The border** leaves rows 51-250 open, or 55-246 with RSEL clear, and covers everything with DEN clear; CSEL clear
  gives 38 columns, 7 pixels narrower on the left and 9 on the right. There is no border flip-flop, so tricks that open
  the borders leave them closed.
- **The CIAs** never drive CNT. A timer runs the period of its latch; Timer B counting Timer A's underflows underflows
  on the underflow that takes it to zero. A write to $DC0D/$DD0D that enables a source already latched sets the ICR's
  bit 7 and interrupts at once, and one that disables the last latched source clears it.
- **Opcodes** (`c64_opcodes`): the stable undocumented ones run; ANE and LXA use $EE as their constant; SHA, SHX, SHY
  and TAS AND with the high byte plus one; the NOPs, immediate ones too, read their operands. A JAM halts with the PC on the opcode, answering
  neither IRQ nor NMI, until a reset or `c64_machine_set_registers`.
- **`raw_ram`**, which the suites set in the state, makes a bare 6502 on a flat 64K of RAM, with no banking, I/O or
  processor port, for CPU test vectors.

Running:

- `c64_machine_exec` applies the queued keys, steps the tune player, then runs at least the cycles asked, finishing the
  instruction it ends in. Asked for no cycles, it runs none, on the debug path too.
- `c64_machine_exec_frame` runs to where RASTER comes round to line 0. Runs of `C64_PAL_CYCLES_PER_FRAME` would each
  stop a few cycles later in the frame, until the seam between one frame and the next crept down the picture.
- A plain run takes the debug path, without stopping, while breakpoints, watchpoints, the BRK trap, the trace or the
  profiler are on (`needs_debug_exec`).

## Sound

- The machine makes signed 16-bit mono (`C64_AUDIO_CHANNELS`) at `C64_MIN_SAMPLE_RATE` to `C64_MAX_SAMPLE_RATE`,
  `C64_DEFAULT_SAMPLE_RATE` by default; its rate survives a reset.
- The chip has a two-integrator filter and linear DACs, without the 6581's kink; its output is decimated
  (`C64_SID_DECIMATION`) through a Kaiser-windowed sinc.
- **Sound off**, as a new machine is: a write to the SID applies at once, after any still queued, and no sound is made.
  Turning sound on or off applies the queue at once. **Sound on**: writes are timed, at the instruction's write cycle,
  in a queue of `C64_SID_WRITE_QUEUE`, which applies its oldest half at once when full, and
  `c64_machine_generate_audio` replays them, once a frame after the run.
- The chip is clocked only in `c64_machine_generate_audio`, and only while sound is on, so OSC3 ($D41B) and ENV3
  ($D41C) stand still while it is off. A silent lib64::host session turns sound off; app8bit keeps it on and discards
  the sound no one hears (`app8_discard_audio_locked`).
- `c64_machine_set_audio_enabled` brings the chip's clock up to the machine's, so the first `generate_audio` gives one
  frame. A longer span, after a reset say, is cut to `AUDIO_MAX_CYCLES` rather than narrowed badly. `DD_TOO_SMALL`
  writes nothing and takes nothing.
- `c64_machine_set_sid_model` sets the player's model too, for its sub-tunes; a new tune takes its header's.
- `c64_machine_set_sid_voice_muted` is a listening aid rather than chip state: it survives a reset and a change of tune,
  and a muted voice keeps running.

### The tune player

`c64_machine_load_sid` resets the machine and copies the tune to its load address. The player's NMI handler ($0334), IRQ
handler ($0340), full IRQ handler ($0360) and driver ($0390) lie below the text screen; the vectors at $FFFA, $FFFC and
$FFFE point at the NMI handler, the driver and the full IRQ handler, and those at $0314, $0316 and $0318 at the IRQ,
the IRQ and the NMI handlers. Songs count from 1: 0 is the header's start song, and a song past the count is the last. A
CIA tune gets timer $4025 on PAL and $4295 on NTSC; a PAL VBlank tune gets the raster interrupt, and an NTSC one a timer
of 263 lines of 65 cycles, because the emulated VIC-II is PAL. An NTSC tune's SID is clocked at NTSC. On each run
`c64_sid_player_step` reads the player's keys: 1-9 select a sub-tune, and X stops the tune. The header is untrusted.

## Media and the LOAD trap

`c64_identify` tells a P00, T64, CRT, SID, G64, Lynx archive or TAP by its signature, a part of a Zipcode set by reading
its sectors through, and a disk by its size (a D64 of 35, 40 or 42 tracks, a D71 or a D81); any other file of at most
65,538 bytes is taken for a PRG, which has no signature.

- **The trap**: there is no IEC bus and no 1541. When the PC reaches the KERNAL's LOAD with a disk held, the KERNAL
  mapped in and no `raw_ram`, `c64_state_kernal_load` serves the load from the disk image, taking no emulated time. A
  program that points the LOAD vector at a fastloader of its own is left alone, with no drive for it to talk to.
- It declines VERIFY, a device other than 8 and an empty name, which the KERNAL's own code then handles. The entry an
  autostart typed is matched exactly, once: a drive would take the typed name as a pattern another file may match
  first, or a leading `$` as the directory. Otherwise a name starting with `$` loads the directory, and any other name
  is a pattern, as LOAD takes one.
- It writes RAM directly - a load can never be diverted into the I/O area - and rebuilds the banking, since a load may
  cover $00/$01. It returns through the RTS the caller of LOAD waits on, as the KERNAL does: A 0, status $40, the end
  address in X/Y and $AE/$AF, carry clear. A file of fewer than 3 bytes is FILE NOT FOUND, with carry set.
- A secondary address of 0 loads where the caller's X/Y say: the stock KERNAL saves them at $C3/$C4 before it calls the
  vector, and Pascual's enters the vector with them still live. Any other loads where the file says.
- **The KERNAL's addresses**: `c64_machine_init` knows Pascual's open KERNAL at 84f96d05 by its hash, and traps its LOAD
  and its editor's wait at $F0F4 and $E752. Any other KERNAL gets the stock addresses, `C64_STOCK_KERNAL_LOAD` ($F4A5)
  and `C64_STOCK_EDITOR_WAIT` ($E5CD).

### Packed disks

A G64, a Zipcode set and a Lynx archive are not mounted: `c64_unpack_disk` writes the disk each stands for into the
caller's buffer, of `c64_unpacked_disk_size` bytes, and the caller lists and starts that. Given one unpacked,
`c64_list_media` and `c64_machine_autostart` answer `DD_UNSUPPORTED`.

| File | Its disk |
| --- | --- |
| G64 | a D64 of 42 tracks, from the sectors its GCR decodes to. A sector that does not decode is left empty, so a disk whose protection lies in how its tracks are written lists but may not run; `DD_MALFORMED` without the directory's first sector |
| Zipcode | a D64 of 35 tracks, from its four parts in any order. A part missing or given twice is `DD_TRUNCATED`; a file that is not a part, or one of a six-part set, `DD_UNSUPPORTED` |
| Lynx | a new D64 of the archive's files, or a D81 when a D64 does not hold them; `DD_TOO_LARGE` past that. A `D` entry, a line drawn in the directory, stays one |

### The tape deck

A TAP is the lengths of a tape's pulses (`src/tap.c`). An autostart types `LOAD` and presses PLAY; while the program runs
the motor, through $01, each pulse sets CIA1's FLAG at its cycle, and the KERNAL or the tape's own loader times them. The
deck has PLAY alone: nothing rewinds or records. It needs the stock KERNAL's tape routines, so another KERNAL is refused.

- `c64_machine_autostarting` stays true while the motor runs and the program reads the pulses, so a host can hurry
  through a load; a session does, silently, as often as the tape needs it.
- A loader that decrypts itself against the CIAs' exact timing, as Cyberload does, crashes: the timers here are not exact
  to the cycle ([Timing and accuracy](#timing-and-accuracy)).

### Starting a program


- When the editor waits for a key (`c64_state_editor_waiting`), a program waiting to start is placed: copied, the
  banking rebuilt, and BASIC's pointers at $2D, $2F and $31 set when it loads at $0801. `c64_start_command` types `SYS`
  to its address when it loads above $0801, `RUN` when it reaches past BASIC's start, and nothing otherwise. The text
  is typed a line at a time into the keyboard buffer.
- Typed text waits for the editor until a deadline: 10 seconds of emulated time from an autostart's cold start, long
  enough for the KERNAL's, then 5 seconds from each line the editor takes, or 15 from
  when a tape's motor last ran. Text not taken by then is dropped, and past
  the deadline `c64_machine_autostarting` answers false.
- `c64_machine_autostart_disk` starts a disk's entry as a user would: the exact name, else a pattern, else the first
  program for an empty name. It builds `LOAD"name",8,1` and the start command in the scratch, resets the machine with
  the disk mounted, and types them; a character it cannot type becomes `?`, but the trap still loads the exact entry.
  `DD_NOT_FOUND` changes nothing; `DD_MALFORMED` for an entry under 3 bytes; `DD_LIMIT` for text past
  `C64_TYPING_CAPACITY`.
- `c64_machine_autostart` starts any medium `c64_identify` knows: `DD_UNSUPPORTED` for one it does not, `DD_TRUNCATED`
  for an empty file. A tape's program starts as a program file does, held where it lies in the tape.
  `c64_machine_autostart_basic` is the same, but ejects any cartridge before a disk, a tape or a program, and only once
  the file is accepted. `c64_check_prg` answers `DD_TRUNCATED` without a load address and a byte, and `DD_MALFORMED`
  for a program past $FFFF.
- `c64_machine_insert_disk` mounts a disk without starting it; it stays through resets, for `LOAD"$",8`.

## Cartridges

- `c64_cart_load` reads a CRT: `DD_TRUNCATED` for an empty image or one too short for its header, `DD_UNSUPPORTED`
  without the `C64 CARTRIDGE` signature, `DD_MALFORMED` for a header length under the minimum, but for the $20 many
  images state, and `DD_TRUNCATED` for one past the image. A last packet whose lengths disagree with the file is read by
  the bytes there are. It reads CHIP packets until one does not fit or there are `C64_CART_MAX_CHIPS`, and answers
  `DD_TRUNCATED` when none is whole. It parses into a fresh cartridge, taken only when it is valid.
- A chip's bytes stay in the CRT, and the chip is an offset into them.
- The hardware types, the `C64_CART_` constants in `src/cartridge.h`, are the normal cartridge and 19 others, from
  Action Replay to EasyFlash and RGCD.
- `c64_machine_load_crt` cold-starts the machine with the cartridge in: a normal cartridge through the KERNAL, an
  Ultimax one from its own reset vector, with the VIC-II fetching the top 4K of ROMH.
- A reset selects bank 0 and clears EasyFlash's RAM (`c64_cart_reset`).

## Snapshots

A snapshot is a header of `SNAPSHOT_HEADER_BYTES` - "C64S", `SNAPSHOT_VERSION`, the trace's capacity, the profiler
flag and the state's length - then the state up to `dbg`. `c64_machine_snapshot_size` is the same for every machine.
`c64_machine_save` answers `DD_TOO_SMALL` for a short buffer, with nothing written. `c64_machine_restore` checks, in
order:

| Check | Fails with |
| --- | --- |
| an empty snapshot | `DD_TRUNCATED` |
| the magic | `DD_UNSUPPORTED` |
| shorter than the header | `DD_TRUNCATED` |
| the version | `DD_UNSUPPORTED` |
| a trace capacity, profiler flag or state length other than the machine's | `DD_MALFORMED` |
| shorter than the header says | `DD_TRUNCATED` |
| longer than the header says | `DD_MALFORMED` |
| `check_state`: the held media's prints | `DD_CHANGED` |
| `check_state`: each flag, each chip (`c64_cia_fits`, `c64_vic_fits`, `c64_sid_chip_fits`, `c64_cart_fits`), the program's, the typing's and the entry's lengths, the player's bounds | `DD_MALFORMED` |

Then it copies the state in and drops the key queue. A failed restore changes nothing, and the machine keeps its ROMs,
picture, debugger, trace, profile and media either way. A change to the state's layout bumps `SNAPSHOT_VERSION`; there
is no migration.

## The debugger

- **Breakpoints**: up to `C64_MAX_BREAKPOINTS` (`DD_LIMIT` past it), found through a bit for each address; one can be
  temporary, or ignore a count of hits.
- **Watchpoints**: up to `C64_MAX_WATCHPOINTS`, each over a range given in either order, for any of reads, writes and
  changes, with an optional value to match. `c64_debug_rebuild_masks` keeps a bitmap of the pages each kind watches. A
  change fires only when the value differs; a read watch does not fire on an immediate operand.
- **Stops**: the first hit ends the run, and `c64_stop_reason` names it: a breakpoint, a watchpoint, BRK, JAM, a raster
  line, a step done or the cycle limit.
- **Runs**: `c64_machine_step_instruction`; `c64_machine_step_over` and `c64_machine_step_out` within a cycle limit;
  `c64_machine_exec_debug` and `c64_machine_exec_frame_debug`, which can skip a breakpoint at the PC to resume from it;
  `c64_machine_run_to_raster`.
- **The trace**, a flight recorder of the latest instructions, takes the capacity it is enabled with, held between
  `C64_TRACE_MIN_CAPACITY` and `C64_TRACE_MAX_CAPACITY` (`DD_LIMIT` past what the config gave the ring); its entries
  are read oldest first.
- **The profiler** counts each address's cycles and hits, the run's cycles and instructions, IRQs (their count, cycles
  and longest), NMIs, and a span from one PC to another, a loop's period when the two are one (its count, shortest,
  longest, and how many ran past a frame's cycles). It needs `config.profiler` (`DD_UNSUPPORTED` without).
  `c64_machine_stop_profile` answers `DD_TOO_SMALL` for short tables, stopping nothing, and zeros when nothing ran.
- **A capture** (`c64_debug_capture`) perturbs nothing: it takes $DC0D, $D019, $D01E and $D01F from the chips' state,
  since reading $DC0D or a collision register clears it.

## app8bit

How app8bit runs its machine; [app.md](app.md) says what it does, [mcp.md](mcp.md) what its agent can do.

- **The start** (`app8_machine_begin`) loads the ROMs and makes a machine with the largest trace and the profiler,
  which the debugger's traps and profiles use. It lends the machine the picture, runs 3,000,000 cycles silent to boot,
  then turns sound on at `APP8_SAMPLE_RATE`. The frames start as write 0, ready 1 and read 2, and the pacer on the
  clock.
- **A frame** (`emulate_frame`) runs under `machine_lock`. It returns at once when stopping or paused, and applies the
  joysticks. It runs to the end of the frame, so the picture is a whole one after the boot's odd-length run too:
  through `c64_machine_exec_frame_debug` while the user has traps set, where a stop pauses the machine and keeps the
  event, else through `c64_machine_exec_frame`. It passes the sound to the stream, or discards it, and captures the
  picture, with the debugger's capture outside Play mode, into the write frame and swaps the frames under `frame_lock`
  (`app8_capture_frame_locked`). It then lets the machine go, counts the frame and posts it.
- **Sound** (`app8_audio_submit`) asks the stream for room before it generates, because generating moves the SID's
  clock on and a full stream would lose that frame. If submission fails, `audio_fallback_locked` puts the pacer on
  the clock and publishes the reason for the window to log. If a long debugger step leaves more samples than the
  buffer can hold, discarding those samples resyncs the SID clock so the next frame can generate sound.
- **The pacer** (`app8_pacer_due`): while a stream plays, a frame is due whenever it has room, so the sound card's clock
  keeps the C64's time, and the thread asks again after 1 ms, since a stream makes room a block at a time at a pace the
  pacer cannot see. Otherwise frames are due at the PAL rate (`app8_frames_per_second`) by the clock, at most 5 at once,
  a longer stall dropped rather than caught up. Paused, the thread waits on its wake event 10 ms at a time, and the time
  it stood still is not caught up. `-test` runs its frames one after another.
- **The stream** (`app8_audio_start`) opens on the window's thread outside the lock, at `APP8_SAMPLE_RATE` in one
  channel with `APP8_AUDIO_BLOCKS`; the pacer takes its sink and sets `audio_ok` under `machine_lock`. It opens only
  for a window someone sees. `app8_audio_stop` clears `audio_ok` first, so a frame that starts meanwhile discards its
  sound rather than taking the closing stream for a failed one, then stops the stream and puts the pacer back on the
  clock under `machine_lock`, then closes the stream.
- **Assembly source** (`open_assembly`) keeps included files in the app's scratch until the debugger copies their text.
  The assembler uses a separate scratch arena so its restore does not reclaim those files.

## Where this lives

| File | Symbols |
| --- | --- |
| `include/lib64/machine.h` | the machine's API: `c64_config`, `c64_machine_size`, `c64_machine_init`, `c64_machine_exec` |
| `src/machine_state.h` | `struct c64_machine`, `c64_machine_state` |
| `src/machine.c` | `layout_for`, `c64_machine_init`, `c64_machine_exec_frame`, `needs_debug_exec`, `push_key`, `c64_machine_save`, `check_state`, `c64_machine_restore` |
| `src/cpu.c`, `src/opcodes.c` | `c64_cpu_exec`, `c64_cpu_exec_debug`, `c64_opcodes` |
| `src/machine_clock.c` | `c64_state_step_hardware`, `c64_state_tick_vic`, `c64_vic_fits` |
| `src/vic.c` | `c64_vic_render_scanline` |
| `src/machine_bus.c` | `c64_state_reset`, `c64_state_read_vic`, `c64_state_tick_cia`, `c64_cia_fits` |
| `src/sid.c` | `c64_sid_chip_clock`, `c64_sid_chip_fits` |
| `src/machine_sid.c` | `c64_machine_load_sid`, `c64_sid_player_step`, `c64_machine_set_audio_enabled`, `c64_machine_generate_audio` |
| `src/machine_media.c` | `c64_media_hold`, `c64_state_kernal_load`, `c64_state_editor_waiting`, `c64_start_command`, `c64_machine_autostart_disk`, `c64_machine_insert_disk` |
| `src/disk_image.c` | `c64_unpacked_disk_size`, `c64_unpack_disk` |
| `src/tap.c` | `c64_check_tap`, `c64_tap_first_file`, `c64_tape_play`, `c64_tape_step` |
| `src/disk.c`, `src/listing.c` | `c64_identify`, `c64_read_disk_directory`, `c64_read_tape_directory`, `c64_list_media` |
| `src/cartridge.c` | `c64_cart_load`, `c64_cart_reset`, `c64_cart_fits` |
| `src/debug.c` | `c64_debug_capture`, `c64_debug_rebuild_masks`, `c64_debug_on_read`, `c64_debug_record_trace` |
| `src/roms.c` | `c64_roms_builtin` |
| `src/sid_render.c`, `src/sid_analysis.c` | `c64_sid_render_load`, `c64_sid_render_read`, `c64_sid_render_close`, `c64_sid_find_length`, `c64_sid_scan_length` |
| `host/src/session.c` | `c64_session_start`, `run_machine`, `apply_input`, `publish`, `audio_open`, `c64_session_stop`, `c64_session_read_picture` |
| `app/app.h` | `app8_state` |
| `app/machine.c` | `app8_machine_begin`, `role_of`, `open_media`, `app8_capture_frame_locked`, `app8_take_frame`, `app8_pacer_due`, `app8_audio_submit`, `app8_audio_start`, `audio_fallback_locked`, `post_frame`, `emulate_frame`, `emulation_thread` |
| `app/views.c` | `frame_arrived`, `screen_refresh`, `screen_posted` |
| `app/tools.c` | `wait_take`, `screen_ready` |
