# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise full-machine CFI and OTP restart with real Cortex-M55 stores."""
import argparse
import hashlib
import json
import shutil
import socket
import subprocess
import tempfile
import time
from pathlib import Path

parser = argparse.ArgumentParser(
    description="Check full-ROM flash/OTP process restart with real RSE stores"
)
parser.add_argument("--qemu", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
qemu = args.qemu.resolve()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)


def digest(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


with tempfile.TemporaryDirectory(prefix="zena-persist-") as t:
    tmp = Path(t)
    for name, size in [("ap", 128 * 1024 * 1024), ("rse", 64 * 1024 * 1024)]:
        p = tmp / (name + "-input.img")
        with p.open("wb") as f:
            f.truncate(size)
            f.seek(0x1234)
            f.write(b"\xff")
        shutil.copyfile(p, tmp / (name + ".img"))
    otp = tmp / "otp-input"
    otp.write_bytes(bytes(65536))
    rom = tmp / "rom"
    rom.write_bytes(bytes(8))
    original = {
        str(p): digest(p)
        for p in (otp, rom, tmp / "ap-input.img", tmp / "rse-input.img")
    }
    runs = []
    for iteration in range(2):
        output = tmp / f"otp-{iteration}"
        input_otp = otp if iteration == 0 else tmp / "otp-0"
        sock = tmp / "gdb"
        qmp = tmp / "qmp"
        command = [
            str(qemu),
            "-M",
            (
                "zena-css-full,boot-mode=rse-rom,ap-flash-drive=ap,"
                f"rse-flash-drive=rse,rse-otp={input_otp},rse-otp-output={output}"
            ),
            "-smp",
            "22",
            "-bios",
            str(rom),
            "-S",
            "-display",
            "none",
            "-monitor",
            "none",
            "-nodefaults",
            "-gdb",
            f"unix:{sock},server=on,wait=off",
            "-qmp",
            f"unix:{qmp},server=on,wait=off",
        ]
        for name in ("ap", "rse"):
            command += ["-drive", f"if=none,id={name},format=raw,file={tmp/name}.img"]
        (out / f"command-{iteration}.json").write_text(json.dumps(command, indent=2))
        log = (out / f"qemu-{iteration}.log").open("w")
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            for _ in range(200):
                if sock.exists() and qmp.exists():
                    break
                assert process.poll() is None
                time.sleep(0.05)
            script = f"""set pagination off
set confirm off
target extended-remote {sock}
python
import gdb
def rd(addr,n=1): return bytes(gdb.selected_inferior().read_memory(addr,n))
assert rd(0x38001234)==bytes([0xff])
"""

            script += "end\nadd-inferior\ninferior 2\nattach 7\npython\n"
            script += """def store(addr,value,wide=False):
    # Thumb STR/STRB r1, [r0], followed by BKPT. Single-step the store.
    code = bytes.fromhex("016000be" if wide else "017000be")
    gdb.selected_inferior().write_memory(0x31040000, code)
    gdb.execute("set $r0=%d" % addr)
    gdb.execute("set $r1=%d" % value)
    gdb.execute("set $xpsr=0x1000000")
    gdb.execute("set $pc=0x31040000")
    gdb.execute("stepi")
"""
            script += (
                f"assert rd(0xb0001234)==bytes([{0xff if iteration==0 else 0xa5}])\n"
            )
            if iteration == 0:
                script += "for value in (0x40,0xa5,0xff): store(0xb0001234,value)\nstore(0x500a1180,0x78563412,True)\n"
            script += 'assert rd(0x500a1180,4)==bytes.fromhex("12345678")\nprint("FULL_PERSISTENCE_PASS")\nend\ndisconnect\nquit\n'
            gdb = out / f"check-{iteration}.gdb"
            gdb.write_text(script)
            run = subprocess.run(
                ["gdb-multiarch", "-nx", "-q", "-batch", "-x", str(gdb)],
                capture_output=True,
                text=True,
                timeout=30,
            )
            (out / f"gdb-{iteration}.log").write_text(run.stdout + run.stderr)
            assert run.returncode == 0, run.stdout + run.stderr
            assert "FULL_PERSISTENCE_PASS" in run.stdout
            with socket.socket(socket.AF_UNIX) as s:
                s.connect(str(qmp))
                stream = s.makefile("rwb", buffering=0)
                stream.readline()
                for obj in ({"execute": "qmp_capabilities"}, {"execute": "quit"}):
                    stream.write((json.dumps(obj) + "\n").encode())
                    while True:
                        reply = json.loads(stream.readline())
                        if "return" in reply:
                            break
            assert process.wait(timeout=10) == 0
            assert output.read_bytes()[0x180:0x184] == bytes.fromhex("12345678")
            runs.append(
                {"iteration": iteration, "passed": True, "otp_sha256": digest(output)}
            )
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)
            log.close()
    assert all(digest(Path(p)) == v for p, v in original.items())
    result = {
        "passed": True,
        "runs": runs,
        "original_inputs_unchanged": True,
        "qemu_sha256": digest(qemu),
        "boundary": "RSE TCG store instructions and process restart; AP CFI checked by native qtest; not firmware update or crash consistency",
    }
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
print("PERSISTENCE_RESTART_PASS")
