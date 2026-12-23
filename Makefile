PREFIX ?= /usr/local
CFLAGS ?= -O2 -g
VERSION ?= 0.3.0
ARCH ?= $(patsubst aarch64,arm64,$(patsubst x86_64,amd64,$(shell uname -m)))

LIBS := pangocairo libvncserver libvncclient xkbcommon
override CFLAGS += -std=gnu17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
override CPPFLAGS += -DPREFIX='"$(PREFIX)"' -Isrc $(shell pkg-config --cflags $(LIBS)) \
  $(shell pkg-config --atleast-version=0.9.15 libvncclient && echo -DHAS_UTF8_CLIPBOARD)
override LDLIBS += $(shell pkg-config --libs $(LIBS)) -lpam

SOURCES := $(wildcard src/*.c)
FILES := $(SOURCES) src/wlvncd.h Makefile

all: build/wlvncd build/wlvncd@.service

build/wlvncd: $(FILES) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(SOURCES) -o $@ $(LDLIBS)

build/wlvncd@.service: data/wlvncd@.service.in Makefile | build
	sed 's|@PREFIX@|$(PREFIX)|' $< >$@

build:
	mkdir -p $@

install: all
	install -Dt $(DESTDIR)$(PREFIX)/libexec build/wlvncd data/wlvnc-session
	install -Dm644 -t $(DESTDIR)$(PREFIX)/lib/systemd/system data/wlvncd.socket build/wlvncd@.service
	install -Dm644 data/wlvncd.sysusers $(DESTDIR)$(PREFIX)/lib/sysusers.d/wlvncd.conf
	install -Dm644 data/wlvnc.pam $(DESTDIR)/etc/pam.d/wlvnc
	[ -e $(DESTDIR)/etc/wlvnc/conf ] || install -Dm644 data/conf $(DESTDIR)/etc/wlvnc/conf

# Need https://nfpm.goreleaser.com, and to be run on the target distribution as the program is built for its libraries
deb rpm archlinux:
	$(MAKE) -B all PREFIX=/usr LDFLAGS=-s
	VERSION=$(VERSION) ARCH=$(ARCH) LIBC=$(lastword $(shell getconf GNU_LIBC_VERSION)) nfpm package -p $@ -t build

# The frontend alone, with sanitizers. Python plays the client, the manager and wayvnc, so neither root nor systemd is
# needed.
build/frontend-test: $(FILES) | build
	printf '#include "wlvncd.h"\nint main(void) { initServer(); serve(3, true); }' | $(CC) $(CPPFLAGS) $(CFLAGS) \
		-fsanitize=address,undefined -fno-sanitize-recover=all $(filter-out src/manager.c, $(SOURCES)) -xc - -o $@ $(LDLIBS)

check: all build/frontend-test
	python3 -B tests/frontend.py build/frontend-test

.PHONY: all install check deb rpm archlinux
