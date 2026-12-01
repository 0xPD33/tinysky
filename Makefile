PREFIX ?= /usr/local
# x86-64-v3 needs a CPU with AVX2 (2013 or later). It halves the frame time.
CFLAGS ?= -O3 -march=x86-64-v3 -fno-math-errno -fno-trapping-math -Wall

WP := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
WLR := $(shell pkg-config --variable=pkgdatadir wlr-protocols)
PROTOCOLS := layer-shell xdg-shell viewporter

xml-layer-shell := $(WLR)/unstable/wlr-layer-shell-unstable-v1.xml
xml-xdg-shell := $(WP)/stable/xdg-shell/xdg-shell.xml
xml-viewporter := $(WP)/stable/viewporter/viewporter.xml

tinysky: tinysky.c stars.h $(PROTOCOLS:=.h) $(PROTOCOLS:=.c)
	$(CC) $(CFLAGS) -o $@ tinysky.c $(PROTOCOLS:=.c) $(shell pkg-config --cflags --libs wayland-client) -lm

$(PROTOCOLS:=.h): %.h:
	wayland-scanner client-header $(xml-$*) $@

$(PROTOCOLS:=.c): %.c:
	wayland-scanner private-code $(xml-$*) $@

install: tinysky
	install -Dm755 tinysky $(DESTDIR)$(PREFIX)/bin/tinysky

clean:
	rm -f tinysky $(PROTOCOLS:=.h) $(PROTOCOLS:=.c)

.PHONY: install clean
