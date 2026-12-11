# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# The out-of-tree build of powervr-t8015.ko (Kbuild has the objects):
#
#   make KERNEL_SRC=<configured kernel tree> [O=<its build directory>]
#   make KERNEL_SRC=... modules_install [INSTALL_MOD_PATH=...]
#
# LineageOS's kernel build calls modules and modules_install with KERNEL_SRC
# set (TARGET_KERNEL_EXT_MODULES, as for linux-apfs-rw). The kernel needs
# DRM, DRM_GEM_SHMEM_HELPER, DRM_SCHED, DRM_GPUVM, DRM_EXEC, APPLE_RTKIT
# and the Apple mailbox (docs/ANDROID-GPU.md, stage 2).

KERNELRELEASE ?= $(shell uname -r)
KERNEL_SRC    ?= /lib/modules/$(KERNELRELEASE)/build
PWD           := $(shell pwd)

default modules:
	$(MAKE) -C $(KERNEL_SRC) M=$(PWD) modules
modules_install:
	$(MAKE) -C $(KERNEL_SRC) M=$(PWD) modules_install
clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(PWD) clean
