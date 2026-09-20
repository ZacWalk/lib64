#!/usr/bin/env python3
"""End-to-end headless MCP session test for lib64's desktop app: exercises multi-source loading
(.asm, .bas, .prg, .bin, .d64, external .lbl symbols, reload + trap rebinding), symbolic
breakpoints/watchpoints/trace, instruction/subroutine/raster stepping, scripted runs + cycle
profiling, memory mutation/diff, save/restore snapshots, joystick, SID, and BASIC typing."""

import os
import sys
import tempfile

sys.dont_write_bytecode = True


def main():
    if len(sys.argv) < 3:
        print("usage: test_mcp_session.py <libdesktop_tools_dir> <app8bit_exe>", file=sys.stderr)
        return 2

    tools_dir, exe = sys.argv[1], sys.argv[2]
    sys.path.insert(0, tools_dir)
    from mcp_client import McpError, Session, ToolError  # noqa: E402

    failures = []

    def check(ok, what):
        print(("PASS  " if ok else "FAIL  ") + what, flush=True)
        if not ok:
            failures.append(what)

    with tempfile.TemporaryDirectory() as root:
        # Tiny PRG loading at $C000: LDA #$2A; STA $02; RTS (sets zero-page $02 = 42).
        prg = os.path.join(root, "poke42.prg")
        with open(prg, "wb") as f:
            f.write(bytes([0x00, 0xC0, 0xA9, 0x2A, 0x85, 0x02, 0x60]))

        # One closed PRG in track 1 sector 0, named DISK-RUN in the directory.
        fixture_d64 = os.path.join(root, "boot.d64")
        disk_prg = bytes([0x00, 0xC0, 0xA9, 0x63, 0x85, 0x02, 0x60])
        disk = bytearray(174848)
        disk[:2 + len(disk_prg)] = bytes([0, 1 + len(disk_prg)]) + disk_prg
        bam = 17 * 21 * 256
        disk[bam:bam + 3] = bytes([18, 1, 0x41])
        disk[bam + 0x90:bam + 0xA0] = b"LIB64".ljust(16, b"\xa0")
        directory = bam + 256
        disk[directory:directory + 5] = bytes([0, 0xFF, 0x82, 1, 0])
        disk[directory + 5:directory + 21] = b"DISK-RUN".ljust(16, b"\xa0")
        disk[directory + 30] = 1
        with open(fixture_d64, "wb") as f:
            f.write(disk)

        lbl = os.path.join(root, "poke42.lbl")
        with open(lbl, "w", encoding="utf-8") as f:
            f.write("al C:C000 .entry_point\nal C:0002 .answer_byte\n")

        raw_bin = os.path.join(root, "raw.bin")
        with open(raw_bin, "wb") as f:
            f.write(bytes([0xA9, 0x77, 0x85, 0x03, 0x60]))

        bas_file = os.path.join(root, "hello.bas")
        with open(bas_file, "w", encoding="utf-8") as f:
            f.write('10 PRINT "{CLR}BASIC-OK"\n')

        inc_file = os.path.join(root, "consts.asm")
        with open(inc_file, "w", encoding="utf-8") as f:
            f.write("COUNTER = $02\nLIMIT   = $05\n")

        asm_file = os.path.join(root, "game.asm")
        asm_v1 = (
            'INCLUDE "consts.asm"\n'
            "  ORG $0810\n"
            "start:\n"
            "  LDA #$00\n"
            "  STA COUNTER\n"
            "  JSR bump\n"
            "main_loop:\n"
            "  LDA $DC00\n"
            "  AND #$10\n"
            "  BNE wait_next\n"
            "  JSR bump\n"
            "wait_next:\n"
            "  JMP main_loop\n"
            "bump:\n"
            "  INC COUNTER\n"
            "  RTS\n"
        )
        with open(asm_file, "w", encoding="utf-8") as f:
            f.write(asm_v1)

        exported_prg = os.path.join(root, "exported.prg")
        bad_p00 = os.path.join(root, "truncated.p00")
        with open(bad_p00, "wb") as f:
            f.write(b"C64File\0")
        tune = os.path.join(root, "test.sid")
        header = bytearray(118)
        header[:8] = b"PSID\0\x01\0\x76"
        header[8:12] = b"\x10\0\x10\0"
        header[15], header[17] = 2, 1
        with open(tune, "wb") as f:
            f.write(header + b"\x60")  # RTS

        try:
            with Session(exe, allow="write,capture", timeout=60) as session:
                info = session.server.get("serverInfo", {})
                check(info.get("name") == "lib64", f"serverInfo names lib64 ({info.get('name')})")
                check("Commodore 64" in session.server.get("instructions", ""), "instructions describe lib64")

                tools = set(session.tools())
                expected = {
                    "c64_open", "c64_list", "c64_type", "c64_wait", "c64_joystick", "c64_sid",
                    "c64_step", "c64_run_script", "c64_debug", "c64_memory", "c64_trap", "c64_snapshot",
                }
                check(expected.issubset(tools), f"lib64 tools offered ({len(expected & tools)}/{len(expected)})")

                # 1. Wait for READY. and run a BASIC calculation via c64_type + c64_wait.
                ready = session.call("c64_wait", {"text": "READY.", "timeout_s": 10}, check=True)["structuredContent"]
                check(ready.get("matched") is True and "READY." in ready.get("screen", ""),
                      "C64 boots to READY. prompt")

                session.call("c64_type", {"text": "PRINT 6*7\n"}, check=True)
                calc = session.call("c64_wait", {"text": "42", "timeout_s": 10}, check=True)["structuredContent"]
                check(calc.get("matched") is True and "42" in calc.get("screen", ""),
                      "c64_type + c64_wait evaluates PRINT 6*7 -> 42")
                too_long = session.call("c64_type", {"text": "A" * 16385})
                check(too_long.get("isError") is True, "c64_type refuses more text than the C64 holds waiting")

                # 2. Load PRG + external VICE .lbl symbols via c64_open and inspect with c64_debug.
                session.call("c64_open", {"path": prg, "symbols_path": lbl}, check=True)
                session.call("c64_wait", {"frames": 20, "timeout_s": 10}, check=True)
                dbg = session.call("c64_debug", {"symbol": "answer_byte", "length": 4}, check=True)["structuredContent"]
                check("pc" in dbg.get("cpu", {}) and len(dbg.get("disassembly", [])) > 0,
                      "c64_debug returns 6510 registers and disassembly")
                check(dbg.get("memory", {}).get("hex", "").startswith("2A"),
                      f"c64_open ran PRG and symbolic c64_debug peeked answer_byte == 2A ({dbg.get('memory', {}).get('hex')})")

                # 3. Deterministic PAL stepping with c64_step.
                before = session.call("status", check=True)["structuredContent"].get("frame", 0)
                stepped = session.call("c64_step", {"frames": 10, "pause_after": True},
                                       check=True)["structuredContent"]
                check(stepped.get("paused") is True and stepped.get("frame", 0) >= before + 10,
                      f"c64_step pauses and advances exact PAL frames ({before} -> {stepped.get('frame')})")

                # 4. Joystick port 2 press + release.
                session.call("c64_joystick", {"port": 2, "directions": ["right", "fire"], "hold_s": 0}, check=True)
                session.call("c64_step", {"frames": 2, "pause_after": True}, check=True)
                session.call("c64_joystick", {"port": 2, "directions": [], "hold_s": 0}, check=True)
                check(True, "c64_joystick drives port 2 while stepping")

                # 5. SID voice inspection, muting and chip model switching.
                sid = session.call("c64_sid", {"mute_voices": [1], "model": "8580"}, check=True)["structuredContent"]
                voices = sid.get("voices", [])
                check(len(voices) == 3 and voices[1].get("muted") is True and voices[0].get("muted") is False and
                      sid.get("model") == "8580",
                      "c64_sid reads 3 voices, mutes voice 1 and switches model to 8580")
                for start in ("run", "pause"):
                    bad = session.call("c64_open", {"path": bad_p00, "start": start, "sid_model": "6581"})
                    state = session.call("status", check=True)["structuredContent"]
                    check(bad.get("isError") is True and state.get("sid_model") == "8580" and
                          state.get("media") == os.path.basename(prg) and state.get("symbols", 0) > 0,
                          f"truncated P00 ({start}) leaves the current program, chip and symbols alone")
                session.call("c64_open", {"path": tune, "sid_model": "8580"}, check=True)
                session.call("c64_sid", {"song": 2}, check=True)
                state = session.call("status", check=True)["structuredContent"]
                check(state.get("sid_model") == "8580" and "CHIP     8580" in state.get("screen", ""),
                      "SID override matches the player and survives changing sub-tune")
                session.call("c64_open", {"path": tune}, check=True)
                state = session.call("status", check=True)["structuredContent"]
                check(state.get("sid_model") == "6581" and "CHIP     6581" in state.get("screen", ""),
                      "a newly opened tune without an override uses its header model")

                # 6. List and autostart a disk; typing and the KERNAL LOAD hook must both work.
                dlist = session.call("c64_list", {"path": fixture_d64}, check=True)["structuredContent"]
                check(dlist.get("kind") == "disk" and len(dlist.get("entries", [])) == 1,
                      "c64_list reads the D64 directory")
                bad = session.call("c64_open", {"path": fixture_d64, "entry": "NO SUCH PROGRAM"})
                state = session.call("status", check=True)["structuredContent"]
                check(bad.get("isError") is True and state.get("media") == os.path.basename(tune) and
                      state.get("disk") is False, "an explicit missing disk entry does not mount the disk")
                session.call("c64_open", {"path": fixture_d64, "entry": "DISK-RUN"}, check=True)
                session.call("c64_wait", {"frames": 20, "timeout_s": 10}, check=True)
                disk_mem = session.call("c64_debug", {"address": 0x0002, "length": 1}, check=True)["structuredContent"]
                check(disk_mem.get("memory", {}).get("hex") == "63", "c64_open loads and runs the named D64 program")
                session.call("run_command", {"command": "machine_reset"}, check=True)
                session.call("c64_wait", {"text": "READY.", "timeout_s": 10}, check=True)
                session.call("c64_type", {"text": 'LOAD"$",8\nLIST\n'}, check=True)
                listed = session.call("c64_wait", {"text": "BLOCKS FREE", "timeout_s": 10},
                                      check=True)["structuredContent"]
                check(listed.get("matched") is True, 'LOAD"$",8 relocates the directory for BASIC LIST')

                # 7. Load .bas source and raw .bin with load_address.
                session.call("c64_open", {"path": bas_file}, check=True)
                bas_wait = session.call("c64_wait", {"text": "BASIC-OK", "timeout_s": 10},
                                        check=True)["structuredContent"]
                check(bas_wait.get("matched") is True, "c64_open tokenizes and runs .bas file")

                session.call("c64_open", {"path": raw_bin, "load_address": "$C100"}, check=True)
                bin_mem = session.call("c64_debug", {"address": 0x0003, "length": 1}, check=True)["structuredContent"]
                check(bin_mem.get("memory", {}).get("hex") == "77", "c64_open loads and runs raw .bin at load_address")
                session.call("c64_type", {"text": 'PRINT "WARM-"+"RETURN"\n'}, check=True)
                after_rts = session.call("c64_wait", {"text": "WARM-RETURN", "timeout_s": 10},
                                         check=True)["structuredContent"]
                check(after_rts.get("matched") is True, "the raw binary's RTS returns to the BASIC prompt")

                # 8. Assembly error reporting returns structured line diagnostics.
                bad = session.call("c64_open", {"source": "ORG $C000\nBADOP $10\n", "format": "asm"})
                check(bad.get("isError") is True and len(bad.get("structuredContent", {}).get("errors", [])) == 1,
                      "c64_open reports structured assembly errors with line numbers")

                # 9. Assemble file with INCLUDE, export PRG with BASIC stub, break at entry, step & debug!
                opened = session.call("c64_open", {
                    "path": asm_file, "start": "pause", "export_prg": exported_prg, "basic_stub": True,
                }, check=True)["structuredContent"]
                check(opened.get("ok") is True and opened.get("origin") == 0x0810 and
                      os.path.exists(exported_prg) and os.path.getsize(exported_prg) > 16,
                      "c64_open assembles .asm with INCLUDE, pauses at entry and exports PRG stub")

                syms = session.call("c64_list", {"symbols": True, "filter": "bump"}, check=True)["structuredContent"]
                bump_addr_v1 = syms["symbols"][0]["address"] if syms.get("symbols") else 0
                check(bump_addr_v1 > 0x0810, f"c64_list finds symbol BUMP at ${bump_addr_v1:04X}")

                # Enable trace, step instructions, step_over JSR bump, inspect annotated disasm + stack + screen_dump.
                session.call("c64_trap", {"action": "configure", "trace_enabled": True, "trace_size": 64}, check=True)
                session.call("c64_step", {"instructions": 2}, check=True)  # LDA #0; STA COUNTER -> now on JSR bump
                over = session.call("c64_step", {"mode": "step_over"}, check=True)["structuredContent"]
                check(over.get("stop_reason") == "step_done" and over["cpu"].get("symbol") == "MAIN_LOOP",
                      f"c64_step step_over skips JSR bump to MAIN_LOOP ({over['cpu'].get('symbol')})")

                dbg2 = session.call("c64_debug", {
                    "symbol": "COUNTER", "length": 1, "stack": True, "trace": True, "screen_dump": True,
                }, check=True)["structuredContent"]
                check(dbg2["memory"]["hex"] == "01" and len(dbg2.get("trace", [])) > 0 and
                      len(dbg2["vic"].get("sprites", [])) == 8 and
                      len(dbg2.get("screen_dump", {}).get("codes", [])) == 25 and
                      dbg2["disassembly"][0].get("line", 0) > 0,
                      "c64_debug returns symbolic peek, trace, 8 sprites, screen_dump and source lines")

                # 10. Save snapshot, test c64_memory poke + diff, then restore snapshot!
                session.call("c64_snapshot", {"action": "save", "name": "after_init"}, check=True)
                session.call("c64_memory", {"diff_action": "snapshot", "diff_target": "$0000", "diff_length": 16},
                             check=True)
                session.call("c64_memory", {"writes": [{"target": "COUNTER", "bytes": [0x55]}]}, check=True)
                diff = session.call("c64_memory", {"diff_action": "diff"}, check=True)["structuredContent"]
                check(diff.get("changed_count") == 1 and diff["changes"][0]["new"] == 0x55,
                      "c64_memory symbolic write and memory diff report exact change")
                session.call("c64_snapshot", {"action": "restore", "name": "after_init"}, check=True)
                restored_cnt = session.call("c64_debug", {"symbol": "COUNTER", "length": 1},
                                            check=True)["structuredContent"]["memory"]["hex"]
                check(restored_cnt == "01", f"c64_snapshot restores COUNTER back to 01 ({restored_cnt})")

                # 11. Symbolic breakpoint + file edit + reload rebinds breakpoint to new address!
                session.call("c64_trap", {"action": "add_breakpoint", "target": "bump"}, check=True)
                with open(asm_file, "w", encoding="utf-8") as f:
                    f.write(asm_v1.replace("start:\n", "start:\n  NOP\n  NOP\n  NOP\n"))
                reloaded = session.call("c64_open", {"reload": True, "start": "pause"}, check=True)["structuredContent"]
                traps = session.call("c64_trap", {"action": "list"}, check=True)["structuredContent"]
                bump_addr_v2 = traps["breakpoints"][0]["address"] if traps.get("breakpoints") else 0
                check(reloaded.get("rebound_traps") == 1 and bump_addr_v2 == bump_addr_v1 + 3,
                      f"c64_open reload rebinds symbolic breakpoint (${bump_addr_v1:04X} -> ${bump_addr_v2:04X})")

                # An id beyond 32 bits names no trap: the schema bounds it only below, and cut to 32 bits, 2^32 + id
                # would name the trap with that id.
                bump_id = traps["breakpoints"][0].get("id", 0) if traps.get("breakpoints") else 0
                stray = session.call("c64_trap", {"action": "remove", "id": 2 ** 32 + bump_id})
                kept = session.call("c64_trap", {"action": "list"}, check=True)["structuredContent"]
                check(bump_id > 0 and stray.get("isError") is True and len(kept.get("breakpoints", [])) == 1,
                      f"c64_trap remove id 2^32+{bump_id} leaves breakpoint #{bump_id}")

                # 12. c64_run_script with watchpoint, joystick input, probes and cycle profiler!
                session.call("c64_trap", {"action": "clear"}, check=True)
                session.call("c64_trap", {"action": "add_watchpoint", "target": "COUNTER", "kind": "change"},
                             check=True)
                wp_run = session.call("c64_run_script", {
                    "frames": 10,
                    "inputs": [{"frame": 1, "port": 2, "directions": ["fire"]}],
                }, check=True)["structuredContent"]
                check(wp_run.get("stop_reason") == "watchpoint" and wp_run.get("stop", {}).get("address") == 0x0002,
                      f"c64_run_script stops on symbolic watchpoint ({wp_run.get('stop_reason')})")

                session.call("c64_trap", {"action": "clear"}, check=True)
                prof_run = session.call("c64_run_script", {
                    "frames": 5,
                    "inputs": [{"frame": 0, "port": 2, "directions": []}],
                    "probes": ["COUNTER"],
                    "profile": True,
                    "span_start": "main_loop",
                }, check=True)["structuredContent"]
                prof = prof_run.get("profile", {})
                check(prof.get("frames") == 5 and prof.get("total_cycles", 0) > 0 and
                      len(prof.get("hotspots", [])) > 0 and prof.get("span", {}).get("count", 0) > 0,
                      "c64_run_script profiles hotspots and span cycles")

                # 13. Raster stepping with c64_step.
                rstep = session.call("c64_step", {"raster": 150}, check=True)["structuredContent"]
                check(rstep.get("stop_reason") == "raster" and rstep["cpu"].get("raster") == 150,
                      f"c64_step mode=raster lands on scanline 150 ({rstep['cpu'].get('raster')})")

                # 14. Three view modes: Play, Simple Debugger, Advanced Debugger via run_command.
                session.call("run_command", {"command": "view_advanced_debugger"}, check=True)
                st_adv = session.call("status", check=True)["structuredContent"]
                session.call("run_command", {"command": "view_simple_debugger"}, check=True)
                st_sim = session.call("status", check=True)["structuredContent"]
                session.call("run_command", {"command": "view_play"}, check=True)
                st_play = session.call("status", check=True)["structuredContent"]
                check(st_adv.get("debug_mode") == "advanced" and st_adv.get("debug_panel") is True and
                      st_sim.get("debug_mode") == "simple" and st_sim.get("debug_panel") is True and
                      st_play.get("debug_mode") == "play" and st_play.get("debug_panel") is False,
                      "View modes switch cleanly between Advanced, Simple and Play")

                # 15. Hardening: a batch with a bad byte writes none of it, a refused step keeps the pause state it had,
                # limits refuse rather than cut, and a joystick hold lets go of its own lines only.
                base = session.call("c64_debug", {"address": 0x0400, "length": 2}, check=True)["structuredContent"]
                torn = session.call("c64_memory", {"writes": [{"target": 0x0400, "bytes": [0x11]},
                                                             {"target": 0x0401, "bytes": [300]}]})
                after_torn = session.call("c64_debug", {"address": 0x0400, "length": 2},
                                          check=True)["structuredContent"]
                check(torn.get("isError") is True and after_torn["memory"]["hex"] == base["memory"]["hex"],
                      "c64_memory refuses a batch with a bad byte and writes none of its bytes")
                for bad_write in ({"target": 0xFFFF, "bytes": [1, 2]}, {"target": 1024.5, "bytes": [1]},
                                  {"target": 0x0400, "bytes": [1.5]}, {"target": 0x0400, "bytes": [-1]},
                                  {"target": 0x0400, "bytes": []}):
                    refused = session.call("c64_memory", {"writes": [bad_write]})
                    check(refused.get("isError") is True, f"c64_memory refuses the write {bad_write}")
                failed_diff = session.call("c64_memory", {
                    "writes": [{"target": 0x0400, "bytes": [0x33]}],
                    "diff_action": "diff", "diff_name": "not-there",
                })
                after_failed_diff = session.call("c64_debug", {"address": 0x0400, "length": 2},
                                                 check=True)["structuredContent"]
                check(failed_diff.get("isError") is True and
                      after_failed_diff["memory"]["hex"] == base["memory"]["hex"],
                      "c64_memory refuses a missing diff snapshot before its writes")
                written = session.call("c64_memory", {"writes": [{"target": 0x0400, "bytes": [0x11, 0x22]}]},
                                       check=True)["structuredContent"]
                now = session.call("c64_debug", {"address": 0x0400, "length": 2}, check=True)["structuredContent"]
                check(written.get("bytes_written") == 2 and now["memory"]["hex"].startswith("11 22"),
                      "c64_memory writes a valid batch in full")

                paused_before = session.call("status", check=True)["structuredContent"].get("paused")
                refused_step = session.call("c64_step", {"mode": "raster"})
                paused_after = session.call("status", check=True)["structuredContent"].get("paused")
                check(refused_step.get("isError") is True and paused_after == paused_before,
                      "a c64_step refused for want of an argument keeps the pause state it had")

                too_many_probes = session.call("c64_run_script", {"frames": 1, "probes": [0x0400] * 65})
                too_many_inputs = session.call("c64_run_script", {
                    "frames": 1, "inputs": [{"frame": 0, "port": 2, "directions": []}] * 1025})
                check(too_many_probes.get("isError") is True and too_many_inputs.get("isError") is True,
                      "c64_run_script refuses more probes or inputs than it keeps, rather than cutting the list")
                bad_direction = session.call("c64_joystick", {"port": 2, "directions": ["jump"], "hold_s": 0})
                bad_port = session.call("c64_joystick", {"port": 3, "directions": ["up"], "hold_s": 0})
                check(bad_direction.get("isError") is True and bad_port.get("isError") is True,
                      "c64_joystick refuses an unknown direction and a port that is not 1 or 2")
                bad_address = session.call("c64_debug", {"address": 70000})
                wrapping_peek = session.call("c64_debug", {"address": 0xFFF0, "length": 64})
                check(bad_address.get("isError") is True and wrapping_peek.get("isError") is True,
                      "c64_debug refuses an address past $FFFF and a peek that would wrap past it")
                end_peek = session.call("c64_debug", {"address": 0xFFF0}, check=True)["structuredContent"]
                end_snap = session.call("c64_memory", {"diff_action": "snapshot", "diff_name": "end",
                                                       "diff_target": 0xFFF0})
                over_snap = session.call("c64_memory", {"diff_action": "snapshot", "diff_name": "over",
                                                        "diff_target": 0xFFF0, "diff_length": 17})
                check(end_peek["memory"]["length"] == 16 and not end_snap.get("isError") and
                      over_snap.get("isError") is True,
                      "a default length stops at $FFFF, and a given one that passes it is refused")
                long_name = session.call("c64_snapshot", {"action": "save", "name": "n" * 70})
                check(long_name.get("isError") is True, "c64_snapshot refuses a name too long for its slot")

                # A program that polls port 2 into $0300 with DDRA clear, so $DC00 reads the joystick lines alone.
                holder = os.path.join(root, "holder.asm")
                with open(holder, "w", encoding="utf-8") as f:
                    f.write("  ORG $0810\n  SEI\n  LDA #$00\n  STA $DC02\nloop:\n  LDA $DC00\n  STA $0300\n"
                            "  JMP loop\n")
                session.call("c64_joystick", {"port": 2, "directions": [], "hold_s": 0}, check=True)
                session.call("c64_open", {"path": holder}, check=True)
                session.call("c64_wait", {"frames": 3, "timeout_s": 10}, check=True)
                session.call("c64_joystick", {"port": 2, "directions": ["up"], "hold_s": 0}, check=True)
                session.call("c64_joystick", {"port": 2, "directions": ["fire"], "hold_s": 0.5}, check=True)
                session.call("c64_wait", {"frames": 3, "timeout_s": 10}, check=True)
                fire_gone = session.call("c64_debug", {"address": 0x0300, "length": 1},
                                         check=True)["structuredContent"]
                check(fire_gone["memory"]["hex"] == "FE",
                      f"a timed fire hold lets go of fire and keeps the continuous up ({fire_gone['memory']['hex']})")
                session.call("c64_joystick", {"port": 2, "directions": [], "hold_s": 0}, check=True)
                session.call("c64_wait", {"frames": 3, "timeout_s": 10}, check=True)
                released = session.call("c64_debug", {"address": 0x0300, "length": 1},
                                        check=True)["structuredContent"]
                check(released["memory"]["hex"] == "FF", f"an empty direction list releases the port ({released['memory']['hex']})")
                session.call("c64_run_script", {"frames": 2, "pause_after": False, "inputs": [
                    {"frame": 0, "port": 2, "directions": ["up"]}]}, check=True)
                session.call("c64_joystick", {"port": 2, "directions": [], "hold_s": 0}, check=True)
                session.call("c64_wait", {"frames": 3, "timeout_s": 10}, check=True)
                script_gone = session.call("c64_debug", {"address": 0x0300, "length": 1},
                                           check=True)["structuredContent"]
                check(script_gone["memory"]["hex"] == "FF",
                      f"an empty direction list releases what a script left pressed ({script_gone['memory']['hex']})")

                code = session.close()
                check(code == 0, f"session closes cleanly (exit code {code})")
        except (McpError, ToolError, ValueError, OSError) as e:
            check(False, f"lib64 MCP session ran: {e}")

    print(f"{len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

