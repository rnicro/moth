# moth - Wayland application launcher
# See LICENSE file for copyright and license details.
.POSIX:

VERSION = 1.0

PKG_CONFIG = pkg-config

PREFIX    = /usr/local
MANPREFIX = $(PREFIX)/share/man

PKGS = fcft pixman-1 wayland-client xkbcommon
INCS != $(PKG_CONFIG) --cflags $(PKGS)
LIBS != $(PKG_CONFIG) --libs $(PKGS)

MOTHCPPFLAGS = -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -DVERSION=\"$(VERSION)\"
MOTHCFLAGS   = -O2 -pedantic -Wall $(INCS) $(MOTHCPPFLAGS) $(CFLAGS)
LDLIBS     = $(LIBS)

PROTO = wlr-layer-shell-unstable-v1-protocol.h xdg-activation-v1-protocol.h xdg-shell-protocol.h
SRC = moth.c $(PROTO:.h=.c)
OBJ = $(SRC:.c=.o)

all: moth

.c.o:
	$(CC) -o $@ $(MOTHCFLAGS) -c $<

config.h: config.def.h
	cp config.def.h $@

moth.o: config.h drwl.h bufpool.h wlr-layer-shell-unstable-v1-protocol.h xdg-activation-v1-protocol.h
wlr-layer-shell-unstable-v1-protocol.o: wlr-layer-shell-unstable-v1-protocol.h xdg-shell-protocol.h
xdg-activation-v1-protocol.o: xdg-activation-v1-protocol.h
xdg-shell-protocol.o: xdg-shell-protocol.h

moth: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

WAYLAND_PROTOCOLS != $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols
WAYLAND_SCANNER   != $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner

xdg-activation-v1-protocol.h: $(WAYLAND_PROTOCOLS)/staging/xdg-activation/xdg-activation-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@
xdg-activation-v1-protocol.c: $(WAYLAND_PROTOCOLS)/staging/xdg-activation/xdg-activation-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@
xdg-shell-protocol.h: $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
	$(WAYLAND_SCANNER) client-header $< $@
xdg-shell-protocol.c: $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
	$(WAYLAND_SCANNER) private-code $< $@
wlr-layer-shell-unstable-v1-protocol.h: wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@
wlr-layer-shell-unstable-v1-protocol.c: wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

clean:
	rm -f moth $(OBJ) $(PROTO:.h=.c) $(PROTO)

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	cp -f moth $(DESTDIR)$(PREFIX)/bin
	chmod 755 $(DESTDIR)$(PREFIX)/bin/moth
	mkdir -p $(DESTDIR)$(MANPREFIX)/man1
	sed "s/VERSION/$(VERSION)/g" < moth.1 > $(DESTDIR)$(MANPREFIX)/man1/moth.1
	chmod 644 $(DESTDIR)$(MANPREFIX)/man1/moth.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/moth \
		$(DESTDIR)$(MANPREFIX)/man1/moth.1

.PHONY: all clean install uninstall
