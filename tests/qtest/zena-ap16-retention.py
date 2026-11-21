# SPDX-License-Identifier: GPL-2.0-or-later
"""AP16 WFI FULL_RET: retained state, timer delay and real timer IRQ wake."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

spec = importlib.util.spec_from_file_location('timer_probe', Path(__file__).with_name('zena-ap16-timer.py'))
timer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(timer)
power = timer.power


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--wait', choices=('wfi', 'wfe'), default='wfi')
    parser.add_argument('--minimum', type=int, choices=(0, 5), default=5)
    args = parser.parse_args()
    policy = 0x100 | args.minimum
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).resolve().parents[1] / 'tcg/aarch64/system/zena-ap16-retention.S'
    for path in (source, Path(__file__), Path(timer.__file__), Path(power.__file__), Path(power.base.__file__)):
        shutil.copy2(path, out / path.name)
    elf, binary = out / 'retention.elf', out / 'retention.bin'
    subprocess.run(['aarch64-linux-gnu-gcc', '-nostdlib', '-static', '-Wl,-Ttext=0x80000000',
                    '-Wl,--build-id=none', *(['-DWAIT_WFE'] if args.wait == 'wfe' else []), '-o', str(elf), str(source)], check=True)
    subprocess.run(['aarch64-linux-gnu-objcopy', '-O', 'binary', str(elf), str(binary)], check=True)
    disassembly = subprocess.check_output(['aarch64-linux-gnu-objdump', '-d', str(elf)], text=True)
    resume_pc = int(re.findall(r'^\s*([0-9a-f]+):.*\bwfe$', disassembly, re.M)[-1], 16) + 4
    result = {'passed': False, 'cases': [], 'wait': args.wait, 'minimum': args.minimum, 'scope': 'WFx FULL_RET functional state; not physical cache/power timing',
              'sha256': {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (source, binary, args.qemu.resolve(), Path(__file__))}}
    with tempfile.TemporaryDirectory(prefix='zena-retention-') as tmp:
        vm = timer.VM(args.qemu.resolve(), binary, out, Path(tmp), smp=22, trace=True,
                      extra_args=('-icount', 'shift=3,sleep=off'))
        try:
            vm.start(); vm.command('cont')
            for cpu in range(16):
                vm.wait(power.record(cpu) + 4, 1)
            for cpu in range(16):
                record, core = power.record(cpu), power.core(cpu)
                assert vm.read(core + 0xfb0) & (1 << 26)
                vm.power(core, 5)
                assert vm.read(core) == 8, 'Static FULL_RET must be rejected'
                vm.power(core, policy)
                assert vm.read(core) == policy and vm.read(core + 8) & 15 == 8
                for control in (0, 1, 7):
                    vm.qword(record + 88, control << (7 if args.wait == 'wfe' else 4))
                    vm.write(record + 12, 0)
                    vm.write(record + 8, 3)
                    vm.wait(record + 12, 3)
                    assert vm.read(record) == 1, 'Retention must not reset CPU'
                    assert vm.read(core + 8) & 15 == 8
                    assert vm.read(record + 16) == 30
                    assert vm.read(record + 80) == 1023
                    assert vm.readq(record + 96) == vm.readq(record + 104) == 0xcafe
                    assert vm.readq(record + 112) == control << (7 if args.wait == 'wfe' else 4)
                    assert vm.readq(record + 32) < vm.readq(record + 40) <= vm.readq(record + 48)
                    result['cases'].append({'cpu': cpu, 'wfi_ret_ctrl': control, 'passed': True})
                if args.wait == 'wfe':
                    vm.qword(record + 88, 1 << 7)
                    vm.write(record + 12, 0)
                    vm.write(record + 8, 5)
                    vm.wait(core + 8, 5, 15)
                    assert vm.read(record + 12) == 0
                    assert vm.read(core + 0x10) & 0x120 == 0x20
                    vm.power(core, 0)
                    assert vm.read(core) == policy and vm.read(core + 8) & 15 == 5
                    rvbar = power.base.RVBAR + (cpu // 4) * 0x4000000 + (cpu % 4) * 8
                    old_vector = vm.readq(rvbar)
                    vm.qword(rvbar, 0x90000000)
                    assert vm.readq(rvbar) == old_vector
                    sender = (cpu + 1) % 16
                    vm.write(power.record(sender) + 8, 6)
                    vm.wait(record + 12, 5)
                    assert vm.read(core + 8) & 15 == 8
                    assert vm.readq(record + 104) == 0xcafe
                    assert vm.read(record) == 1
                vm.power(core, 8)
                print(f'PASS cpu{cpu}-retention', flush=True)
            if args.wait == 'wfe':
                record, core = power.record(0), power.core(0)
                vm.qword(record + 88, 1 << 7)
                vm.write(record + 12, 0)
                vm.write(record + 28, 0)
                vm.write(record + 8, 5)
                vm.wait(record + 28, 15)
                deadline = time.monotonic() + 10
                while True:
                    vm.command('stop')
                    vm.qmp.write((json.dumps({'execute': 'human-monitor-command',
                        'arguments': {'command-line': 'info registers'}}) + '\n').encode())
                    while True:
                        reply = json.loads(vm.qmp.readline())
                        if 'event' not in reply:
                            break
                    pc = int(re.search(r'PC=([0-9a-fA-F]+)', reply['return'])[1], 16)
                    if pc == resume_pc:
                        break
                    assert time.monotonic() < deadline, (pc, resume_pc)
                    vm.command('cont'); time.sleep(.01)
                assert vm.read(record + 12) == 0
                vm.power(core, policy)
                vm.command('cont'); vm.wait(core + 8, 5, 15)
                vm.power(core, 8)
                assert vm.read(core + 8) & 15 == 8
                assert vm.read(record + 12) == 0
                vm.power(core, policy)
                vm.wait(core + 8, 5, 15)
                vm.write(power.record(1) + 8, 6)
                vm.wait(record + 12, 5)
                assert vm.read(core + 8) & 15 == 8 and vm.read(record) == 1
                result['remote_policy_while_halted'] = {'passed': True, 'halted_pc': pc}
            vm.command('stop')
            events = re.findall(r'zena_ap_ppu_retention cluster=(\d+) ppu=(\d+) state=(\d+) elapsed_ns=(\d+)', (out / 'ppu.trace').read_text())
            for cpu in range(16):
                rows = [(int(state), int(ns)) for c, p, state, ns in events if int(c) * 4 + int(p) - 1 == cpu]
                assert [s for s, ns in rows] == [5, 8] * ((5 if cpu == 0 else 3) if args.wait == 'wfe' else 2), (cpu, rows)
                assert rows[0][1] >= 128 * 8 and rows[2][1] >= 32768 * 8, rows
                assert rows[1][1] >= rows[0][1] and rows[3][1] >= rows[2][1]
            result['retention_events'] = events
            result['passed'] = True
        except Exception as error:
            result['error'] = repr(error)
            raise
        finally:
            vm.close()
            (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
