# Author: aaronamk
# Copyright (c) 2021 Aaron Klein
# Copyright (c) 2026 The Silver Age

PREFIX ?= /usr/local
CC ?= cc
CFLAGS ?= -O2 -Wall -std=c99
CPPFLAGS ?= -I/usr/include/libevdev-1.0
LDLIBS ?= -levdev

hkd: hkd.c config.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ hkd.c $(LDLIBS)

all: hkd

install: hkd
	mkdir -p ${DESTDIR}${PREFIX}/bin
	cp -f hkd ${DESTDIR}${PREFIX}/bin
	chmod 755 ${DESTDIR}${PREFIX}/bin/hkd

uninstall:
	$(RM) ${DESTDIR}${PREFIX}/bin/hkd

clean:
	$(RM) hkd

.PHONY: all install uninstall clean
