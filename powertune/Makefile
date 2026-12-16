CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
PREFIX  ?= /usr/local
SUDO_GROUP ?= sudo

NCURSES_CFLAGS := $(shell pkg-config --cflags ncursesw 2>/dev/null)
NCURSES_LIBS   := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -lncurses)

all: powertune powertune-tui powertune.service

powertune: powertune.c core.c core.h
	$(CC) $(CFLAGS) -o $@ powertune.c core.c

powertune-tui: tui.c core.c core.h
	$(CC) $(CFLAGS) $(NCURSES_CFLAGS) -o $@ tui.c core.c $(NCURSES_LIBS)

powertune.service: powertune.service.in
	sed 's|@PREFIX@|$(PREFIX)|g' $< > $@

powertune.sudoers: powertune.sudoers.in
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@SUDO_GROUP@|$(SUDO_GROUP)|g' $< > $@

install: all
	install -Dm755 powertune $(DESTDIR)$(PREFIX)/bin/powertune
	install -Dm755 powertune-tui $(DESTDIR)$(PREFIX)/bin/powertune-tui
	install -Dm644 powertune.service $(DESTDIR)/etc/systemd/system/powertune.service

# Optional: password-less mode switching for the $(SUDO_GROUP) group
# (use SUDO_GROUP=wheel on Arch/Fedora).
install-sudoers: powertune.sudoers
	visudo -cf powertune.sudoers
	install -Dm440 powertune.sudoers $(DESTDIR)/etc/sudoers.d/powertune

uninstall:
	rm -f $(DESTDIR)/etc/sudoers.d/powertune
	rm -f $(DESTDIR)$(PREFIX)/bin/powertune
	rm -f $(DESTDIR)$(PREFIX)/bin/powertune-tui
	rm -f $(DESTDIR)/etc/systemd/system/powertune.service

test:
	$(MAKE) -C tests test CC="$(CC)" CFLAGS="$(CFLAGS)"

clean:
	rm -f powertune powertune-tui powertune.sudoers

.PHONY: all install install-sudoers uninstall test clean
