# SPDX-License-Identifier: GPL-2.0-only
obj-m := uniwill_ec.o

# DKMS sets KERNELRELEASE when it rebuilds for another kernel; plain "make"
# falls back to the running one.
KVER ?= $(if $(KERNELRELEASE),$(KERNELRELEASE),$(shell uname -r))
KDIR ?= /lib/modules/$(KVER)/build

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
