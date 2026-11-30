CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
PREFIX ?= /usr/local
DESTDIR ?=

.PHONY: all install clean

all: xvcserver

xvcserver: xvcserver.c
	$(CC) $(CFLAGS) -o $@ $<

install: xvcserver
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 xvcserver $(DESTDIR)$(PREFIX)/bin/xvcserver
	install -d $(DESTDIR)/etc/systemd/system
	install -m 644 xvcserver.service $(DESTDIR)/etc/systemd/system/xvcserver.service

clean:
	rm -f xvcserver
