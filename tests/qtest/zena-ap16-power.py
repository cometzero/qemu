# SPDX-License-Identifier: GPL-2.0-or-later
"""Local AP16 EL3 power-down/reset experiment; not an OS power-policy test."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

spec = importlib.util.spec_from_file_location(
    "ppu_wake", Path(__file__).with_name("zena-ap-ppu-wake.py"))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
RESULT = base.RESULT
ITS = 0x20840000
VALID = 1 << 63


def core(i):
    return base.CORE + (i // 4) * 0x4000000 + (i % 4) * 0x100000


def cluster(c):
    return base.CLUSTER + c * 0x4000000


def rd(i):
    return base.GICR + i * 0x40000


def record(i):
    return RESULT + i * 0x100


class VM(base.VM):
    def qword(self, addr, value):
        self.request(f"writeq {addr:#x} {value:#x}")

    def power(self, addr, value):
        c = (addr - 0x140000000) // 0x4000000
        self.write(base.KEY + c * 0x4000000, 0xba)
        self.write(addr, value)

    def its_command(self, a, b, c):
        for value in (a, b, c, 0):
            self.qword(0x80430000 + self.writer, value)
            self.writer += 8
        self.qword(ITS + 0x88, self.writer)
        self.wait(ITS + 0x90, self.writer)

    def configure(self):
        payload = self.binary.read_bytes()
        self.request(f"write 0x80000000 {len(payload)} 0x{payload.hex()}")
        self.request(f"memset {RESULT:#x} 4096 0")
        self.request("memset 0x80200000 1114112 0")
        self.request("memset 0x80400000 262144 0")
        self.request("writeb 0x80200000 0xa3")
        self.write(base.GICD, 0x30)
        for i in range(16):
            r = rd(i)
            self.write(r + 0x2c, 1)
            self.write(r + 0x24, 0)
            self.write(r + 0x14, 0)
            self.write(r + 0x10080, 0)
            self.write(r + 0x10404, 0x80808080)
            self.write(r + 0x10418, 0x80808080)
            self.write(r + 0x10100, (1 << 5) | (1 << 27))
            self.qword(r + 0x70, 0x80200000 | 15)
            self.qword(r + 0x78, (0x80210000 + i * 0x10000) | (1 << 62))
            self.write(r, 1)
        self.write(0x20800000, 0x33)
        self.write(base.GICD, 0x37)
        self.qword(ITS + 0x100, VALID | 0x80400000 | (2 << 8))
        self.qword(ITS + 0x108, VALID | 0x80410000 | (2 << 8))
        self.qword(ITS + 0x80, VALID | 0x80430000)
        self.write(ITS, 1)
        self.writer = 0
        self.its_command(8, 0, VALID | 0x80420000)
        for c in range(4):
            self.power(cluster(c), 0x70008)
            for j in range(4):
                i = 4 * c + j
                self.write(base.RVBAR + c * 0x4000000 + j * 8, 0x80000000)
                self.power(core(i), 8)


def check(vm, target, kind):
    vm.command("cont")
    for i in range(16):
        vm.wait(record(i) + 4, 1)
        assert vm.read(record(i) + 72) == 12, "Probe must execute at EL3"
        affinity = (i // 4) << 16 | (i % 4) << 8
        assert vm.read(record(i) + 64) & 0xffffff == affinity
    c = target // 4
    vm.power(cluster(c), 0x01000100)
    for i in range(c * 4, c * 4 + 4):
        vm.power(core(i), 0x100)
        vm.write(record(i) + 8, 1)
        vm.wait(core(i) + 8, 0, 15)
        if i != c * 4 + 3:
            vm.wait(cluster(c) + 8, 8, 15)
    vm.wait(cluster(c) + 8, 0, 15)
    if kind == "sgi":
        sender = 4 if c == 0 else 0
        vm.qword(record(sender) + 48,
                 (c << 32) | (5 << 24) | ((target % 4) << 16) | 1)
        vm.write(record(sender) + 8, 2)
        vm.wait(record(sender) + 56, 1)
    elif kind == "ppi":
        # Software-pended PPI27: this does not test a timer producer.
        vm.write(rd(target) + 0x10200, 1 << 27)
    else:
        # MAPC uses linear RD index (GITS_TYPER.PTA=0), not MPIDR.
        vm.its_command(9, 0, VALID | (target << 16))
        vm.its_command(10, 8192 << 32, 0)
        vm.its_command(5, 0, target << 16)
        vm.write(ITS + 0x10040, 0)
    vm.wait(record(target) + 4, 2)
    vm.wait(cluster(c) + 8, 8, 15)
    vm.wait(core(target) + 8, 8, 15)
    vm.wait(record(target) + (24 if kind == "lpi" else 16),
            {"sgi": 5, "ppi": 27, "lpi": 8192}[kind])
    assert vm.read(record(target) + 28) & 6 == 6
    assert vm.read(record(target) + 32) == 0
    for i in range(16):
        assert vm.read(record(i) + 20) == 0, "Power-down WFI returned"
        assert vm.read(record(i)) == (2 if i == target else 1)
        expected = 0 if i // 4 == c and i != target else 8
        assert vm.read(core(i) + 8) & 15 == expected, f"Core {i} isolation"
    for other in range(4):
        assert vm.read(cluster(other) + 8) & 15 == 8


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cores", type=int, nargs="+", default=list(range(16)),
                        choices=range(16))
    parser.add_argument("--kinds", nargs="+", choices=("sgi", "ppi", "lpi"),
                        default=["sgi", "ppi", "lpi"])
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).resolve().parents[1] / "tcg/aarch64/system/zena-ap16-power.S"
    shutil.copy2(source, output / source.name)
    shutil.copy2(__file__, output / Path(__file__).name)
    shutil.copy2(Path(__file__).with_name("zena-ap-ppu-wake.py"), output)
    elf, binary = output / "probe.elf", output / "probe.bin"
    commands = [["aarch64-linux-gnu-gcc", "-nostdlib", "-static", "-Wl,-Ttext=0x80000000",
                 "-Wl,--build-id=none", "-o", str(elf), str(source)],
                ["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binary)]]
    for command in commands:
        subprocess.run(command, check=True)
    result = {"passed": False, "build_commands": commands, "cases": [],
              "sha256": {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (args.qemu.resolve(), source, binary, Path(__file__),
                                   Path(base.__file__))},
              "scope": "AP16 synthetic EL3 TCG reset/wake; no firmware or OS policy proof"}
    try:
        for i in args.cores:
            for kind in args.kinds:
                case = {"name": f"cpu{i}-{kind}", "passed": False}
                result["cases"].append(case)
                dest = output / case["name"]
                dest.mkdir()
                with tempfile.TemporaryDirectory(prefix="ap16-power-") as tmp:
                    vm = VM(args.qemu.resolve(), binary, dest, Path(tmp), smp=22)
                    try:
                        vm.start()
                        check(vm, i, kind)
                        case["passed"] = True
                        print(f"PASS {case['name']}", flush=True)
                    finally:
                        case["observations"] = vm.observations
                        vm.close()
        result["passed"] = True
    except Exception as error:
        result["error"] = repr(error)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
