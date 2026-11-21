#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Zena AP watchdog security with a real EL3 -> Non-secure EL1 guest.

Run from any directory with --qemu <binary> --output <new-directory>.
The native zena-css-full-test covers timeout, counter gating and AP IRQs;
this test supplies the CPU security attributes unavailable in ordinary qtest.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

HELPER = Path(__file__).with_name("zena-ap-ppu-wake.py")
spec = importlib.util.spec_from_file_location("zena_ppu", HELPER)
ppu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ppu)

SOURCE = r"""
.text
.global _start
_start:
    msr daifset, #0xf
    ldr x20, =0x80004000
    mrs x0, CurrentEL
    str w0, [x20]
    ldr x21, =0x1a460000
    mov w0, #0x1234
    str w0, [x21, #8]
    mov w0, #1
    str w0, [x21]
    ldr w0, [x21, #8]
    str w0, [x20, #4]
    /* AArch64 Non-secure EL1h, interrupts masked. */
    mov x0, #0x501
    msr scr_el3, x0
    mov x0, #(1 << 31)
    msr hcr_el2, x0
    mov x0, #0x3c5
    msr spsr_el3, x0
    adr x0, nonsecure
    msr elr_el3, x0
    isb
    eret
nonsecure:
    mrs x0, CurrentEL
    str w0, [x20, #8]
    ldr w0, [x21]
    str w0, [x20, #12]
    ldr w0, [x21, #8]
    str w0, [x20, #16]
    ldr w0, [x21, #0xfcc]
    str w0, [x20, #20]
    str wzr, [x21]
    mov w0, #0x5678
    str w0, [x21, #8]
    /* Non-secure control frame remains programmable at its TRM address. */
    ldr x22, =0x1a420000
    mov w0, #125
    str w0, [x22, #8]
    mov w0, #1
    str w0, [x22]
    ldr w0, [x22, #8]
    str w0, [x20, #24]
    ldr w0, [x22]
    str w0, [x20, #28]
    dsb sy
    mov w0, #0x600d
    str w0, [x20, #32]
1:  wfi
    b 1b
"""


class WatchdogVM(ppu.VM):
    def configure(self):
        payload = self.binary.read_bytes()
        self.request(f"write 0x80000000 {len(payload)} 0x{payload.hex()}")
        self.request(f"memset {ppu.RESULT:#x} 64 0")
        self.write(ppu.RVBAR, 0x80000000)
        self.power(ppu.CLUSTER, 8)
        self.power(ppu.CORE, 8)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cc", default="aarch64-linux-gnu-gcc")
    parser.add_argument("--objcopy", default="aarch64-linux-gnu-objcopy")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    (out / "probe.S").write_text(SOURCE)
    shutil.copyfile(__file__, out / "test.py")
    shutil.copyfile(HELPER, out / "helper.py")
    binary = out / "probe.bin"
    commands = [[args.cc, "-nostdlib", "-static", "-Wl,-Ttext=0x80000000",
                 "-Wl,--build-id=none", str(out / "probe.S"), "-o", str(out / "probe.elf")],
                [args.objcopy, "-O", "binary", str(out / "probe.elf"), str(binary)]]
    result = {"passed": False, "build": commands,
              "qemu_sha256": hashlib.sha256(args.qemu.read_bytes()).hexdigest(),
              "test_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              "helper_sha256": hashlib.sha256(HELPER.read_bytes()).hexdigest(),
              "scope": "Real EL3 Secure and EL1 Non-secure MMIO; timeout/IRQ in native qtest"}
    try:
        with (out / "build.log").open("w") as log:
            for command in commands:
                subprocess.run(command, check=True, stdout=log, stderr=log, timeout=30)
        with tempfile.TemporaryDirectory(prefix="zena-watchdog-") as directory:
            vm = WatchdogVM(args.qemu.resolve(), binary, out, Path(directory))
            try:
                vm.start()
                vm.command("cont")
                vm.wait(ppu.RESULT + 32, 0x600d)
                vm.command("stop")
                observed = [vm.read(ppu.RESULT + i * 4) for i in range(9)]
                result["guest_words"] = observed
                assert observed == [12, 0x1234, 4, 0, 0, 0, 125, 1, 0x600d], observed
                result["secure_wor_after_ns_write"] = vm.read(0x1a460008)
                result["secure_wcs_after_ns_disable"] = vm.read(0x1a460000)
                assert result["secure_wor_after_ns_write"] == 0x1234
                assert result["secure_wcs_after_ns_disable"] == 1
                result["passed"] = True
            except Exception:
                if len(vm.streams) == 2 and vm.process.poll() is None:
                    vm.command("stop")
                    result["guest_words"] = [vm.read(ppu.RESULT + i * 4)
                                             for i in range(9)]
                raise
            finally:
                vm.close()
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("AP_WATCHDOG_SECURITY_PASS")


if __name__ == "__main__":
    main()
