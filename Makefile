# SPDX-License-Identifier: GPL-3.0-or-later
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
PKGS     = fuse3 wavpack opusfile libavformat libavcodec libavutil
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))   # separate: `make CFLAGS=...` must not drop it
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lmpcdec -lm -lpthread

audio-format-vfs: audio-format-vfs.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(PKG_CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: audio-format-vfs
	install -d -m 0755 $(DESTDIR)$(PREFIX)/bin $(DESTDIR)/etc/systemd/system
	install -m 0755 audio-format-vfs $(DESTDIR)$(PREFIX)/bin/audio-format-vfs
	# scripts and units name /usr/local/bin; write the real PREFIX into the installed copies
	set -e; for f in audio-format-vfs-sources audio-format-vfs-guard; do \
		sed 's#/usr/local/bin#$(PREFIX)/bin#g' $$f > $(DESTDIR)$(PREFIX)/bin/$$f && chmod 0755 $(DESTDIR)$(PREFIX)/bin/$$f; done
	set -e; for f in audio-format-vfs@.service audio-format-vfs.target audio-format-vfs-guard.service audio-format-vfs-guard.timer; do \
		sed 's#/usr/local/bin#$(PREFIX)/bin#g' systemd/$$f > $(DESTDIR)/etc/systemd/system/$$f && chmod 0644 $(DESTDIR)/etc/systemd/system/$$f; done
	install -d -m 0755 $(DESTDIR)/etc/audio-format-vfs $(DESTDIR)/mnt/audio-format-vfs
	[ -f $(DESTDIR)/etc/audio-format-vfs/audio-format-vfs.conf ] || \
		install -m 0644 audio-format-vfs.conf.example $(DESTDIR)/etc/audio-format-vfs/audio-format-vfs.conf

# stops every instance, removes binaries, units (and drop-ins) and runtime files; keeps config, names
# and cache. With DESTDIR only the staged files are removed: the running system is left alone.
uninstall:
	if [ -z "$(DESTDIR)" ]; then \
		units=$$( { systemctl list-units --all --plain --no-legend 'audio-format-vfs@*.service' | awk '{print $$1}'; \
			ls /etc/systemd/system/*.wants/ 2>/dev/null | grep '^audio-format-vfs@..*\.service$$'; } | sort -u); \
		systemctl disable --now audio-format-vfs-guard.timer audio-format-vfs.target; \
		systemctl stop audio-format-vfs-guard.service 'audio-format-vfs@*.service'; \
		for u in $$units; do systemctl disable "$$u"; done; \
	fi; true
	rm -rf $(DESTDIR)/etc/systemd/system/audio-format-vfs.target.wants
	rm -f $(DESTDIR)$(PREFIX)/bin/audio-format-vfs $(DESTDIR)$(PREFIX)/bin/audio-format-vfs-sources \
		$(DESTDIR)$(PREFIX)/bin/audio-format-vfs-guard
	rm -f $(DESTDIR)/etc/systemd/system/audio-format-vfs@.service $(DESTDIR)/etc/systemd/system/audio-format-vfs.target \
		$(DESTDIR)/etc/systemd/system/audio-format-vfs-guard.service $(DESTDIR)/etc/systemd/system/audio-format-vfs-guard.timer
	rm -rf $(DESTDIR)/etc/systemd/system/audio-format-vfs@.service.d
	if [ -z "$(DESTDIR)" ]; then \
		systemctl daemon-reload; \
		rm -f /run/audio-format-vfs.sources /run/audio-format-vfs-sources.lock \
			/run/audio-format-vfs-guard.json /run/audio-format-vfs-guard.lock /run/audio-format-vfs-guard.prune; \
	fi; true
	-rmdir $(DESTDIR)/mnt/audio-format-vfs/* $(DESTDIR)/mnt/audio-format-vfs 2>/dev/null

clean:
	rm -f audio-format-vfs

.PHONY: install uninstall clean
