system_ss.add(when: 'CONFIG_UFS', if_true: files('ufs.c', 'ufs-link.c', 'lu.c', 'boot-config.c'))
system_ss.add(when: 'CONFIG_UFS_PCI', if_true: files('ufs-pci.c'))
system_ss.add(when: 'CONFIG_UFS_SYSBUS', if_true: files('ufs-sysbus.c'))
system_ss.add(when: 'CONFIG_UFS', if_true: files('ufs-rpmb.c'))
