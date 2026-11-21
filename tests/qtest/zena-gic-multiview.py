# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Zena AP multiview isolation with real EL3/NS EL1 transactions.

Uses the existing PPU probe's isolated full-machine harness. The guest, not
qtest, performs every GIC access under test. No reference firmware is changed.
Software-pended SPIs exercise real ICC acknowledgement/deactivation, then a
full system reset. This does not establish CPU-only reset or FVP equivalence.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cc", default="aarch64-linux-gnu-gcc")
    parser.add_argument("--objcopy", default="aarch64-linux-gnu-objcopy")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    helper = Path(__file__).with_name("zena-ap-ppu-wake.py")
    spec = importlib.util.spec_from_file_location("ppu_probe", helper)
    ppu = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ppu)
    source = Path(__file__).resolve().parents[1] / "tcg/aarch64/system/zena-gic-multiview.S"
    for path, name in ((source, "probe.S"), (Path(__file__), "test.py"),
                       (helper, "harness.py")):
        shutil.copyfile(path, output / name)
    binary = output / "probe.bin"
    commands = [
        [args.cc, "-nostdlib", "-static", "-Wl,-Ttext=0x80000000",
         "-Wl,--build-id=none", str(output / "probe.S"), "-o", str(output / "probe.elf")],
        [args.objcopy, "-O", "binary", str(output / "probe.elf"), str(binary)],
    ]
    with (output / "build.log").open("w") as log:
        for command in commands:
            subprocess.run(command, check=True, stdout=log, stderr=log, timeout=30)
    qemu = args.qemu.resolve()
    result = {"passed": False, "build": commands, "checks": [],
              "sha256": {str(path): hashlib.sha256(path.read_bytes()).hexdigest()
                         for path in (qemu, source, Path(__file__), helper, binary)}}

    class VM(ppu.VM):
        def configure(self):
            payload = self.binary.read_bytes()
            self.request(f"write 0x80000000 {len(payload)} 0x{payload.hex()}")
            self.write(ppu.RVBAR, 0x80000000)
            self.power(ppu.CLUSTER, 0x70008)
            self.power(ppu.CORE, 8)

    expected = [
        ("secure-entry", 0, [12]),
        ("secure-sac", 4, [6, 0, 0, 0]),
        ("typer2-visibility", 20, [0x8d, 0x8d, 0, 0]),
        ("ds-ro-and-enable-banks", 36, [0x31, 0x32, 0x34, 0x37]),
        ("nonsecure-entry", 52, [4]),
        ("nonsecure-enable-alias", 56, [0, 0x12, 0x10, 0x12]),
        ("nonsecure-write-mask", 72, [0, 0x10, 0x10, 0x10]),
        ("nonsecure-sac", 88, [0, 0, 0, 0]),
        ("secure-return", 104, [12]),
        ("secure-groups-preserved", 108, [0x31, 0x30, 0x34, 0x35]),
        ("management-sac-preserved", 124, [6]),
    ]
    lifecycle = [
        ("irq-nonsecure-entry", 0, [4]),
        ("pending-owner-visibility", 4, [1, 2]),
        ("wrong-view-pending-clear", 12, [1, 2]),
        ("owner-acknowledge", 20, [64]),
        ("active-owner-visibility", 24, [1, 0]),
        ("wrong-view-active-clear", 32, [1]),
        ("owner-eoi-deactivation", 36, [0]),
        ("foreign-pending-not-delivered", 40, [1023]),
        ("reset-precondition-active-pending", 44, [64, 1, 2]),
        ("nonsecure-disabled-spi-owner-write-rejected", 56, [46]),
        ("cpu-owner-preserved", 60, [2]),
    ]
    reset = [
        ("reset-secure-entry", 0, [12]),
        ("reset-master-view-enables", 4, [0x30, 0x30, 0x30]),
        ("reset-cpu-spi-ownership", 16, [0, 0]),
        ("reset-enable-pending-active", 24, [0, 0, 0]),
        ("reset-nonsecure-entry", 36, [4]),
        ("reassigned-no-stale-interrupt", 40, [1023]),
    ]
    try:
        with tempfile.TemporaryDirectory(prefix="zena-multiview-") as tmp:
            vm = VM(qemu, binary, output, Path(tmp))
            try:
                vm.start()
                for epoch, checks in enumerate((expected, lifecycle, reset)):
                    if epoch:
                        vm.command("system_reset")
                        vm.configure()
                    # RAM result/phase selection and PPU/RVBAR are the only
                    # host writes. All GIC transactions occur in the guest.
                    vm.request(f"memset {ppu.RESULT:#x} 256 0")
                    vm.write(ppu.RESULT + 248, epoch)
                    vm.command("cont")
                    try:
                        vm.wait(ppu.RESULT + 252, 0xcafe)
                    finally:
                        vm.command("stop")
                        words = [vm.read(ppu.RESULT + 4 * i) for i in range(64)]
                        (output / f"epoch-{epoch}.json").write_text(
                            json.dumps(words, indent=2) + "\n")
                    for name, offset, want in checks:
                        got = words[offset // 4:offset // 4 + len(want)]
                        result["checks"].append({"name": name, "epoch": epoch,
                                                 "expected": want, "observed": got,
                                                 "passed": got == want})
                    if any(not check["passed"] for check in result["checks"]):
                        break
                result["passed"] = all(check["passed"] for check in result["checks"])
            finally:
                vm.close()
                result["qemu_exit_status"] = vm.process.returncode
        result["qemu_sha256_after"] = hashlib.sha256(qemu.read_bytes()).hexdigest()
        result["passed"] &= (result["qemu_exit_status"] == 0 and
                             result["qemu_sha256_after"] == result["sha256"][str(qemu)])
    except Exception as error:
        result["passed"] = False
        result["error"] = f"{type(error).__name__}: {error}"
    (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
