#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Execute the Cortex-M55 DMA probe on an isolated, halted Zena FVP.

This resets the caller's FVP, disables every CPU except RSE, stops boot DMA,
and replaces RSE SRAM. Use an instance with disposable writable images.
The instance remains halted after the probe. It is unsuitable for attaching
non-invasively to a running reference workload.
"""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iris-sdk", type=Path, required=True)
    parser.add_argument("--iris-port", type=int, required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location(
        "zena_probe", Path(__file__).with_name("zena-fvp-probe.py"))
    probe = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(probe)
    backend = probe.IrisBackend(args.iris_sdk, args.iris_port, "rse")
    try:
        backend.model.reset()
        for cpu in backend.model.get_cpus():
            cpu.set_execution_state(cpu.instance_name ==
                                    backend.target.instance_name)
        for channel in range(4):
            backend.write(0x50003000 + channel * 256, 8)
            backend.write(0x50003000 + channel * 256, 2)
        backend.target.load_application(str(args.elf.resolve()))
        registers = {
            "Core.R13_MAIN_S": backend.read(0x31000000),
            "Core.R13": backend.read(0x31000000),
            "Stack Limits.MSPLIM_S": 0,
            "System Control.VTOR_S": 0x31000000,
            "Core.XPSR": 0x1000000,
            "Core.PRIMASK_S": 1,
            "Core.R15": backend.read(0x31000004),
        }
        for name, value in registers.items():
            backend.target.write_register(name, value)
        # Synchronous stepping allows peripheral progress without rerunning
        # the platform bootstrap that would replace the injected image.
        backend.target.step(10005)
        digest = hashlib.sha256(args.elf.read_bytes()).hexdigest()
        result = {"elf_sha256": digest,
                  "result": hex(backend.read(0x3103c000)),
                  "error": hex(backend.read(0x3103c004)),
                  "completed_cases": hex(backend.read(0x3103c008)),
                  "pc": hex(backend.target.read_register("Core.R15")),
                  "cfsr": hex(backend.target.read_register(
                      "System Control.CFSR_S"))}
        result["status"] = "PASS" if (result["result"] == "0x35000000" and
                                      result["completed_cases"] == "0x1f" and
                                      result["error"] == "0x0" and
                                      result["cfsr"] == "0x0") else "FAIL"
        args.output.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2))
        return int(result["status"] != "PASS")
    finally:
        backend.close()


if __name__ == "__main__":
    raise SystemExit(main())
