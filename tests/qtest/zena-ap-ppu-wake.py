# SPDX-License-Identifier: GPL-2.0-or-later
"""Local Zena AP PPU experiment using TCG WFI and GIC-720AE wake_request.

Run from the workspace with an existing Zena QEMU and AArch64 GNU toolchain:
  python3 qemu/tests/qtest/zena-ap-ppu-wake.py --qemu <binary> --output <new-dir>

The separate idle RSE ROM only keeps unrelated firmware quiescent. AP code is
loaded into RAM and first released through CUB/RVBAR. No original firmware,
CPU GPIO injection, test-only device properties, or wall-clock timing claims.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

KEY = 0x141050060
CLUSTER = 0x141030000
CORE = 0x141080000
RVBAR = 0x142000100
RESULT = 0x80004000
GICD = 0x20000000
GICR = 0x20080000
CLUSTER_CASES = ("auto-cluster", "auto-last-core", "auto-cluster-lock",
                 "auto-core-lock", "auto-pwrdn", "auto-memret",
                 "auto-ordinary-wfi")


class VM:
    def __init__(self, qemu, binary, output, directory, trace=False, extra_args=(),
                 smp=10):
        self.directory = directory
        self.output = output
        self.binary = binary
        self.observations = []
        self.log = (output / "qemu.log").open("w")
        # A valid Cortex-M idle ROM keeps the unrelated RSE quiescent.
        rom = directory / "rom"
        vectors = [0x31080000] + [0x11000101] * 63
        rom.write_bytes(b"".join(value.to_bytes(4, "little") for value in vectors)
                        + bytes.fromhex("73b630bffee7"))
        (directory / "flash").write_bytes(bytes(8))
        command = [str(qemu), "-M", f"zena-css-full,boot-mode=rse-rom,rse-flash={directory}/flash",
                   "-smp", str(smp), "-bios", str(rom), "-nodefaults",
                   "-accel", "tcg,thread=single", "-S", "-display", "none",
                   "-monitor", "none", "-qtest", f"unix:{directory}/qtest,server=on,wait=off",
                   "-qmp", f"unix:{directory}/qmp,server=on,wait=off"]
        command += list(extra_args)
        if trace:
            command += ["-trace", f"enable=zena_ap_ppu*,file={output}/ppu.trace"]
        (output / "command.json").write_text(json.dumps(command, indent=2) + "\n")
        self.process = subprocess.Popen(command, stdout=self.log, stderr=self.log)
        self.sockets = []
        self.streams = []

    def start(self):
        directory = self.directory
        deadline = time.monotonic() + 30
        for name in ("qtest", "qmp"):
            sock = socket.socket(socket.AF_UNIX)
            sock.settimeout(30)
            self.sockets.append(sock)
            while True:
                try:
                    sock.connect(str(directory / name))
                    break
                except (FileNotFoundError, ConnectionRefusedError):
                    assert self.process.poll() is None, "QEMU exited during startup"
                    assert time.monotonic() < deadline, "QEMU socket startup timed out"
                    time.sleep(0.02)
            self.streams.append(sock.makefile("rwb", buffering=0))
        self.qt, self.qmp = self.streams
        assert "QMP" in json.loads(self.qmp.readline())
        self.command("qmp_capabilities")
        self.configure()

    def configure(self):
        payload = self.binary.read_bytes()
        self.request(f"write 0x80000000 {len(payload)} 0x{payload.hex()}")
        self.request(f"memset {RESULT:#x} 512 0")
        # Management assigns SPI64 and redistributor0 to view1. QTest accesses
        # use the secure management aperture for Group0 register programming;
        # only the independent view1 group enable is written through view1.
        for addr, value in ((0x20000000, 0x30), (0x2008002c, 1),
                            (0x2000f610, 0x55555555), (0x20080024, 0),
                            (GICR + 0x14, 0), (0x20800000, 0x31),
                            (0x20000000, 0x37), (GICD + 0x88, 0),
                            (GICD + 0x440, 0x80808080),
                            (GICD + 0x108, 1)):
            self.write(addr, value)
        self.request(f"writeq {GICD + 0x6200:#x} 0")
        assert self.read(GICD + 0x108) & 1, "SPI64 enable failed"
        self.write(RVBAR, 0x80000000)
        self.power(CLUSTER, 0x70008)
        self.power(CORE, 8)

    def request(self, text):
        self.qt.write((text + "\n").encode())
        reply = self.qt.readline().decode().strip()
        assert reply.startswith("OK"), (text, reply)
        return reply.split()[1:]

    def batch(self, commands):
        # One bounded socket write is processed by qtest_process_inbuf under
        # the BQL, before a kicked CPU can execute its asynchronous work.
        payload = ("\n".join(commands) + "\n").encode()
        assert len(payload) < 1024, "Batch exceeds qtest's input buffer"
        self.qt.write(payload)
        replies = []
        for command in commands:
            reply = self.qt.readline().decode().strip()
            assert reply.startswith("OK"), (command, reply)
            replies.append(reply.split()[1:])
        self.observations.append({"batch": commands, "replies": replies})
        return replies

    def command(self, name):
        self.qmp.write((json.dumps({"execute": name}) + "\n").encode())
        while True:
            reply = json.loads(self.qmp.readline())
            if "event" not in reply:
                assert "return" in reply, reply
                return reply["return"]

    def read(self, addr):
        return int(self.request(f"readl {addr:#x}")[0], 0)

    def write(self, addr, value):
        self.request(f"writel {addr:#x} {value:#x}")

    def power(self, addr, value):
        self.write(KEY, 0xba)
        self.write(addr, value)

    def irq(self, level):
        self.request(f"set_irq_in /machine/ap/gic unnamed-gpio-in 32 {level}")
        if not level:
            self.write(GICD + 0x288, 1)

    def wait(self, addr, expected, mask=0xffffffff):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            actual = self.read(addr)
            if actual & mask == expected:
                self.observations.append({"address": hex(addr),
                                          "expected": hex(expected),
                                          "mask": hex(mask),
                                          "observed": hex(actual)})
                return actual
            assert self.process.poll() is None, "QEMU exited during guest execution"
            time.sleep(0.01)
        raise AssertionError(f"{addr:#x}: expected {expected:#x}/{mask:#x}, got {actual:#x}")

    def still_off(self, locked=False, count=1):
        # A bounded run interval also lets queued CPU work execute.
        time.sleep(0.05)
        assert self.read(CORE + 8) & 0x100f == (0x1000 if locked else 0)
        assert self.read(RESULT) == count
        assert self.read(CORE + 0x100008) == 0, "Wake leaked into core1"

    def woke(self, count, pending=True):
        self.wait(RESULT + 4, count)
        assert self.read(CORE + 8) & 0xf == 8
        self.wait(RESULT + 16, 64 if pending else 1023)
        assert self.read(RESULT + 28) & 6 == 6, "WAKER reset with the CPU"
        assert self.read(RESULT + 32) == 0, "CPU interface was not reset"
        assert self.read(GICR + 0x14) & 6 == 0, "Wake handshake did not finish"
        assert self.read(RESULT + 20) == 0, "Power-down WFI returned without reset"
        assert self.read(CORE + 0x100008) == 0, "Wake leaked into core1"

    def close(self):
        try:
            if self.process.poll() is None and len(self.streams) == 2:
                try:
                    self.command("quit")
                    self.process.wait(timeout=5)
                except (OSError, ValueError, subprocess.TimeoutExpired):
                    pass
        finally:
            if self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=5)
            for stream in self.streams:
                stream.close()
            for sock in self.sockets:
                sock.close()
            self.log.close()


def check_cluster(vm, case):
    if case in ("auto-pwrdn", "auto-memret"):
        vm.still_off()
        vm.wait(CLUSTER + 8, 8, 0xf)
        # Advice gates automatic OFF, but must not block explicit static OFF.
        vm.power(CLUSTER, 0x70000)
        vm.wait(CLUSTER + 8, 0, 0xf)
        vm.irq(1)
        vm.still_off()
        vm.power(CLUSTER, 0x70008)
        vm.woke(2)
        vm.irq(0)
        vm.write(RESULT + 44, 0)
        vm.power(CLUSTER, 0x01000100)
        vm.write(RESULT + 8, 1)
        vm.wait(CORE + 8, 0, 0xf)
        vm.wait(CLUSTER + 8, 0, 0xf)
        vm.irq(1)
        vm.woke(3)
        return
    if case == "auto-last-core":
        assert vm.read(CLUSTER + 8) & 0xf == 8
        assert vm.read(CORE + 0x100008) & 0xf == 8
        vm.write(RESULT + 0x108, 1)
        vm.wait(CORE + 0x100008, 0, 0xf)
    vm.wait(CLUSTER + 8, 0, 0xf)
    vm.irq(1)
    if case == "auto-cluster-lock":
        vm.still_off()
        assert vm.read(CLUSTER + 8) & 0x100f == 0x1000
        vm.power(CLUSTER + 0x1c, 1)
    elif case == "auto-core-lock":
        vm.still_off(locked=True)
        assert vm.read(CLUSTER + 8) & 0xf == 0
        vm.power(CORE + 0x1c, 1)
    vm.woke(2)
    vm.wait(CLUSTER + 8, 8, 0xf)
    assert vm.read(RESULT + 0x114) == 0, "Secondary powerdown WFI returned"
    if case == "auto-cluster":
        vm.irq(0)
        vm.write(RESULT + 8, 1)
        vm.wait(CORE + 8, 0, 0xf)
        vm.wait(CLUSTER + 8, 0, 0xf)
        vm.still_off(count=2)
        vm.irq(1)
        vm.woke(3)


def check(vm, case):
    policy = {"dynamic": 0x100, "static": 0, "locked": 0x1100,
              "unlock-idle": 0x1100, "cluster-off": 0x100,
              "pending-before-off": 0x100, "reset-latched": 0x1100,
              "masked-sources": 0x100, "static-overrides-wake": 0x100,
              "core-first-on": 0x100}
    policy.update({name: 0x100 for name in CLUSTER_CASES})
    policy["auto-core-lock"] = 0x1100
    policy = policy[case]
    vm.power(CORE, policy)
    vm.power(CORE + 0x40, 0x30000)
    vm.command("cont")
    vm.wait(RESULT + 4, 1)
    # Prove the same SPI reaches the live CPU interface before power down.
    vm.irq(1)
    vm.wait(RESULT + 24, 64)
    vm.irq(0)
    vm.wait(RESULT + 24, 1023)
    if case in CLUSTER_CASES:
        vm.power(CLUSTER, 0x01001100 if case == "auto-cluster-lock" else 0x01000100)
        if case == "auto-last-core":
            vm.write(RVBAR + 8, 0x80001000)
            vm.power(CORE + 0x100000, 8)
            vm.wait(RESULT + 0x104, 1)
            vm.power(CORE + 0x100000, 0)
        elif case in ("auto-pwrdn", "auto-memret"):
            vm.write(RESULT + 44, 1 if case == "auto-pwrdn" else 2)
        elif case == "auto-ordinary-wfi":
            vm.write(RESULT + 8, 2)
            vm.wait(RESULT + 48, 1)
            time.sleep(0.05)
            assert vm.read(CORE + 8) & 0xf == 8
            assert vm.read(CLUSTER + 8) & 0xf == 8
            assert vm.read(RESULT) == 1
            assert vm.read(RESULT + 52) == 0
            vm.irq(1)
            vm.wait(RESULT + 52, 1)
            assert vm.read(RESULT) == 1, "Ordinary WFI caused a reset"
            vm.irq(0)
            vm.wait(RESULT + 24, 1023)
    if case == "pending-before-off":
        # A targeted pending interrupt may latch wake_request during the sleep
        # handshake. It must not prevent the core completing powerdown.
        vm.irq(1)
        vm.write(RESULT + 8, 1)
        vm.woke(2)
        assert vm.read(RESULT + 36) & 6 == 6
        assert vm.read(RESULT + 40) == 0
        return
    vm.write(RESULT + 8, 1)
    vm.wait(CORE + 8, 0, 0xf)
    assert vm.read(RESULT + 36) & 6 == 6, "Guest did not request GIC sleep"
    assert vm.read(RESULT + 40) == 0, "Guest left ICC Group0 enabled"
    if case in CLUSTER_CASES:
        check_cluster(vm, case)
        return
    if case == "core-first-on":
        vm.still_off()
        vm.power(CLUSTER, 0x70000)
        vm.power(CORE, 8)
        vm.irq(1)
        vm.still_off()
        assert vm.read(CORE) == 8, "Deferred core ON request was discarded"
        vm.power(CLUSTER, 0x70008)
        vm.woke(2)
        return
    if case == "static-overrides-wake":
        vm.still_off()
        # Stop guest execution, not queued CPU work. The batch, rather than
        # QMP stop, orders both MMIO requests ahead of the queued ON work.
        vm.command("stop")
        replies = vm.batch([
            "set_irq_in /machine/ap/gic unnamed-gpio-in 32 1",
            f"writel {KEY:#x} 0xba",
            f"writel {CORE:#x} 0",
            f"readl {CORE:#x}",
            f"readl {CORE + 8:#x}",
            f"readl {RESULT:#x}",
        ])
        assert int(replies[3][0], 0) == 0, "Latest static policy was lost"
        assert int(replies[5][0], 0) == 1, "Guest ran while stopped"
        vm.command("cont")
        vm.still_off()
        vm.power(CORE, 8)
        vm.woke(2)
        return
    if case == "unlock-idle":
        vm.power(CORE + 0x1c, 1)
        vm.still_off()
        assert vm.read(CORE + 8) == 0x100
        vm.power(CORE, policy)
        vm.still_off(locked=True)
    if case == "cluster-off":
        vm.power(CLUSTER, 0x70000)
    vm.power(CORE + 0x38, 0x7ff3f)
    if case == "masked-sources":
        vm.write(GICD + 0x188, 1)
        assert vm.read(GICD + 0x108) & 1 == 0
        vm.irq(1)
        assert vm.read(GICD + 0x208) & 1
        vm.still_off()
        assert vm.read(CORE + 0x10) == 0, "Disabled SPI generated wake"
        vm.write(0x20800000, 0x30)
        vm.write(GICD + 0x108, 1)
        assert vm.read(GICD + 0x108) & 1
        vm.still_off()
        assert vm.read(CORE + 0x10) == 0, "Disabled view generated wake"
        vm.write(0x20800000, 0x31)
        vm.woke(2)
        return
    vm.irq(1)
    if case == "reset-latched":
        vm.still_off(locked=True)
        vm.irq(0)
        assert vm.read(GICD + 0x208) & 1 == 0
        assert vm.read(CORE + 0x10) & 0x100
        vm.command("stop")
        vm.command("system_reset")
        vm.wait(CORE, 0)
        vm.wait(CORE + 8, 0)
        vm.wait(CORE + 0x10, 0)
        vm.wait(CORE + 0x38, 0)
        vm.wait(CLUSTER + 8, 0)
        vm.wait(RVBAR, 0)
        vm.irq(0)
        vm.configure()
        vm.power(CORE, 0x100)
        vm.command("cont")
        vm.wait(RESULT + 4, 1)
        vm.wait(RESULT + 24, 1023)
        vm.write(RESULT + 8, 1)
        vm.wait(CORE + 8, 0, 0xf)
        vm.still_off()
        assert vm.read(CORE + 0x10) == 0, "Stale wake survived system reset"
        vm.irq(1)
        vm.woke(2)
        return
    if case in ("locked", "unlock-idle"):
        vm.still_off(locked=True)
        assert vm.read(CORE + 0x10) & 0x100
        assert vm.read(CORE + 0x38) & 0x10000
        if case == "locked":
            vm.irq(0)
            assert vm.read(GICD + 0x208) & 1 == 0
            assert vm.read(CORE + 0x10) & 0x100, "Wake request lost its latch"
        vm.power(CORE + 0x1c, 1)
    elif case == "static":
        vm.still_off()
        vm.power(CORE, 8)
    elif case == "cluster-off":
        vm.still_off()
        vm.power(CLUSTER, 0x70008)
    vm.woke(2, pending=case != "locked")
    if case == "dynamic":
        vm.irq(0)
        vm.write(RESULT + 8, 1)
        vm.wait(CORE + 8, 0, 0xf)
        vm.still_off(count=2)
        assert vm.read(CORE + 0x10) == 0, "WAKER failed to clear sticky wake"
        vm.irq(1)
        vm.woke(3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--trace", action="store_true",
                        help="Record native zena_ap_ppu trace events")
    parser.add_argument("--cc", default="aarch64-linux-gnu-gcc")
    parser.add_argument("--objcopy", default="aarch64-linux-gnu-objcopy")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).resolve().parents[1] / "tcg/aarch64/system/zena-ppu-wake.S"
    shutil.copyfile(source, output / "probe.S")
    shutil.copyfile(Path(__file__), output / "test.py")
    binary = output / "probe.bin"
    build = [args.cc, "-nostdlib", "-static", "-Wl,-Ttext=0x80000000",
             "-Wl,--build-id=none", str(output / "probe.S"), "-o", str(output / "probe.elf")]
    objcopy = [args.objcopy, "-O", "binary", str(output / "probe.elf"), str(binary)]
    with (output / "build.log").open("w") as log:
        for command in (build, objcopy):
            subprocess.run(command, check=True, stdout=log, stderr=log, timeout=30)
    qemu = args.qemu.resolve()
    result = {"passed": False, "qemu_sha256": hashlib.sha256(qemu.read_bytes()).hexdigest(),
              "source_sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
              "test_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              "build": [build, objcopy], "cases": [],
              "scope": ("Real AP WFI/RVBAR and GIC-720AE sticky wake_request from "
                        "targeted Group0 SPI64; no 1-of-N routing, other "
                        "interrupt classes or physical power/timing proof")}
    try:
        for case in ("dynamic", "static", "locked", "unlock-idle",
                     "cluster-off", "pending-before-off", "reset-latched",
                     "masked-sources", "static-overrides-wake",
                     *CLUSTER_CASES, "core-first-on"):
            directory = output / case
            directory.mkdir()
            with tempfile.TemporaryDirectory(prefix="zena-ppu-") as tmp:
                vm = VM(qemu, binary, directory, Path(tmp), args.trace)
                try:
                    vm.start()
                    check(vm, case)
                    result["cases"].append({"case": case, "status": "PASS",
                                            "observations": vm.observations})
                except Exception as error:
                    result["cases"].append({"case": case, "status": "FAIL",
                                            "error": str(error),
                                            "observations": vm.observations})
                    if len(vm.streams) == 2 and vm.process.poll() is None:
                        snapshot = {hex(addr): vm.read(addr) for addr in (
                            CORE, CORE + 8, CORE + 0x10, CORE + 0x38,
                            GICD, GICD + 0x88, GICD + 0x108, GICD + 0x208,
                            GICR + 0x14, 0x20080024, 0x2008002c, 0x2000f610,
                            RESULT, RESULT + 4, RESULT + 16, RESULT + 20,
                            RESULT + 24, RESULT + 28, RESULT + 32,
                            RESULT + 36, RESULT + 40)}
                        (directory / "failure-registers.json").write_text(
                            json.dumps(snapshot, indent=2) + "\n")
                    raise
                finally:
                    vm.close()
        result["passed"] = True
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("AP_PPU_WAKE_PASS")


if __name__ == "__main__":
    main()
