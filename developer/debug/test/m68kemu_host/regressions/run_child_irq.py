#!/usr/bin/env python3
"""Exercise guest child IRQs with Moira and a deterministic E-clock."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
# Author: Michele Dipace (@kaffeine1)

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - this developer test runs a selected compiler
import sys
import tempfile

sys.dont_write_bytecode = True
from device_commands import device_commands
from run_child_projection import extract_function, extract_struct
from run_lock_boundary import extract_define, extract_struct as extract_record

HERE = Path(__file__).resolve().parent
BRIDGE = Path("rom/m68kemu")


def check_packet_vectors(bridge):
    """Match both policy switches by name and slot, including reserved holes."""
    conf = (bridge.parent / "dos/dos.conf").read_text(encoding="latin1")
    functions = conf.split("##begin functionlist", 1)[1].split("##end functionlist", 1)[0]
    slot = 0
    vectors = {}
    for line in functions.splitlines():
        line = line.partition("#")[0].strip()
        if line.startswith(".skip "):
            slot += int(line.split()[1])
        elif line and not line.startswith("."):
            slot += 1
            name = re.search(r"(\w+)\s*\(", line)[1]
            vectors[name] = slot * 6
    source = (bridge / "m68kemu_moira.cpp").read_text()
    table = source.split("enum PacketDosVector : ULONG {", 1)[1].split("};", 1)[0]
    for entry in table.strip().split(","):
        name, offset = re.fullmatch(r"\s*Dos_(\w+)\s*=\s*(\d+)\s*", entry).groups()
        if vectors[name] != int(offset):
            raise ValueError(f"{name} is -{vectors[name]} in dos.conf, not -{offset}")
    policy = source.split("bool packetWaitAllows(", 1)[1].split("void refusePacketCall(", 1)[0]
    if re.search(r"\bcase\s+(?!Dos_)", policy):
        raise ValueError("use named DOS vectors in the packet policy")


def packet_code(bridge, output):
    check_packet_vectors(bridge)
    dos = bridge.parents[1] / "compiler/include/dos"
    types = (dos / "dosextens.h").read_text(encoding="latin1")
    constants = (dos / "dos.h").read_text(encoding="latin1")
    signals = (dos.parent / "exec/tasks.h").read_text(encoding="latin1")
    (output / "packet-types.inc").write_text(
        extract_record(types, "DosPacket", "dosextens.h")
        + extract_define(types, "ACTION_WAIT_CHAR", "dosextens.h")
        + extract_define(types, "ACTION_READ", "dosextens.h")
        + extract_define(signals, "SIGB_DOS", "tasks.h")
        + extract_define(constants, "DOSFALSE", "dos.h"))
    (output / "packet-policy.inc").write_text("".join(
        extract_define(constants, name, "dos.h")
        for name in ("DOS_STDPKT", "DOS_CLI", "ERROR_OBJECT_IN_USE")))
    tasks = bridge / "m68kemu_tasks.c"
    code = extract_struct(tasks, "PacketWait")
    for name in ("packet_reply_port", "packet_arrived", "collect_packet", "m68k_file_packet",
                 "m68k_refuse_packet_call"):
        code += extract_function(tasks, name)
    code += extract_function(bridge / "m68kemu_runtime.c", "m68k_fh_handler")
    exec_source = bridge / "m68kemu_thunks.c"
    code += extract_function(exec_source, "exec_cause")
    code += extract_function(exec_source, "thunk_exec_Cause")
    table = exec_source.read_text().split("m68kemu_thunks_exec[] = {", 1)[1]
    entry, = re.findall(r"\{\s*180\s*,\s*thunk_exec_Cause\s*\}", table.split("};", 1)[0])
    code += f"const struct M68KThunkEntry child_Cause = {entry};\n"
    for name in ("dos_packet_caller", "dos_caller_stopped", "dos_packet_done", "dos_buffer_pin",
                 "datestamp_in"):
        code += extract_function(exec_source, name)
    for suffix, name in (("", "WaitForChar_m"), ("", "Read"), ("", "IoErr"), ("_gen", "FGetC"),
                         ("", "DateStamp_m"), ("", "CompareDates_m"), ("_gen", "FilePart"),
                         ("_gen", "UnLockDosList")):
        source = bridge / f"m68kemu_thunks{suffix}.c"
        function = "thunk_dos_" + name
        code += extract_function(source, function)
        table = source.read_text().split(f"m68kemu_thunks_dos{suffix}[] = {{", 1)[1]
        entry, = re.findall(r"\{\s*\d+\s*,\s*" + function + r"\s*\}", table.split("};", 1)[0])
        code += f"const struct M68KThunkEntry child_{name} = {entry};\n"
    (output / "packet.inc").write_text(code)


def prepare(bridge, output):
    output.mkdir(parents=True, exist_ok=True)
    packet_code(bridge, output)
    tasks = bridge / "m68kemu_tasks.c"
    task_code = tasks.read_text()
    wait_functions = ("cia_wait_req", "timer_reap", "m68k_ts_timers_free",
                      "m68k_chipset_wait_armed", "m68k_task_removed", "wait_cycle",
                      "wait_until", "timer_lost", "port_address", "timer_port", "timer_ready",
                      "m68k_wait_timer",
                      "wait_requested", "wait_core", "m68k_wait_sigs",
                      "delay_native", "m68k_delay_ticks")
    thunks = bridge / "m68kemu_thunks.c"
    wait_code = extract_function(thunks, "shadow_lookup")
    wait_code += "".join(extract_function(tasks, name) for name in ("m68k_ts_find", "m68k_ts"))
    wait_code += task_code[task_code.index("void m68k_ts_main("):
                           task_code.index("static BOOL cia_wait_req(")]
    wait_code += extract_struct(tasks, "M68KWait") + extract_struct(tasks, "TimerWait")
    wait_code += "".join(extract_function(tasks, name) for name in wait_functions)
    wait_code += "".join(
        extract_function(thunks, name)
        for name in ("thunk_exec_Wait_m", "thunk_dos_Delay_m", "blit_wait_idle")
    )
    (output / "wait.inc").write_text(wait_code)

    devices = (bridge / "m68kemu_devices.c").read_text()
    (output / "timer_layout.inc").write_text(
        devices[devices.index("#define IO_MSGTYPE"):devices.index("/* m68k IOAudio")])
    # Keep the request helpers in source order so the console goes through
    # the real dispatch, even when it shares that dispatch with audio.device.
    device_code = devices[devices.index("#define IO_MSGTYPE"):
                          devices.index("static IPTR dev_BeginIO(")]
    device_code += devices[devices.index("IPTR m68k_OpenDevice("):
                           devices.index("void m68k_audio_cleanup(")]
    for name in ("port_targets_other", "input_reply_may_be_linked",
                 "io_disarm_reply_ports", "io_drain_bounded", "io_close_ready", "io_equal_open",
                 "io_close_open", "m68k_CloseDevice"):
        device_code += extract_function(bridge / "m68kemu_devices.c", name)
    device_code += extract_function(bridge / "m68kemu_devices.c", "io_do_request")
    device_code += devices[devices.index("IPTR m68k_DoIO("):]
    (output / "devices.inc").write_text(device_commands(bridge.parents[1]) + device_code)


def run(args, output):
    root = args.source_root.resolve()
    bridge = root / BRIDGE
    prepare(bridge, output)
    if args.prepare_only:
        print(f"Prepared child IRQ fixture in {output}")
        return 0

    moira = (args.moira_root or bridge / "Moira").resolve()
    if not (moira / "Moira/Moira.cpp").is_file():
        raise SystemExit(f"Moira source missing in {moira}. Use --moira-root to select the checkout.")

    binary = output / "test_child_irq"
    native_object = output / "test_child_irq_native.o"
    build_flags = [
        "-g", "-O0", "-I" + str(output), "-I" + str(bridge),
        "-I" + str(HERE.parent / "stubs"), "-idirafter", str(root / "compiler/include"),
    ]
    if args.sanitize:
        build_flags.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
    native_command = shlex.split(args.cc) + ["-std=c11"] + build_flags + [
        "-c", str(HERE / "test_child_irq_native.c"), "-o", str(native_object),
    ]
    subprocess.run(native_command, check=True)  # nosec B603 - developer-selected compiler argv
    command = shlex.split(args.cxx) + [
        "-std=c++20", "-isystem", str(moira),
    ] + build_flags + [
        str(HERE / "test_child_irq.cpp"), str(moira / "Moira/Moira.cpp"),
        str(moira / "Moira/MoiraDebugger.cpp"), str(native_object), "-o", str(binary),
    ]
    subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
    return subprocess.run([binary, args.suite], timeout=15).returncode  # nosec B603 - just built above


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", default=HERE.parents[4], type=Path)
    parser.add_argument("--moira-root", type=Path)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--suite", choices=("all", "child-irq", "wait-arm"), default="all")
    parser.add_argument("--prepare-only", action="store_true")
    args = parser.parse_args()
    if args.prepare_only and args.build_dir is None:
        parser.error("--prepare-only requires --build-dir")
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix="m68kemu-child-irq-") as output:
        return run(args, Path(output))


if __name__ == "__main__":
    raise SystemExit(main())
