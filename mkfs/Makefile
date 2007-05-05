# mkfs.jukefs

CC	?= gcc
CFLAGS	?= -O2 -g
CFLAGS	+= -std=gnu89 -Wall -W -Wno-unused-parameter -Wno-sign-compare \
	   -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I../include
PREFIX	?= /usr/local

mkfs.jukefs: mkfs.jukefs.o id3.o
	$(CC) $(LDFLAGS) -o $@ mkfs.jukefs.o id3.o

mkfs.jukefs.o: mkfs.jukefs.c id3.h ../include/jukefs_fs.h
id3.o: id3.c id3.h

install: mkfs.jukefs
	install -d $(DESTDIR)$(PREFIX)/sbin
	install -m 755 mkfs.jukefs $(DESTDIR)$(PREFIX)/sbin/

clean:
	rm -f mkfs.jukefs *.o
