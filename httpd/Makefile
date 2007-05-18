# jukehttpd

CC	?= gcc
CFLAGS	?= -O2 -g
CFLAGS	+= -std=gnu89 -Wall -W -Wno-unused-parameter -Wno-sign-compare \
	   -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
PREFIX	?= /usr/local

jukehttpd: jukehttpd.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ jukehttpd.c

install: jukehttpd
	install -d $(DESTDIR)$(PREFIX)/sbin
	install -m 755 jukehttpd $(DESTDIR)$(PREFIX)/sbin/

clean:
	rm -f jukehttpd
