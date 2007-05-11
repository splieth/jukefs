#
# kbuild for jukefs.ko (2.6.20)
# other kernel tree: make KDIR=/usr/src/linux-2.6.20
#

ifneq ($(KERNELRELEASE),)

obj-m := jukefs.o
EXTRA_CFLAGS += -I$(src)/../include

else

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

install: modules
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

clean:
	rm -rf *.o *.ko *.mod.c .*.cmd .tmp_versions Module.symvers

endif
