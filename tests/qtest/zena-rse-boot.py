#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run an unmodified Zena RSE image and require execution checkpoints.

This standalone diagnostic needs gdb-multiarch and matching ELF symbols.
It records exactly which checkpoints execute; direct ELF execution does
not establish ROM boot, image authentication or provisioning success.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time


class QMP:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(5)
        self.sock.connect(str(path))
        self.stream = self.sock.makefile("rwb")
        self.receive()
        self.command("qmp_capabilities")

    def receive(self):
        line = self.stream.readline()
        if not line:
            raise RuntimeError("QMP connection closed")
        return json.loads(line)

    def command(self, name, arguments=None):
        request = {"execute": name}
        if arguments:
            request["arguments"] = arguments
        self.stream.write(json.dumps(request).encode() + b"\n")
        self.stream.flush()
        while True:
            result = self.receive()
            if "error" in result:
                raise RuntimeError(str(result["error"]))
            if "return" in result:
                return result["return"]

    def monitor(self, command):
        return self.command("human-monitor-command", {"command-line": command})

    def close(self):
        self.stream.close()
        self.sock.close()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def symbol_addresses(specifications, checkpoints):
    tables = {}
    files = {}
    for specification in specifications:
        label, filename = specification.split("=", 1)
        if label in tables:
            raise ValueError(f"duplicate symbol label: {label}")
        path = Path(filename).resolve(strict=True)
        output = subprocess.check_output(["nm", "-n", str(path)], text=True)
        tables[label] = {}
        for line in output.splitlines():
            fields = line.split()
            if len(fields) == 3 and re.fullmatch(r"[0-9a-fA-F]+", fields[0]):
                tables[label][fields[2]] = int(fields[0], 16) & ~1
        files[label] = path
    result = {}
    for checkpoint in checkpoints:
        label, symbol = checkpoint.split(":", 1)
        result[checkpoint] = tables[label][symbol]
    return result, files


