CC ?= cc
CFLAGS ?= -O2 -g
CPPFLAGS += -D_GNU_SOURCE -Isrc
WARN = -std=c11 -Wall -Wextra -Wformat=2 -Wshadow
LDLIBS += -lblkid -lmount -luuid
CORE = src/formats.c src/table.c src/helpers.c src/volumes.c src/rewrite.c src/boot.c
MODULES = $(DESTDIR)/usr/lib/dracut/modules.d

fsmorph: src/main.c $(CORE) src/fsmorph.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

tests/check: tests/check.c $(CORE) src/fsmorph.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

.PHONY: install test clean
install: fsmorph
	install -Dm755 fsmorph "$(DESTDIR)/usr/bin/fsmorph"
	install -Dm644 fsmorph-import@.service "$(DESTDIR)/usr/lib/systemd/system/fsmorph-import@.service"
	install -Dm755 dracut/image-module-setup.sh "$(MODULES)/93fsmorphimage/module-setup.sh"
	install -Dm755 dracut/module-setup.sh "$(MODULES)/91fsmorph/module-setup.sh"
	install -Dm755 dracut/fsmorph.sh "$(MODULES)/91fsmorph/fsmorph.sh"
	install -Dm755 99-fsmorph.install "$(DESTDIR)/usr/lib/kernel/install.d/99-fsmorph.install"
	install -Dm755 dracut/zfs-module-setup.sh "$(MODULES)/92fsmorphzfs/module-setup.sh"

test: fsmorph tests/check
	./tests/check
	./tests/cli.sh

clean:
	rm -f fsmorph tests/check
