VERSION     := 0.1.0

PREFIX      ?= /usr/local
BINDIR      ?= $(PREFIX)/bin
MANDIR      ?= $(PREFIX)/share/man/man1
PAMDIR      ?= /etc/pam.d
COMPDIR     ?= $(PREFIX)/share/bash-completion/completions
PAM_SERVICE ?= xhaze

PKG_CONFIG  ?= pkg-config
PKGS        := xcb xcb-xinput xcb-xkb xkbcommon xkbcommon-x11

# Required flags live in X* variables, so overriding CFLAGS never drops them.
CFLAGS      ?= -O2 -g
XCFLAGS     := -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes \
               -fstack-protector-strong -fstack-clash-protection -fPIE
XCPPFLAGS   := -D_GNU_SOURCE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 \
               -DXHAZE_VERSION=\"$(VERSION)\" -DXHAZE_PAM_SERVICE=\"$(PAM_SERVICE)\" \
               $(shell $(PKG_CONFIG) --cflags $(PKGS))
XLDFLAGS    := -pie -Wl,-z,relro,-z,now -Wl,--as-needed
XLDLIBS     := $(shell $(PKG_CONFIG) --libs $(PKGS)) -lpam

SRC         := $(wildcard src/*.c)
HDR         := $(wildcard src/*.h)
OBJ         := $(SRC:.c=.o)

all: xhaze

xhaze: $(OBJ)
	$(CC) $(XCFLAGS) $(CFLAGS) $(XLDFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(XLDLIBS) $(LDLIBS)

src/%.o: src/%.c $(HDR) Makefile
	$(CC) $(XCPPFLAGS) $(CPPFLAGS) $(XCFLAGS) $(CFLAGS) -c -o $@ $<

# Test binary with sanitizers and a throwaway PAM service: never install it.
xhaze-test: $(SRC) $(HDR) Makefile
	$(CC) $(XCPPFLAGS) -UXHAZE_PAM_SERVICE -DXHAZE_PAM_SERVICE=\"xhaze-test\" -DXHAZE_TEST -DAUTH_TIMEOUT_MS=5000 \
		$(CPPFLAGS) $(XCFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		$(XLDFLAGS) $(LDFLAGS) -o $@ $(SRC) $(XLDLIBS) $(LDLIBS)

tests/probe: tests/probe.c Makefile
	$(CC) $(XCPPFLAGS) $(CPPFLAGS) $(XCFLAGS) $(CFLAGS) $(XLDFLAGS) $(LDFLAGS) -o $@ $< \
		$(shell $(PKG_CONFIG) --libs xcb xcb-xinput)

tests/typing: tests/typing.c src/keys.c src/keys.h Makefile
	$(CC) $(XCPPFLAGS) $(CPPFLAGS) $(XCFLAGS) $(CFLAGS) -fsanitize=address,undefined \
		$(XLDFLAGS) $(LDFLAGS) -o $@ tests/typing.c src/keys.c $(XLDLIBS) $(LDLIBS)

tests/blur: tests/blur.c src/blur.c src/blur.h Makefile
	$(CC) $(XCPPFLAGS) $(CPPFLAGS) $(XCFLAGS) $(CFLAGS) -fsanitize=address,undefined \
		$(XLDFLAGS) $(LDFLAGS) -o $@ tests/blur.c src/blur.c $(LDLIBS)

check: xhaze-test tests/probe tests/typing tests/blur
	tests/typing
	tests/blur
	tests/run.sh

install: xhaze
	install -Dm755 xhaze $(DESTDIR)$(BINDIR)/xhaze
	install -Dm644 xhaze.1 $(DESTDIR)$(MANDIR)/xhaze.1
	install -Dm644 completions/xhaze $(DESTDIR)$(COMPDIR)/xhaze
	install -Dm644 pam/xhaze $(DESTDIR)$(PAMDIR)/$(PAM_SERVICE)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/xhaze $(DESTDIR)$(MANDIR)/xhaze.1 \
		$(DESTDIR)$(PAMDIR)/$(PAM_SERVICE) $(DESTDIR)$(COMPDIR)/xhaze

FORMAT_SRC  := $(SRC) $(HDR) tests/blur.c tests/probe.c tests/typing.c

format:
	clang-format -i $(FORMAT_SRC)

format-check:
	clang-format --dry-run --Werror $(FORMAT_SRC)

clean:
	rm -f xhaze xhaze-test tests/probe tests/typing tests/blur $(OBJ)

.PHONY: all check format format-check install uninstall clean
