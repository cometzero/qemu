# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the GICv4.1 bare-metal guest on Zena's full-board multiview path."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import tempfile

spec = importlib.util.spec_from_file_location(
    "ppu", Path(__file__).with_name("zena-ap-ppu-wake.py"))
ppu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ppu)


class VM(ppu.VM):
    def configure(self):
        payload = self.binary.read_bytes()
        for offset in range(0, len(payload), 4096):
            chunk = payload[offset:offset + 4096]
            self.request(f"write {0x80000000 + offset:#x} {len(chunk)} 0x{chunk.hex()}")
        self.write(ppu.RVBAR, self.entry)
        self.power(ppu.CLUSTER, 0x70008)
        self.power(ppu.CORE, 8)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=30)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).resolve().parents[1] / "tcg"
    system = source / "aarch64/system"
    linker = args.output / "kernel.ld"
    linker.write_text((system / "kernel.ld").read_text().replace("1 << 30", "2 << 30"))
    elf = args.output / "guest.elf"
    binary = args.output / "guest.bin"
    command = ["aarch64-linux-gnu-gcc", "-O2", "-mgeneral-regs-only",
               "-nostdlib", "-ffreestanding", "-Wa,--noexecstack",
               "-DGIC720AE", "-DZENA_FULL", "-I", str(source / "minilib"),
               str(system / "gicv4_1.c"), str(source / "minilib/printf.c"),
               str(system / "boot.S"), f"-Wl,-T,{linker}", "-o", str(elf)]
    (args.output / "build-command.json").write_text(json.dumps(command, indent=2))
    subprocess.run(command, check=True, capture_output=True)
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary",
                    str(elf), str(binary)], check=True)
    symbols = subprocess.check_output(["aarch64-linux-gnu-nm", str(elf)], text=True)
    entry = int(re.search(r"^([0-9a-f]+) T __start$", symbols, re.M)[1], 16)
    result = {
        "status": "ERROR", "entry": hex(entry),
        "guest_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "qemu_sha256": hashlib.sha256(args.qemu.read_bytes()).hexdigest(),
    }
    with tempfile.TemporaryDirectory(prefix="zena-its-") as temp:
        vm = VM(args.qemu.resolve(), binary, args.output, Path(temp),
                extra_args=["-semihosting-config", "enable=on,target=native,arg=3"])
        vm.entry = entry
        try:
            vm.start()
            vm.command("cont")
            result["exit_code"] = vm.process.wait(timeout=args.timeout)
            vm.log.flush()
            log = (args.output / "qemu.log").read_text()
            match = re.search(r"GICV4\.1: checks=(\d+) failures=(\d+)", log)
            result["checks"] = int(match[1]) if match else 0
            result["failures"] = int(match[2]) if match else None
            passed = (match and int(match[1]) >= 89 and int(match[2]) == 0
                      and result["exit_code"] == 0 and "FAIL" not in log
                      and "Unexpected" not in log)
            result["status"] = "PASS" if passed else "FAIL"
        except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as exc:
            result["error"] = str(exc)
        finally:
            vm.close()
    (args.output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return result["status"] != "PASS"


if __name__ == "__main__":
    raise SystemExit(main())
