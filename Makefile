CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra
PREFIX  ?= /usr/local
INPUT_H ?= /usr/include/linux/input-event-codes.h

SRC = src/main.c src/config.c src/keys.c src/input.c

build/key_listener: $(SRC) src/key_listener.h build/keynames.h
	$(CC) $(CFLAGS) -Ibuild -o $@ $(SRC) $(LDFLAGS)

# Key and switch name tables (KEY_A -> 30, SW_LID -> 0, ...) from the kernel headers.
build/keynames.h: $(INPUT_H) Makefile
	@mkdir -p build
	awk '$$1 == "#define" && $$2 !~ /_(MAX|CNT)$$/ && $$3 ~ /^(0x[0-9a-fA-F]+|[0-9]+)$$/ { \
	         line = sprintf("\t{\"%s\", %s},\n", $$2, $$3) } \
	     $$2 ~ /^(KEY|BTN)_/ && line { keys = keys line } \
	     $$2 ~ /^SW_/ && line { sws = sws line } \
	     { line = "" } \
	     END { printf "static const struct { const char *name; int code; } key_table[] = {\n%s};\n", keys; \
	           printf "static const struct { const char *name; int code; } sw_table[] = {\n%s};\n", sws }' $< > $@

install: build/key_listener
	install -Dm755 build/key_listener $(DESTDIR)$(PREFIX)/bin/key_listener

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/key_listener

clean:
	rm -rf build

.PHONY: install uninstall clean
