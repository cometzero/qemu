# SPDX-License-Identifier: GPL-2.0-or-later
"""Run actual CL0/CL1 EL2 SI power tests in the ROM full-board profile."""
import argparse
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--qemu', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--thread', choices=('single', 'multi'), default='single')
a = parser.parse_args()
out = a.output.resolve()
out.mkdir(parents=True, exist_ok=False)
source = Path(__file__).resolve().parents[1] / 'tcg/aarch64/system/zena-si-power.c'
for name, base in [('controller', 0x120000000), ('victim', 0x140000000)]:
    command = ['clang', '--target=aarch64-none-elf', '-march=armv8-r', '-O2',
               '-mgeneral-regs-only', '-g', '-Wall', '-Wextra', '-Werror', '-ffreestanding',
               '-fno-stack-protector', '-fno-builtin', '-nostdlib', '-fuse-ld=lld',
               f'-Wl,-Ttext={base:#x}', '-Wl,-e,_start', '-Wl,--build-id=none',
               str(source), '-o', str(out / f'{name}.elf')]
    if name == 'controller':
        command += ['-DCONTROLLER']
    subprocess.run(command, check=True)
with tempfile.TemporaryDirectory(prefix='si-power-') as directory:
    tmp = Path(directory)
    rom = tmp / 'rom'
    rom.write_bytes(b''.join(v.to_bytes(4, 'little') for v in
                            [0x31080000] + [0x11000101] * 63) + bytes.fromhex('73b630bffee7'))
    (tmp / 'flash').write_bytes(bytes(8))
    command = [str(a.qemu.resolve()), '-M',
               f'zena-css-full,boot-mode=rse-rom,rse-flash={tmp}/flash',
               '-smp', '10', '-bios', str(rom), '-accel',
               f'tcg,thread={a.thread}',
               '-S', '-display', 'none', '-monitor', 'none', '-nodefaults',
               '-serial', 'null', '-serial', f'file:{out}/cl0.log',
               '-semihosting-config', 'enable=on,target=native',
               '-qmp', f'unix:{tmp}/qmp,server=on,wait=off',
               '-qtest', f'unix:{tmp}/qtest,server=on,wait=off',
               '-qtest-log', '/dev/null']
    if a.thread == 'single':
        command += ['-icount', 'shift=0,sleep=off']
    command += ['-device', f'loader,id=code0,file={out}/controller.elf,cpu-num=4',
                '-device', f'loader,id=code1,file={out}/victim.elf,cpu-num=5']
    writes = [(0x20000d0100020, 125000000), (0x20000d0100000, 0x101),
              (0x2a600000, 8), (0x28080060, 0xba), (0x28010000, 0x70008),
              (0x28080060, 0xba), (0x28040000, 8)]
    for i, (addr, value) in enumerate(writes):
        command += ['-device', f'loader,id=boot{i},addr={addr},data={value},data-len=4,cpu-num={0 if addr > 0xffffffffff else 4}']
    (out / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
    with (out / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(5)
                deadline = time.monotonic() + 10
                while True:
                    try:
                        sock.connect(str(tmp / 'qmp'))
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        assert process.poll() is None, 'QEMU startup failed'
                        assert time.monotonic() < deadline, 'QMP startup timed out'
                        time.sleep(0.02)
                with sock.makefile('rwb', buffering=0) as stream:
                    assert 'QMP' in json.loads(stream.readline())
                    def qmp(name, args=None):
                        msg = {'execute': name}
                        if args is not None:
                            msg['arguments'] = args
                        stream.write((json.dumps(msg) + '\n').encode())
                        while True:
                            reply = json.loads(stream.readline())
                            if 'event' not in reply:
                                assert 'return' in reply, reply
                                return reply['return']
                    qmp('qmp_capabilities')
                    for i in range(2):
                        qmp('qom-set', {'path': f'/machine/peripheral/code{i}',
                                       'property': 'realized', 'value': False})
                    # Re-register bootstrap writes after device reset callbacks.
                    for i in range(len(writes)):
                        for value in (False, True):
                            qmp('qom-set', {'path': f'/machine/peripheral/boot{i}',
                                           'property': 'realized', 'value': value})
                    qmp('system_reset')
                    qmp('cont')
                    with socket.socket(socket.AF_UNIX) as control:
                        control.settimeout(5)
                        control.connect(str(tmp / 'qtest'))
                        with control.makefile('rwb', buffering=0) as bus:
                            for marker, value in [('SI_COUNTER_STOP_READY', 0x100),
                                                  ('SI_COUNTER_STOPPED_PASS', 0x101),
                                                  ('SI_COUNTER_CANCEL_READY', 0x100),
                                                  ('SI_COUNTER_CANCELLED_PASS', 0x101)]:
                                deadline = time.monotonic() + 15
                                while marker not in (out / 'cl0.log').read_text():
                                    result = process.poll()
                                    assert result is None, f'Guest exited before {marker}: {result}'
                                    assert time.monotonic() < deadline, f'Timed out waiting for {marker}'
                                    time.sleep(0.01)
                                bus.write(f'writel 0x20000d0100000 {value:#x}\n'.encode())
                                assert bus.readline().strip() == b'OK'
                    try:
                        result = process.wait(timeout=15)
                    except subprocess.TimeoutExpired:
                        qmp('stop')
                        snapshots = {}
                        for cpu in (4, 5, 6):
                            snapshots[str(cpu)] = qmp('human-monitor-command', {
                                'cpu-index': cpu, 'command-line': 'info registers'})
                        snapshots['shared'] = qmp('human-monitor-command', {
                            'cpu-index': 4, 'command-line': 'xp /16wx 0x40000000'})
                        (out / 'timeout.json').write_text(json.dumps(snapshots, indent=2))
                        raise
                    assert result == 0, f'Guest assertion line/exit status {result}'
                    assert 'SI_POWER_PASS' in (out / 'cl0.log').read_text(), 'Guest PASS absent'
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
    (out / 'result.json').write_text(json.dumps({
        'passed': True, 'exit_code': result,
        'qemu_sha256': hashlib.sha256(a.qemu.read_bytes()).hexdigest(),
        'scope': 'Actual EL2 CL0 controller and CL1 victims; static/dynamic power and context-preserving retention',
    }, indent=2) + '\n')
