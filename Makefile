# benchmemtime - builds on Linux and macOS, where each method file compiles
# only the code of its system
#
# SPDX-License-Identifier: GPL-3.0-or-later

CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers \
    -Wmissing-prototypes -Wpointer-arith -Wwrite-strings
PREFIX ?= /usr/local

SRC = benchmemtime.c method_cgroup.c method_pss.c method_footprint.c

.PHONY: all clean check install

all: benchmemtime

benchmemtime: $(SRC) benchmemtime.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ $(SRC)

testa: testa.c
	$(CC) $(CFLAGS) -o $@ testa.c

# METHOD selects the method tested, e.g., make check METHOD=pss
check: benchmemtime testa
	METHOD=$(METHOD) sh test.sh

install: benchmemtime
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 benchmemtime $(DESTDIR)$(PREFIX)/bin

clean:
	rm -rf benchmemtime testa *.dSYM
