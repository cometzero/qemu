# SPDX-License-Identifier: GPL-2.0-or-later
"""Policy contract: static FULL_RET rejected; dynamic FULL_RET waits for idle."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile

spec = importlib.util.spec_from_file_location(
    'ap16', Path(__file__).with_name('zena-ap16-power.py'))
ap16 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ap16)


class VM(ap16.VM):
    def command(self, name):
        # Host kernel builds can delay QMP startup; no guest-time assertion.
        self.sockets[1].settimeout(30)
        return super().command(name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--guest', type=Path, required=True,
                        help='Built zena-ap16-power probe.bin')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    result = {'passed': False, 'cases': [],
              'scope': 'Static FULL_RET rejected; active CPU stays ON under dynamic FULL_RET',
              'sha256': {str(p.resolve()): hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (args.qemu, args.guest, Path(__file__),
                                   Path(ap16.__file__), Path(ap16.base.__file__))}}
    with tempfile.TemporaryDirectory(prefix='ap16-ret-contract-') as temp:
        vm = VM(args.qemu.resolve(), args.guest.resolve(), out, Path(temp), smp=22)
        try:
            vm.start()
            vm.command('cont')
            for cpu in range(16):
                vm.wait(ap16.record(cpu) + 4, 1)
                for requested in (5, 0x105):
                    vm.power(ap16.core(cpu), requested)
                    assert vm.read(ap16.core(cpu)) == (0x105 if requested == 0x105 else 8)
                    assert vm.read(ap16.core(cpu) + 8) & 15 == 8
                    assert vm.read(ap16.record(cpu)) == 1
                    result['cases'].append({'cpu': cpu, 'requested_policy': requested,
                                            'observed_policy': vm.read(ap16.core(cpu)), 'observed_state': 8})
                vm.power(ap16.core(cpu), 8)
            result['passed'] = True
        except Exception as error:
            result['error'] = repr(error)
            raise
        finally:
            vm.close()
            (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
