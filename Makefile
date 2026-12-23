# SPDX-License-Identifier: LGPL-2.1-or-later
PREFIX  ?= /usr/local
CFLAGS  ?= -O3 -g -fno-tree-vectorize
HARDEN   = -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
WARN     = -Wall -Wno-parentheses -Wno-switch -Wno-unused-const-variable -Wno-char-subscripts \
           -Wno-pointer-sign -Werror=format-security -Werror=implicit-function-declaration -Werror=return-type

# libsautil (a part of FFmpeg's libavutil) has one config per CPU
MACHINE ?= $(shell $(CC) -dumpmachine | cut -d- -f1)
CPU      = $(if $(filter x86_64,$(MACHINE)),x64,$(if $(filter aarch64,$(MACHINE)),arm64,$(if \
           $(filter arm%,$(MACHINE)),arm,$(if $(filter i%86,$(MACHINE)),ia32,$(MACHINE)))))

INC      = -Isrc -Ilibs -Ilibs/libsautil/configs/linux/$(CPU) -Ilibs/libsacdvfs/include -Ilibs/libsacdvfs/src \
           -Ilibs/libsacd/include -Ilibs/libsacd/src -Ilibs/libdst/include -Ilibs/id3dev/include -Ilibs/id3dev \
           $(patsubst %,-Ilibs/id3dev/id3dependencies/%/include,ByteStream HashTableLib LinkedListLib) \
           $(shell pkg-config --cflags fuse3)
DEFS     = -D_FILE_OFFSET_BITS=64 -DSACD_NO_PS3DRIVE
LDLIBS   = $(shell pkg-config --libs fuse3) -lm -lpthread

SRC     := $(shell find src libs -name '*.c' | LC_ALL=C sort)
OBJ      = $(SRC:%.c=build/%.o)

sacd-iso-vfs: $(OBJ)
	$(CC) $(HARDEN) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

build/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -std=gnu17 $(HARDEN) $(CFLAGS) $(WARN) $(DEFS) $(INC) -MMD -MP -c -o $@ $<

-include $(OBJ:.o=.d)

install: sacd-iso-vfs
	install -d -m 0755 $(DESTDIR)$(PREFIX)/bin $(DESTDIR)/etc/systemd/system
	install -m 0755 sacd-iso-vfs $(DESTDIR)$(PREFIX)/bin/sacd-iso-vfs
	# scripts and units name /usr/local/bin; write the real PREFIX into the installed copies
	set -e; for f in sacd-iso-vfs-sources sacd-iso-vfs-guard; do \
		sed 's#/usr/local/bin#$(PREFIX)/bin#g' $$f > $(DESTDIR)$(PREFIX)/bin/$$f && chmod 0755 $(DESTDIR)$(PREFIX)/bin/$$f; done
	set -e; for f in sacd-iso-vfs@.service sacd-iso-vfs.target sacd-iso-vfs-guard.service sacd-iso-vfs-guard.timer; do \
		sed 's#/usr/local/bin#$(PREFIX)/bin#g' systemd/$$f > $(DESTDIR)/etc/systemd/system/$$f && chmod 0644 $(DESTDIR)/etc/systemd/system/$$f; done
	install -d -m 0755 $(DESTDIR)/etc/sacd-iso-vfs $(DESTDIR)/mnt/sacd-iso-vfs
	[ -f $(DESTDIR)/etc/sacd-iso-vfs/sacd-iso-vfs.conf ] || \
		install -m 0644 sacd-iso-vfs.conf.example $(DESTDIR)/etc/sacd-iso-vfs/sacd-iso-vfs.conf

# stops every instance, removes binaries, units (and drop-ins) and runtime files; keeps config and
# names. With DESTDIR only the staged files are removed: the running system is left alone.
uninstall:
	if [ -z "$(DESTDIR)" ]; then \
		units=$$( { systemctl list-units --all --plain --no-legend 'sacd-iso-vfs@*.service' | awk '{print $$1}'; \
			ls /etc/systemd/system/*.wants/ 2>/dev/null | grep '^sacd-iso-vfs@..*\.service$$'; } | sort -u); \
		systemctl disable --now sacd-iso-vfs-guard.timer sacd-iso-vfs.target; \
		systemctl stop sacd-iso-vfs-guard.service 'sacd-iso-vfs@*.service'; \
		for u in $$units; do systemctl disable "$$u"; done; \
	fi; true
	rm -rf $(DESTDIR)/etc/systemd/system/sacd-iso-vfs.target.wants
	rm -f $(DESTDIR)$(PREFIX)/bin/sacd-iso-vfs $(DESTDIR)$(PREFIX)/bin/sacd-iso-vfs-sources \
		$(DESTDIR)$(PREFIX)/bin/sacd-iso-vfs-guard
	rm -f $(DESTDIR)/etc/systemd/system/sacd-iso-vfs@.service $(DESTDIR)/etc/systemd/system/sacd-iso-vfs.target \
		$(DESTDIR)/etc/systemd/system/sacd-iso-vfs-guard.service $(DESTDIR)/etc/systemd/system/sacd-iso-vfs-guard.timer
	rm -rf $(DESTDIR)/etc/systemd/system/sacd-iso-vfs@.service.d
	if [ -z "$(DESTDIR)" ]; then \
		systemctl daemon-reload; \
		rm -f /run/sacd-iso-vfs.sources /run/sacd-iso-vfs-sources.lock \
			/run/sacd-iso-vfs-guard.json /run/sacd-iso-vfs-guard.lock /run/sacd-iso-vfs-guard.prune; \
	fi; true
	-rmdir $(DESTDIR)/mnt/sacd-iso-vfs/* $(DESTDIR)/mnt/sacd-iso-vfs 2>/dev/null

clean:
	rm -rf build sacd-iso-vfs

.PHONY: install uninstall clean
