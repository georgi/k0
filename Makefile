CC ?= cc
CFLAGS ?= -O2 -std=c99 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers

all: build/k0

build/k0_rt_embed.h: src/k0_rt.h
	mkdir -p build
	(cd src && xxd -i k0_rt.h) > $@

build/k0: src/k0.c build/k0_rt_embed.h
	$(CC) $(CFLAGS) -Ibuild -o $@ src/k0.c

test: build/k0
	sh tests/run.sh

install: build/k0
	install -m 755 build/k0 /usr/local/bin/k0

clean:
	rm -rf build

.PHONY: all test install clean
