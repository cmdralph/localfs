# localfs — zero-dependency local static file server
#
#   make              optimised build  -> ./localfs
#   make debug        ASan + UBSan     -> ./localfs-debug
#   make test         build + run tests/test.sh
#   make install      install to $(PREFIX)/bin (default /usr/local)
#   make clean

CC      ?= cc
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
DESTDIR ?=

BIN     ?= localfs
BUILD   ?= build/release

SRC     := $(wildcard src/*.c)
OBJ     := $(patsubst src/%.c,$(BUILD)/%.o,$(SRC))
DEP     := $(OBJ:.o=.d)

WARN    := -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes \
           -Wmissing-prototypes -Wno-unused-parameter -Wvla
OPT     ?= -O2
# CFLAGS / LDFLAGS are yours to extend from the command line (e.g. -Werror);
# the flags the build depends on live in ALL_CFLAGS / ALL_LDFLAGS.
CFLAGS  ?=
LDFLAGS ?=
ALL_CFLAGS  := -std=c11 $(WARN) -pthread -MMD -MP $(OPT) $(CFLAGS)
ALL_LDFLAGS := -pthread $(LDFLAGS)

.PHONY: all debug test clean install uninstall

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(ALL_CFLAGS) $(OBJ) -o $@ $(ALL_LDFLAGS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(BUILD):
	@mkdir -p $@

debug:
	@$(MAKE) --no-print-directory BIN=localfs-debug BUILD=build/debug \
		OPT="-O1 -g3 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined" \
		LDFLAGS="-fsanitize=address,undefined $(LDFLAGS)"

test: $(BIN)
	@LOCALFS_BIN=./$(BIN) bash tests/test.sh

install: $(BIN)
	install -d "$(DESTDIR)$(BINDIR)"
	install -m 0755 $(BIN) "$(DESTDIR)$(BINDIR)/$(BIN)"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/$(BIN)"

clean:
	rm -rf build localfs localfs-debug

-include $(DEP)
