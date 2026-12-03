CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror
LDLIBS ?= -lm

all: gk3pend

gk3pend: gk3pend.c solver.h
	$(CC) $(CFLAGS) -o $@ gk3pend.c $(LDLIBS)

install: gk3pend
	install -Dm755 gk3pend $(DESTDIR)/usr/local/bin/gk3pend
	install -Dm644 gk3pend.service $(DESTDIR)/etc/systemd/system/gk3pend.service

clean:
	rm -f gk3pend

.PHONY: all install clean
