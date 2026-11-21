# SPDX-License-Identifier: GPL-2.0-or-later
"""Check AP ATU mismatch delivery, masking and W1C through the full RSE NVIC."""
import argparse
import hashlib
import json
import subprocess
import tempfile
import time
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--qemu", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
qemu = args.qemu.resolve()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)
GDB_SCRIPT = """set pagination off
set confirm off
target extended-remote @SOCKET@
python
import gdb
def rd(addr):
    return int.from_bytes(gdb.selected_inferior().read_memory(addr,4),'little')
# AP access rejects all disabled regions and raises the host ATU mismatch.
try: rd(0x40001234)
except gdb.MemoryError: pass
end
add-inferior
inferior 2
attach 7
python
def wr(addr,value):
    gdb.selected_inferior().write_memory(addr,value.to_bytes(4,'little'))
def store(addr,value):
    gdb.selected_inferior().write_memory(0x31040000, bytes.fromhex('016000be'))
    gdb.execute('set $r0=%d'%addr)
    gdb.execute('set $r1=%d'%value)
    gdb.execute('set $xpsr=0x1000000')
    gdb.execute('set $pc=0x31040000')
    gdb.execute('stepi')
# Map RSE logical 0x70000000 to the AP-to-SMD ATU config frame.
atu=0x50150000
base=0x70000000
add=(0x20000d0080000-base)>>13
for reg,value in [(0x20,base>>13),(0xa0,(base+8191)>>13),(0x120,add&0xffffffff),(0x1a0,add>>32),(0x220,0x8000),(4,1)]:
    store(atu+reg,value)
mask=1<<(146-128)
assert rd(base+8)==1, hex(rd(base+8))
assert rd(base+0x14)==0x40001234, hex(rd(base+0x14))
assert rd(0xe000e210)&mask
store(base+0xc,0)
store(0xe000e290,mask)
assert rd(base+8)==1
assert rd(0xe000e210)&mask==0
store(base+0xc,1)
assert rd(0xe000e210)&mask
store(base+0x10,0)
assert rd(base+8)==1
store(base+0x10,1)
assert rd(base+8)==0
store(0xe000e290,mask)
assert rd(0xe000e210)&mask==0
assert rd(base+0x14)==0x40001234
print('ATU_MASK_STATUS_W1C_NVIC_PASS')
end
disconnect
quit
"""

with tempfile.TemporaryDirectory(prefix="zena-atu-") as directory:
    tmp = Path(directory)
    (tmp / "rom").write_bytes(bytes(8))
    (tmp / "flash").write_bytes(bytes(8))
    command = [
        str(qemu),
        "-M",
        f"zena-css-full,boot-mode=rse-rom,rse-flash={tmp}/flash",
        "-smp",
        "22",
        "-bios",
        str(tmp / "rom"),
        "-S",
        "-display",
        "none",
        "-monitor",
        "none",
        "-nodefaults",
        "-gdb",
        f"unix:{tmp}/gdb,server=on,wait=off",
    ]
    (out / "command.json").write_text(json.dumps(command, indent=2))
    with qemu.open("rb") as binary:
        digest = hashlib.file_digest(binary, "sha256").hexdigest()
    with (out / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            for _ in range(100):
                if (tmp / "gdb").exists():
                    break
                assert process.poll() is None
                time.sleep(0.05)
            script = out / "check.gdb"
            script.write_text(GDB_SCRIPT.replace("@SOCKET@", str(tmp / "gdb")))
            run = subprocess.run(
                ["gdb-multiarch", "-nx", "-q", "-batch", "-x", str(script)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            (out / "gdb.log").write_text(run.stdout + run.stderr)
            passed = (
                run.returncode == 0 and "ATU_MASK_STATUS_W1C_NVIC_PASS" in run.stdout
            )
            result = {
                "passed": passed,
                "qemu_sha256": digest,
                "scope": "AP mismatch and actual RSE stores: ATUIS, ATUMA, ATUIE, ATUIC, NVIC146; no firmware handler or SI PCMA route validation",
            }
            (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
            assert passed, run.stdout + run.stderr
        finally:
            process.terminate()
            process.wait(timeout=10)
print("ATU_IRQ_PASS")
