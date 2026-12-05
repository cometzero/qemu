tests = []

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-I', minilib_dir, minilib_printf, boot,
          '-Wl,-T', link_script]
qemu_base_args = ['-display', 'none',
                  '-semihosting-config', 'enable=on',
                  '-kernel']
qemu_def_args = ['-M', 'virt', '-cpu', 'max', qemu_base_args]

# Multi arch tests - add cflags only once per src
multi_src = []
foreach t: tcg_tests['multiarch-softmmu']['tests']
  foreach src, setup: t
    new_cflags = cflags
    if fs.stem(src) == 'memory'
      new_cflags += '-DCHECK_UNALIGNED=1'
    endif
    if src not in multi_src
      setup += {'cflags': [new_cflags]}
      multi_src += src
    endif
    tests += {src: setup + {'qemu_args': qemu_def_args}}
  endforeach
endforeach

tests += {
  '../../multiarch/system/memory.c': {
    'exe_name': 'memory-sve',
    'cc_feat': 'sve',
    'cflags': [cflags, '-DCHECK_UNALIGNED=1', '-O3'],
    'qemu_args': qemu_def_args,
  },
}

tests += {
  'asid2.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'feat-xs.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'gpc-test.c': {
    'cflags': [cflags, '-DLOGGING_VECTOR_TABLE',
               '-Wno-main', '-Wno-unused-but-set-variable'],
    'qemu_args': ['-M', 'virt,secure=on,virtualization=on,gic-version=3',
                  '-cpu', 'max,x-rme=on',
                  '-semihosting-config', 'enable=on,arg=3',
                  qemu_base_args],
  },
  'rme_gdi.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'semiheap.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'semiconsole.c': {
    'cflags': cflags,
    'qemu_args': ['-serial', 'none', '-chardev', 'stdio,mux=on,id=stdio0',
                  '-semihosting-config', 'enable=on,chardev=stdio0',
                  '-mon', 'chardev=stdio0,mode=readline',
                  qemu_def_args],
    'wrapper': [prog_run_with_input, 'X']
  },
  '../../multiarch/system/memory.c': {
    'test_name': 'memory-record-replay',
    'qemu_args': qemu_def_args,
    'wrapper': [prog_record_replay],
  },
  'vtimer.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on,gic-version=2',
                  '-cpu', 'cortex-a57', '-smp', '4',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
  'wfxt.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on,gic-version=2',
                  '-cpu', 'max', '-smp', '1',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
  'ttbr-baddr.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on', '-cpu', 'max',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
}

tests += {
  'pauth-3.c': {
    'cc_feat': 'v8.3',
    'cflags': cflags,
    'qemu_args': ['-M', 'virt', '-cpu', 'max,pauth-qarma5=on', qemu_base_args],
  }
}

tests += {
  'mte.S': {
    'cc_feat': 'mte',
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,mte=on', '-cpu', 'max', qemu_base_args],
    'gdb_test': ['--test', files('../gdbstub/test-mte.py'), '--', '--mode=system'],
    'gdb_feat': 'mte-baremetal',
  }
}

# PMU controls are exercised at EL3 with deterministic events.
el3_machine = 'virt,virtualization=on,secure=on,gic-version=3'
el3_args = ['-semihosting-config', 'enable=on,arg=3',
            '-icount', 'shift=0', qemu_base_args]
tests += {'a720ae-mpam.c': {
  'cflags': cflags,
  'qemu_args': ['-M', el3_machine, '-cpu', 'cortex-a720ae,x-mpam=on', el3_args],
}}
tests += {'zcr-el3.S': {
  'cc_feat': 'sve',
  'cflags': cflags,
  'qemu_args': ['-M', el3_machine, '-cpu', 'max', el3_args],
}}
tests += {'pmuv3p7.c': {
  'cflags': cflags,
  'qemu_args': ['-M', el3_machine, '-cpu', 'max', el3_args],
}}
tests += {'pmuv3p7.c': {
  'test_name': 'pmuv3p7-a720ae',
  'qemu_args': ['-M', el3_machine, '-cpu', 'cortex-a720ae', el3_args],
}}
tests += {'pmuv3p7.c': {
  'exe_name': 'pmuv3p5-compat',
  'cflags': [cflags, '-DPMUV3P5_COMPAT', '-Wno-unused-function'],
  'qemu_args': ['-M', el3_machine, '-cpu', 'cortex-a710', el3_args],
}}

foreach src: ['a720ae-ras.c', 'a720ae-cll.c', 'a720ae-ras-inject.c']
  tests += {src: {
    'cflags': cflags,
    'qemu_args': ['-M', el3_machine, '-cpu', 'cortex-a720ae', el3_args],
  }}
endforeach
tests += {'a720ae-ras.c': {
  'exe_name': 'ras-compat',
  'cflags': [cflags, '-DRAS_COMPAT'],
  'qemu_args': ['-M', el3_machine, '-cpu', 'cortex-a710', el3_args],
}}

# Build host-driven guests, but do not run them without their QOM/GDB setup.
host_driven_wrapper = ['sh', '-c',
                      'echo "Requires the host-driven test runner"; exit 77', '--']
foreach src: ['a720ae-poison.c', 'a720ae-mode.c', 'a720ae-ras-mmio.c',
              'dsu120ae.c', 'gicv4_1.c']
  tests += {src: {'cflags': cflags, 'wrapper': host_driven_wrapper}}
endforeach

tests += {'gic720ae.c': {
  'cflags': cflags,
  'qemu_args': ['-M', el3_machine + ',gic-720ae=on',
                '-cpu', 'cortex-a720ae', el3_args],
}}
tests += {'gicv4_1.c': {
  'exe_name': 'gicv4_1-gic720ae',
  'cflags': [cflags, '-DGIC720AE'],
  'wrapper': host_driven_wrapper,
}}

if 'qemu-system-aarch64' in emulators
  tcg_tests += {
    'aarch64-softmmu': {
      'cc': 'aarch64-linux-gnu-gcc',
      'cc_alt': ['aarch64-redhat-linux-gcc', 'aarch64-elf-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'cc_feat_cflags': {
        'sve': '-march=armv8.1-a+sve',
        'v8.3': '-march=armv8.3-a',
        'mte':  '-march=armv8.5-a+memtag',
      },
      'folder': 'aarch64/system',
      'gdb_arch': 'aarch64',
      'gdb_feat_version': {
        'mte-baremetal': '16.0',
      },
      'qemu': emulators['qemu-system-aarch64'],
      'tests': tests,
    }
  }
endif
