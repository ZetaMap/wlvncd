P := openssl jansson
CFLAGS ?= -O2 -Wall
wlvncd: wlvncd.c
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $P) $< -o $@ $(shell pkg-config --libs $P) -lpam

install: wlvncd
	install -Dt $(DESTDIR)/usr/local/libexec wlvncd sddm-bridge
	install -Dm644 -t $(DESTDIR)/etc/systemd/system wlvncd.socket wlvncd@.service
	install -Dm644 wlvnc.pam $(DESTDIR)/etc/pam.d/wlvnc
	install -Dm644 wlvncd.sysusers $(DESTDIR)/usr/lib/sysusers.d/wlvncd.conf
	install -Dm644 wlvncd.tmpfiles $(DESTDIR)/usr/lib/tmpfiles.d/wlvncd.conf
	install -dm755 $(DESTDIR)/etc/wlvnc
	[ -e $(DESTDIR)/etc/wlvnc/conf ] || install -m644 conf $(DESTDIR)/etc/wlvnc/conf
	[ -e $(DESTDIR)/etc/wlvnc/greeter.sway ] || install -m644 greeter.sway $(DESTDIR)/etc/wlvnc/greeter.sway
	[ -s $(DESTDIR)/etc/wlvnc/key.pem ] || (umask 077; openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 \
		-nodes -days 3650 -subj /CN=$$(hostname) -addext subjectAltName=DNS:$$(hostname),DNS:localhost \
		-keyout $(DESTDIR)/etc/wlvnc/key.pem -out $(DESTDIR)/etc/wlvnc/cert.pem)

.PHONY: install