def debugger_script(path, checkpoints):
    # QEMU breakpoint packets observe execution without modifying the image.
    return "\n".join([
        "set pagination off", "set confirm off", "set architecture arm",
        f"target remote {path}", "python", "import gdb, json",
        f"checkpoints = {checkpoints!r}", "seen = set()",
        "class Checkpoint(gdb.Breakpoint):",
        "    def __init__(self, name, address):",
        "        super().__init__('*0x%x' % address, internal=True)",
        "        self.name = name",
        "    def stop(self):",
        "        seen.add(self.name)",
        "        self.enabled = False",
        "        print('RSE_CHECKPOINT ' + json.dumps(self.name), flush=True)",
        "        return len(seen) == len(checkpoints)",
        "for name, address in checkpoints.items():",
        "    Checkpoint(name, address)", "end", "continue",
        "disconnect", "quit", "",
    ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--boot-mode", choices=("runtime", "rom"), required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--init-svtor", type=lambda x: int(x, 0))
    parser.add_argument("--flash", type=Path)
    parser.add_argument("--otp", type=Path)
    parser.add_argument("--otp-output", type=Path)
    parser.add_argument("--provisioning", type=Path)
    parser.add_argument("--retained", type=Path,
                        help="BL2 handoff at 0x3107f800 for direct TF-M entry")
    parser.add_argument("--settle-time", type=float, default=1.0,
                        help="run after checkpoints to observe startup faults")
    parser.add_argument("--symbols", action="append", required=True,
                        metavar="LABEL=ELF")
    parser.add_argument("--expect-symbol", action="append", required=True,
                        metavar="LABEL:SYMBOL")
    parser.add_argument("--expect-uart", action="append", default=[])
    parser.add_argument("--console", action="store_true",
                        help="also stream guest UART output to stdout")
    parser.add_argument("--qemu-arg", action="append", default=[],
                        help="additional QEMU argument; use --qemu-arg=-option")
    parser.add_argument("--gdb", default="gdb-multiarch")
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.settle_time < 0 or args.settle_time > 60:
        parser.error("--settle-time must be between 0 and 60 seconds")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        checkpoints, symbol_files = symbol_addresses(args.symbols,
                                                     args.expect_symbol)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as exc:
        parser.error(f"cannot resolve checkpoint: {exc}")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if (output / "result.json").exists():
        parser.error("output already contains a result; use a new directory")
    qemu = args.qemu.resolve(strict=True)
    image = args.image.resolve(strict=True)
    machine = f"zena-css-rse,boot-mode={args.boot_mode}"
    if args.init_svtor is not None:
        machine += f",init-svtor={args.init_svtor:#x}"
    extra_images = []
    for name, option in [("flash", "flash-image"), ("otp", "otp-image")]:
        value = getattr(args, name)
        if value:
            value = value.resolve(strict=True)
            extra_images.append(value)
            machine += f",{option}={str(value).replace(',', ',,')}"
    if args.otp_output:
        machine += f",otp-output={str(args.otp_output.resolve()).replace(',', ',,')}"
    for value, address in [(args.provisioning, 0x31060000),
                           (args.retained, 0x3107f800)]:
        if value:
            value = value.resolve(strict=True)
            extra_images.append(value)
            args.qemu_arg.extend(["-device", "loader,file=" +
                                  str(value).replace(",", ",,") +
                                  f",addr={address:#x},force-raw=on"])
    result = {"status": "ERROR", "boot_mode": args.boot_mode,
              "checkpoints": {name: hex(addr) for name, addr in checkpoints.items()},
              "sha256": {str(p): digest(p) for p in
                         [qemu, image, *symbol_files.values(), *extra_images]}}
    process = None
    qmp = None
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="zena-rse-") as temporary:
        temporary = Path(temporary)
        qmp_path, gdb_path = temporary / "qmp", temporary / "gdb"
        if args.console:
            uart_log = str(output / "uart.log").replace(",", ",,")
            serial = ["-chardev", "stdio,id=rse-uart,signal=off,logfile=" +
                      uart_log, "-serial", "chardev:rse-uart"]
        else:
            serial = ["-serial", f"file:{output / 'uart.log'}"]
        command = [str(qemu), "-M", machine, "-accel", "tcg", "-S",
                   "-kernel" if args.boot_mode == "runtime" else "-bios",
                   str(image), "-display", "none", "-monitor", "none",
                   *serial, "-qmp",
                   f"unix:{qmp_path},server=on,wait=off", "-gdb",
                   f"unix:{gdb_path},server=on,wait=off",
                   "-d", "guest_errors,unimp", "-D", str(output / "guest.log"),
                   *args.qemu_arg]
        result["command"] = command
        script = output / "checkpoints.gdb"
        script.write_text(debugger_script(gdb_path, checkpoints))
        try:
            with (output / "qemu.log").open("wb") as log:
                process = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                           stdout=None if args.console else log,
                                           stderr=log)
                deadline = time.monotonic() + min(args.timeout, 10)
                while not qmp_path.exists() or not gdb_path.exists():
                    if process.poll() is not None:
                        raise RuntimeError(f"QEMU exited: {process.returncode}")
                    if time.monotonic() >= deadline:
                        raise TimeoutError("QEMU debug sockets did not appear")
                    time.sleep(0.02)
                qmp = QMP(qmp_path)
                timed_out = False
                with (output / "gdb.log").open("wb") as debugger_log:
                    try:
                        debugger = subprocess.run(
                            [args.gdb, "-q", "-nx", "-batch", "-x", str(script)],
                            stdout=debugger_log, stderr=subprocess.STDOUT,
                            timeout=args.timeout, check=False)
                        result["gdb_returncode"] = debugger.returncode
                    except subprocess.TimeoutExpired:
                        timed_out = True
                        result["gdb_returncode"] = None
                result["timeout"] = timed_out
                if (not timed_out and result["gdb_returncode"] == 0 and
                        args.settle_time > 0):
                    qmp.command("cont")
                    time.sleep(args.settle_time)
                result["settle_time"] = args.settle_time
                qmp.command("stop")
                result["qmp_status"] = qmp.command("query-status")
                result["lifecycle"] = {
                    key: qmp.command("qom-get", {"path": "/machine/bootctrl",
                                                 "property": key})
                    for key in ("lifecycle-state", "cm-keys-committed",
                                "dm-keys-committed")}

                result["registers"] = qmp.monitor("info registers")
                # GDB accesses the CPU's security bank; HMP xp uses the
                # system address space and can silently read the NS SCB.
                inspect = subprocess.run(
                    [args.gdb, "-q", "-nx", "-batch",
                     "-ex", "set architecture arm",
                     "-ex", f"target remote {gdb_path}",
                     "-ex", "python import gdb,json; "
                     "m=gdb.selected_inferior(); "
                     "r={k:int.from_bytes(m.read_memory(a,4),'little') "
                     "for k,a in [('cfsr',0xe000ed28),('hfsr',0xe000ed2c),"
                     "('sfsr',0xe000ede4),('bfar',0xe000ed38)]}; "
                     "print('RSE_FAULT '+json.dumps(r))",
                     "-ex", "disconnect"],
                    capture_output=True, text=True, timeout=5, check=False)
                (output / "faults.gdb.log").write_text(
                    inspect.stdout + inspect.stderr)
                faults = re.search(r"RSE_FAULT (\{[^\n]+\})", inspect.stdout)
                if inspect.returncode or not faults:
                    raise RuntimeError("cannot inspect CPU-bank fault registers")
                result["fault_status"] = json.loads(faults.group(1))
                result["fault_bank"] = "current CPU security state via GDB"
                gdb_log = (output / "gdb.log").read_text(errors="replace")
                seen = [json.loads(x) for x in
                        re.findall(r"RSE_CHECKPOINT (\"[^\n]+\")", gdb_log)]
                uart = (output / "uart.log").read_text(errors="replace")
                result["reached"] = seen
                result["missing"] = sorted(set(checkpoints) - set(seen))
                result["missing_uart"] = [x for x in args.expect_uart if x not in uart]
                result["status"] = "PASS" if (
                    not result["missing"] and not result["missing_uart"]
                    and not any(result["fault_status"][k]
                                for k in ("cfsr", "hfsr", "sfsr"))
                    and result["gdb_returncode"] == 0) else "FAIL"
        except (OSError, RuntimeError, TimeoutError) as exc:
            result["error"] = str(exc)
        finally:
            if qmp is not None:
                try:
                    qmp.command("quit")
                except (OSError, RuntimeError):
                    pass
                try:
                    qmp.close()
                except OSError:
                    pass
            if process is not None:
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                result["qemu_returncode"] = process.returncode
    result["elapsed_seconds"] = round(time.monotonic() - started, 3)
    (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{result['status']}: {output / 'result.json'}")
    return int(result["status"] != "PASS")


if __name__ == "__main__":
    raise SystemExit(main())
