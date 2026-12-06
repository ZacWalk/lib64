# lib64 MCP server

`app8bit64r -mcp` serves the Commodore 64 emulator and 6502 assembly workbench
over the Model Context Protocol (MCP) on stdin and stdout so an agent can
assemble and reload `.asm` games, load BASIC, disks, tapes, cartridges, PRGs,
raw binaries and SID tunes, drive inputs deterministically, set symbolic
breakpoints and watchpoints, profile CPU cycles, save/restore snapshots and
inspect full 6510/VIC-II/CIA/SID/memory state. The shared protocol, switches,
generic tools, `-tool:` mode and Python client belong to
[libdesktop's docs/mcp.md](https://github.com/ZacWalk/libdesktop/blob/main/docs/mcp.md).

## Configuration

Register `app8bit64r.exe` (or `./bin/app8bit64r` on Linux/macOS) as a stdio MCP
server. Add `write` for stepping, breakpoints/watchpoints, memory writes,
scripted runs, snapshots, PRG export, joystick and `ui_input`/`ui_act`, and
`capture` for screenshots. Optionally append a C64 media or `.asm` path to `args`.

**VS Code (`.vscode/mcp.json`):**

```json
{
  "servers": {
    "lib64": {
      "type": "stdio",
      "command": "C:\\path\\to\\app8bit64r.exe",
      "args": ["-mcp", "-mcp-allow:write,capture"]
    }
  }
}
```

**GitHub Copilot CLI (`%USERPROFILE%\.copilot\mcp-config.json`), Claude Desktop or Cursor:**

```json
{
  "mcpServers": {
    "lib64": {
      "type": "stdio",
      "command": "C:\\path\\to\\app8bit64r.exe",
      "args": ["-mcp", "-mcp-allow:write,capture"]
    }
  }
}
```

By default the window runs out of sight, silent, and leaves user settings
untouched. Pass `-mcp-ui:visible` to watch the emulated C64 on the desktop.

## Permission tiers

| Tier | Allows in lib64 |
|------|-----------------|
| (none) | `status`, `help`, `ui_state`, `ui_controls`, `command_list`, `command_run` (Reset, Pause, Eject, Debug stepping/reload, Input mode, View mode: `view_play`, `view_simple_debugger`, `view_advanced_debugger`, `view_overlays`), `c64_open` (except `export_prg`), `c64_list`, `c64_type`, `c64_wait`, `c64_sid`, `c64_debug`, `diagnostics`, `log_read` |
| `write` | `c64_open` (`export_prg`), `c64_joystick`, `c64_step`, `c64_run_script`, `c64_memory`, `c64_trap`, `c64_snapshot`, `ui_act`, `ui_input` |
| `capture` | `screenshot` (captures the 384×272 VIC-II frame and optional debug panel) |
| Refused | `file_exit` (left to a user watching `-mcp-ui:visible`; close stdin to end the session) |

## Application tools

| Tool | Tier | Purpose |
|------|------|---------|
| `c64_open` | `read` (`write` for `export_prg`) | Loads/assembles a file (`.asm`/`.s`/`.a`/`.6502`, `.bas`, `.prg`, `.p00`, `.t64`, `.crt`, `.sid`, `.d64`/`.d71`/`.d81`, or raw `.bin` with `load_address`), inline `source` (`format="asm"\|"basic"`), or `reload=true` (re-reads from disk and rebinds symbolic traps). Supports `entry`, `song`, `sid_model` (`6581`\|`8580`), `symbols_path` (VICE `.lbl`/`.sym`/`.sym.json`), `start` (`run`\|`pause`\|`assemble_only`), and `export_prg` (with optional `basic_stub`) |
| `c64_list` | `read` | Non-destructively lists a `.d64`/`.d71`/`.d81`/`.t64` directory or `.sid` header (`path`), lists loaded assembly/external symbols (`symbols=true`, `filter`, `kind`), or resolves an address/symbol expression (`resolve`) to address, label and source `file:line` |
| `c64_type` | `read` | Types ASCII text into the KERNAL keyboard buffer as PETSCII (`\n` presses RETURN) and returns the updated screen once taken |
| `c64_wait` | `read` | Waits until `text` appears or `gone` disappears on the 40×25 text screen, `autostart_done` finishes, or `frames` PAL frames elapse |
| `c64_joystick` | `write` | Drives joystick `port` (`1` or `2`) with `directions` (array of `up`, `down`, `left`, `right`, `fire`), held for `hold_s` seconds (or held continuously when `hold_s=0`) |
| `c64_sid` | `read` | Inspects live SID voices (frequency, pulse width, control, ADSR, live envelope, mute), filter, volume and model; optionally selects a sub-tune (`song`), switches `model` (`6581`\|`8580`), or mutes voices (`mute_voices`) |
| `c64_step` | `write` | Pauses and steps deterministically while honouring breakpoints, watchpoints, BRK and JAM: `frames`, `instructions`, `step_over` (JSR), `step_out` (RTS/RTI), `raster` (0..311), `cycles`, or `until` (one-shot address/symbol breakpoint) |
| `c64_run_script` | `write` | Runs up to 30,000 PAL frames synchronously at full native speed with frame-keyed joystick/key `inputs`, one-shot or repeating `pokes`, periodic or change-driven `probes`, early stop on traps/`stop_on_text`, and a per-symbol cycle profiler (`profile=true`, `span_start`/`span_end` frame-budget tracking, IRQ timing) |
| `c64_debug` | `read` | Side-effect-free inspection: 6510 registers/flags/halted, banking `$01`, IRQ/NMI vectors, VIC-II mode/raster/scroll/all 8 sprites/collisions, CIA timers, symbol- and source-annotated disassembly (`disasm_target`, `disasm_lines`), stack call-site decode (`stack=true`), flight-recorder trace (`trace=true`), raw 40×25 screen+colour dump (`screen_dump=true`), and multi-space peek (`address` or `symbol`, `space`: `cpu`\|`ram`\|`color`\|`vic`\|`cia1`\|`cia2`\|`sid`) |
| `c64_memory` | `write` | Writes bytes into any memory space by address or symbol (`writes`), edits 6510 `registers` (`pc`/`a`/`x`/`y`/`sp`/`status`), and snapshots/diffs memory ranges (`diff_action`: `snapshot`\|`diff`\|`clear`) |
| `c64_trap` | `write` | Manages symbolic execution breakpoints (`ignore_count`, `temporary`), memory watchpoints (`write`, `read`, `change`, `rw`, `read_change`, optional `value` filter), `break_on_brk`, `break_on_jam`, and the instruction trace ring buffer (`trace_enabled`, `trace_size`) |
| `c64_snapshot` | `write` | Saves, restores, lists or deletes complete in-memory C64 hardware state snapshots without disturbing active breakpoints or watchpoints |

`ui_state` reports `media`, `kind`, `disk`, `cartridge`, `arrow_keys`, `paused`,
`debug_mode` (`play`, `simple` or `advanced`), `debug_panel`, `overlays`,
`audio`, `frame`, `sid_model`, `symbols`, `last_stop_reason`/
`last_stop_pc` (when stopped on a trap), `song`/`songs` (while a SID plays) and,
in text modes, the full 40×25 `screen` text.

## Example workflows

**Develop, debug and profile a 6502 assembly game:**

1. Assemble and load: `c64_open` with `path="C:\\code\\sites\\64ready\\web\\static\\games\\karaja.asm"` (pass `sid_model="8580"` for 8580 tunes such as `rat72.asm`, or `start="pause"` to break right at `$0810`).
2. Browse symbols with `c64_list` (`symbols=true, filter="hit"`), enable the flight recorder and set a symbolic watchpoint or breakpoint with `c64_trap` (`action="add_watchpoint", target="belt", kind="change"`).
3. Drive gameplay deterministically and profile frame budgets in one call with `c64_run_script` (`frames=300, inputs=[...], probes=["frame_count","belt"], profile=true, span_start="SCREEN_WORK", span_end="WAIT_FRAME"`).
4. Save a checkpoint with `c64_snapshot` (`action="save", name="gameplay"`), inspect sprites, stack, trace and colour RAM with `c64_debug`, edit the `.asm` file on disk, and call `c64_open` with `reload=true` — symbolic breakpoints and watchpoints automatically rebind to their new addresses.

**Write and run a BASIC program interactively:**

1. Call `c64_type` with `text="10 PRINT 6*7\nRUN\n"` (or load a `.bas` file directly via `c64_open`).
2. Call `c64_wait` with `text="42"` — the response includes the 40×25 screen showing `42` and `READY.`.

**Inspect a disk image or SID tune:**

1. Call `c64_list` with `path="C:\\c64\\game.d64"` to see directory entries, then `c64_open` with `entry="GAME"`.
2. For `.sid` files, call `c64_open` with `song=1` and `c64_sid` to inspect or mute voices (`mute_voices=[1, 2]`).

## Testing

```powershell
.\dd.ps1 test -L headless               # runs lib64_emulator, lib64_host, lib64_app_headless, app8bit-agent and app8bit-mcp
```

`app8bit-agent` runs libdesktop's smoke test and `app8bit-mcp`
([test/test_mcp_session.py](../test/test_mcp_session.py)) exercises all twelve
`c64_*` tools headlessly.
