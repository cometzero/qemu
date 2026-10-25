#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run reproducible Zena MMIO observations on caller-owned FVP or QEMU.

Iris requires a halted, isolated FVP; this script neither boots nor resets it.
It reports bus errors explicitly, and its CMN exercise restores modified state.
Use the same --mode on both backends to compare the returned payloads.
"""

import argparse
import collections
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


TARGETS = {
    "ap": "component.RD_ASD.css.app00.cluster.cpu0",
    "si": "component.RD_ASD.css.smb.si.cluster0.cpu0",
    "rse": "component.RD_ASD.css.smb.rseil.rse.cpu",
}
MACHINES = {"ap": "zena-css", "si": "zena-css-si", "rse": "zena-css-rse"}
CMN_BASE = 0x100000000


class IrisBackend:
    def __init__(self, sdk, port, domain="ap"):
        sys.path.insert(0, str(sdk))
        sys.dont_write_bytecode = True
        from iris.debug.Model import NewNetworkModel
        self.model = NewNetworkModel(host="localhost", port=port,
                                     synchronous=True)
        if self.model.is_running:
            self.close()
            raise RuntimeError("The caller-owned FVP must be halted")
        self.target = self.model.get_target(TARGETS[domain])

    def read(self, address, size=4, nonsecure=False):
        space = ("Physical Memory (Non Secure)" if nonsecure else
                 "Physical Memory (Secure)")
        return int.from_bytes(self.target.read_memory(
            address, memory_space=space, size=size,
            count=1, do_side_effects=True), "little")

    def write(self, address, value, size=4, nonsecure=False):
        space = ("Physical Memory (Non Secure)" if nonsecure else
                 "Physical Memory (Secure)")
        self.target.write_memory(
            address, bytearray(value.to_bytes(size, "little")),
            memory_space=space, size=size, count=1,
            do_side_effects=True)

    def close(self):
        self.model.release()

    def advance(self):
        # Drain peripheral events without letting firmware change the buffer.
        states = [(cpu, cpu.get_execution_state())
                  for cpu in self.model.get_cpus()]
        try:
            for cpu, enabled in states:
                if enabled:
                    cpu.set_execution_state(False)
            self.model.client.irisCall().simulationTime_run(instId=1)
            time.sleep(0.01)
        finally:
            if self.model.is_running:
                self.model.client.irisCall().simulationTime_stop(instId=1)
            deadline = time.monotonic() + 10
            while self.model.is_running:
                if time.monotonic() > deadline:
                    raise TimeoutError("FVP did not halt after queue exercise")
                time.sleep(0.001)
            for cpu, enabled in states:
                if enabled:
                    cpu.set_execution_state(True)


class QtestBackend:
    def __init__(self, binary, domain="ap"):
        self.directory = tempfile.TemporaryDirectory(prefix="zena-probe-")
        path = Path(self.directory.name) / "qtest.sock"
        command = [str(binary), "-M", MACHINES[domain], "-nodefaults",
                   "-display", "none", "-accel", "qtest", "-qtest",
                   f"unix:{path},server=on,wait=off"]
        if domain == "ap":
            command += ["-smp", "4"]
        self.log = (Path(self.directory.name) / "qemu.log").open("w+")
        self.process = subprocess.Popen(command, stdout=self.log,
                                        stderr=subprocess.STDOUT)
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        deadline = time.monotonic() + 10
        while True:
            try:
                self.socket.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if self.process.poll() is not None or time.monotonic() > deadline:
                    self.log.seek(0)
                    detail = self.log.read()
                    self.close()
                    raise RuntimeError(f"QEMU qtest did not start: {detail}")
                time.sleep(0.01)
        self.stream = self.socket.makefile("rwb", buffering=0)

    def command(self, command):
        self.stream.write((command + "\n").encode())
        while True:
            answer = self.stream.readline().decode().strip()
            if answer.startswith("IRQ "):
                continue
            if not answer.startswith("OK"):
                raise RuntimeError(f"qtest {command}: {answer}")
            return answer.split()[1:]

    def read(self, address, size=4, nonsecure=False):
        # qtest uses unspecified attributes; this is not a security test.
        suffix = {1: "b", 2: "w", 4: "l", 8: "q"}[size]
        return int(self.command(f"read{suffix} {address:#x}")[0], 0)

    def write(self, address, value, size=4, nonsecure=False):
        suffix = {1: "b", 2: "w", 4: "l", 8: "q"}[size]
        self.command(f"write{suffix} {address:#x} {value:#x}")

    def advance(self):
        self.command("clock_step 10000")

    def close(self):
        if hasattr(self, "stream"):
            self.stream.close()
        self.socket.close()
        if self.process.poll() is None:
            self.process.terminate()
            self.process.wait(timeout=10)
        self.log.close()
        self.directory.cleanup()


def safe_read(backend, address, size=4):
    try:
        return hex(backend.read(address, size))
    except (ValueError, RuntimeError) as error:
        return {"error": str(error)}


def cmn_snapshot(backend):
    pending = collections.deque([0])
    seen = set()
    nodes = []
    while pending:
        offset = pending.popleft()
        if offset in seen:
            continue
        if offset & 0xffff or offset >= 1 << 30 or len(seen) >= 1024:
            raise RuntimeError("Invalid CMN discovery tree")
        seen.add(offset)
        base = CMN_BASE + offset
        info = backend.read(base, 8)
        child_info = backend.read(base + 0x80, 8)
        count = child_info & 0xffff
        first = (child_info >> 16) & 0xffff
        if count > 256 or first + count * 8 > 0x10000:
            raise RuntimeError("Invalid CMN child table")
        children = [backend.read(base + first + n * 8, 8)
                    for n in range(count)]
        pending.extend(ptr & 0x3fffffff for ptr in children if not ptr & 1 << 31)
        nodes.append({"offset": hex(offset), "node_info": hex(info),
                      "child_info": hex(child_info),
                      "children": list(map(hex, children)),
                      "regs": {hex(r): safe_read(backend, base + r, 8)
                               for r in (8, 16, 24, 32, 0x900, 0x908)}})
    return {"nodes": nodes,
            "types": dict(collections.Counter(
                hex(int(n["node_info"], 16) & 0xffff) for n in nodes))}


def cmn_exercise(backend):
    base = CMN_BASE + 0x24a0000  # RN-F 72's RN SAM, custom-mesh topology.
    result = {}
    for reg in (0xc00, 0xcc0, 0xd80, 0x20f8, 0x24f8, 0x2100, 0x2500,
                0x980, 0x988, 0x1100):
        before = backend.read(base + reg, 8)
        try:
            backend.write(base + reg, 0xffffffffffffffff, 8)
            ones = backend.read(base + reg, 8)
        finally:
            backend.write(base + reg, before, 8)
        result[hex(reg)] = {"before": hex(before), "ones": hex(ones),
                            "restored": hex(backend.read(base + reg, 8))}
    return result


def device_snapshot(backend, domain):
    result = {}
    if domain in ("ap", "si"):
        base, stride, rd = ((0x20000000, 0x800000, 0x80000) if domain == "ap"
                            else (0x30000000, 0x100000, 0x40000))
        result["gic"] = [
            {hex(r): safe_read(backend, base + view * stride + r,
                               8 if r == 0xf000 else 4)
             for r in (0, 4, 8, 0xf000, rd + 8, rd + 0x24, rd + 0x2c,
                       rd + 0x1f000, rd + 0x1f004)} for view in range(4)]
    if domain == "ap":
        result["smmu"] = {
            hex(r): safe_read(backend, 0x1c0000000 + r)
            for r in (0, 4, 8, 12, 16, 20, 0x20, 0x24, 0x28, 0x2c,
                      0x44, 0x80, 0x90, 0x94, 0x98, 0x9c)}
    if domain in ("si", "rse"):
        base = 0x08000000 if domain == "si" else 0x50002000
        result["dma"] = {hex(r): safe_read(backend, base + r)
                         for r in (0xfb0, 0xfb4, 0xfb8, 0xfc8, 0xfcc,
                                   0x10f8, 0x10fc)}
    if domain == "si":
        result["fmu"] = {
            hex(base): [{"FR": safe_read(backend, base + n * 64),
                         "IMPDEF": safe_read(backend, base + 0x8000 + n * 8)}
                        for n in range(384)]
            for base in range(0x2a510000, 0x2a560000, 0x10000)}
    if domain == "rse":
        result["mhu"] = {
            hex(base): {hex(r): safe_read(backend, base + r)
                        for r in (0x10, 0x30, 0x40, 0xfc8)}
            for base in (0x50160000, 0x50170000)}
    return result


def smmu_cmdq_exercise(backend):
    """Submit an illegal command, then recover with a valid CMD_SYNC."""
    base, queue = 0x1c0000000, 0x90000000
    registers = ((0x20, 4), (0x50, 4), (0x90, 8), (0x98, 4), (0x9c, 4))
    saved = [(reg, size, backend.read(base + reg, size))
             for reg, size in registers]
    if saved[0][2] or backend.read(base + 0x60) != backend.read(base + 0x64):
        raise RuntimeError("SMMU must be disabled and have no pending GERROR")
    # This is the Non-secure command queue, regardless of the MMIO accessor.
    original = [backend.read(queue + n * 8, 8, nonsecure=True)
                for n in range(2)]
    result = {}
    try:
        backend.write(queue, 0xff, 8, nonsecure=True)
        backend.write(queue + 8, 0, 8, nonsecure=True)
        backend.write(base + 0x90, queue | 4, 8)
        backend.write(base + 0x9c, 0)
        backend.write(base + 0x98, 0)
        backend.write(base + 0x50, 1)
        backend.write(base + 0x20, 8)
        backend.write(base + 0x98, 1)
        for _ in range(100):
            backend.advance()
            if backend.read(base + 0x60) ^ backend.read(base + 0x64):
                break
        result["illegal"] = {
            "cr0ack": backend.read(base + 0x24),
            "cmdq_cons": backend.read(base + 0x9c),
            "gerror_pending": backend.read(base + 0x60) ^
                              backend.read(base + 0x64)}
        backend.write(queue, 0x46, 8, nonsecure=True)
        backend.write(base + 0x64, backend.read(base + 0x60))
        for _ in range(100):
            backend.advance()
            if backend.read(base + 0x9c) & 0xfffff == 1:
                break
        consumer = backend.read(base + 0x9c)
        result["recovered"] = {
            "cmdq_cons": consumer,
            # ERR is UNKNOWN once GERROR.CMDQ_ERR is inactive (IHI 0070).
            "cmdq_read_index": consumer & 0xfffff,
            "gerror_pending": backend.read(base + 0x60) ^
                              backend.read(base + 0x64)}
    finally:
        backend.write(base + 0x20, 0)
        backend.write(base + 0x64, backend.read(base + 0x60))
        # Restore BASE before queue indices, as required on initialization.
        for reg, size, value in saved:
            backend.write(base + reg, value, size)
        for n, value in enumerate(original):
            backend.write(queue + n * 8, value, 8, nonsecure=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=("iris", "qtest"), required=True)
    parser.add_argument("--iris-python", type=Path)
    parser.add_argument("--port", type=int)
    parser.add_argument("--qemu", type=Path)
    parser.add_argument("--domain", choices=TARGETS, default="ap")
    parser.add_argument("--mode", choices=("cmn", "cmn-exercise", "devices",
                                           "smmu-cmdq"),
                        default="cmn")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.mode != "devices" and args.domain != "ap":
        parser.error("This probe requires the AP domain")
    if args.backend == "iris":
        if not args.iris_python or not args.port:
            parser.error("Iris requires --iris-python and --port")
        backend = IrisBackend(args.iris_python, args.port, args.domain)
    else:
        if not args.qemu:
            parser.error("qtest requires --qemu")
        backend = QtestBackend(args.qemu.resolve(), args.domain)
    try:
        if args.mode == "cmn":
            payload = cmn_snapshot(backend)
        elif args.mode == "cmn-exercise":
            payload = cmn_exercise(backend)
        elif args.mode == "smmu-cmdq":
            payload = smmu_cmdq_exercise(backend)
        else:
            payload = device_snapshot(backend, args.domain)
        args.output.write_text(json.dumps(payload, indent=2) + "\n")
    finally:
        backend.close()


if __name__ == "__main__":
    main()
