#
# make builds everything, sudo make install installs, sudo make test tests.
# make tools only builds mkfs.jukefs and jukehttpd
#

KDIR	?= /lib/modules/$(shell uname -r)/build
PREFIX	?= /usr/local

all: module tools

module:
	$(MAKE) -C kernel KDIR=$(KDIR)

tools:
	$(MAKE) -C mkfs
	$(MAKE) -C httpd

install: all
	$(MAKE) -C kernel KDIR=$(KDIR) install
	$(MAKE) -C mkfs PREFIX=$(PREFIX) install
	$(MAKE) -C httpd PREFIX=$(PREFIX) install
	install -m 755 scripts/jukefs-update.sh $(DESTDIR)$(PREFIX)/sbin/

test: all
	tests/run-tests.sh kernel/jukefs.ko

clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C mkfs clean
	$(MAKE) -C httpd clean

.PHONY: all module tools install test clean
