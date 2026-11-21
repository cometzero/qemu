# SPDX-License-Identifier: GPL-2.0-or-later
"""AP16 real architectural timer producer and ordinary WFI experiment under TCG."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

spec = importlib.util.spec_from_file_location(
    'ap16_power', Path(__file__).with_name('zena-ap16-power.py'))
power = importlib.util.module_from_spec(spec)
spec.loader.exec_module(power)


TIMERS = {
    'cntp': (30, 'cntp_ctl_el0', 'cntp_cval_el0'),
    'cntps': (29, 'cntps_ctl_el1', 'cntps_cval_el1'),
    'cntv': (27, 'cntv_ctl_el0', 'cntv_cval_el0'),
    'cnthp': (26, 'cnthp_ctl_el2', 'cnthp_cval_el2'),
    'cnthv': (28, 'cnthv_ctl_el2', 'cnthv_cval_el2'),
}


class VM(power.VM):
    def __init__(self, *args, timer='cntp', **kwargs):
        self.ppi = TIMERS[timer][0]
        super().__init__(*args, **kwargs)

    def configure(self):
        super().configure()
        # The idle RSE ROM does not start the shared SMD system counter.
        self.write(0x20000d0100020, 125000000)
        self.write(0x20000d0100000, 0x101)
        for cpu in range(16):
            self.write(power.rd(cpu) + 0x1041c, 0x80808080)
            self.write(power.rd(cpu) + 0x10100, 1 << self.ppi)

    def readq(self, address):
        return int(self.request(f'readq {address:#x}')[0], 0)


def check(vm, cpu):
    record = power.record(cpu)
    ppi = vm.ppi
    pending = power.rd(cpu) + 0x10200
    # Expire the real timer with IMASK set, then prove no GIC interrupt.
    vm.write(record + 8, 1)
    vm.wait(record + 28, 11)
    vm.wait(record + 12, 1)
    assert vm.read(record + 24) & 7 == 7
    assert vm.read(record + 20) == 1023
    assert vm.read(pending) & (1 << ppi) == 0
    # Unmask the expired timer: IAR must identify this core's physical PPI30.
    vm.write(record + 8, 2)
    vm.wait(record + 12, 2)
    assert vm.read(record + 16) == ppi
    assert vm.read(record + 80) == 1023
    assert vm.read(pending) & (1 << ppi) == 0
    # A fresh future expiration must resume WFI without resetting the CPU.
    vm.write(record + 8, 3)
    vm.wait(record + 28, 13)
    vm.wait(record + 12, 3)
    before = vm.readq(record + 32)
    deadline = vm.readq(record + 40)
    after = vm.readq(record + 48)
    assert before < deadline <= after, (before, deadline, after)
    assert vm.read(record + 28) == 13
    assert vm.read(record + 20) == 1023
    assert vm.read(record + 16) == ppi
    assert vm.read(record + 80) == 1023
    # Expired compare value with ENABLE=0 must not produce a new interrupt.
    vm.write(record + 8, 4)
    vm.wait(record + 12, 4)
    assert vm.read(record + 24) & 1 == 0
    assert vm.read(record + 20) == 1023
    assert vm.read(pending) & (1 << ppi) == 0
    for other in range(16):
        assert vm.read(power.record(other)) == 1, 'Unexpected CPU reset'
        assert vm.read(power.core(other) + 8) & 15 == 8
        assert vm.read(power.rd(other) + 0x10200) & (1 << ppi) == 0
    return {'cpu': cpu, 'passed': True, 'before': before,
            'deadline': deadline, 'after': after, 'iar': ppi}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--timer', choices=TIMERS, default='cntp')
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).resolve().parents[1] / 'tcg/aarch64/system/zena-ap16-timer.S'
    inputs = (source, Path(__file__).resolve(), Path(power.__file__),
              Path(power.base.__file__), args.qemu.resolve())
    for path in inputs[:-1]:
        shutil.copy2(path, out / path.name)
    elf, binary = out / 'timer.elf', out / 'timer.bin'
    commands = [['aarch64-linux-gnu-gcc', '-nostdlib', '-static', '-Wl,-Ttext=0x80000000',
                 '-Wl,--build-id=none',
                 f'-DTIMER_CTL={TIMERS[args.timer][1]}',
                 f'-DTIMER_CVAL={TIMERS[args.timer][2]}', '-o', str(elf), str(source)],
                ['aarch64-linux-gnu-objcopy', '-O', 'binary', str(elf), str(binary)]]
    for command in commands:
        subprocess.run(command, check=True)
    result = {'passed': False, 'cases': [], 'build_commands': commands,
              'sha256': {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (*inputs, binary)},
              'timer': args.timer, 'ppi': TIMERS[args.timer][0],
              'scope': 'AP16 timer; ordinary WFI, no OFF/reset retention or OS policy'}
    with tempfile.TemporaryDirectory(prefix='zena-ap16-timer-') as temp:
        vm = VM(args.qemu.resolve(), binary, out, Path(temp), smp=22, timer=args.timer)
        try:
            vm.start()
            vm.command('cont')
            for cpu in range(16):
                vm.wait(power.record(cpu) + 4, 1)
                assert vm.read(power.record(cpu) + 72) == 12
                affinity = ((cpu // 4) << 16) | ((cpu % 4) << 8)
                assert vm.read(power.record(cpu) + 64) & 0xffffff == affinity
            for cpu in range(16):
                result['cases'].append(check(vm, cpu))
                print(f'PASS cpu{cpu}-{args.timer}', flush=True)
            result['passed'] = True
        except Exception as error:
            result['error'] = repr(error)
            result['records'] = [[vm.read(power.record(cpu) + off)
                                  for off in range(0, 88, 4)]
                                 for cpu in range(16)]
            raise
        finally:
            result['observations'] = vm.observations
            vm.close()
            (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
