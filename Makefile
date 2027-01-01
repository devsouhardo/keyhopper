BLOOD ?= $(shell command -v blood 2>/dev/null || echo "$(HOME)/.blood/toolchains/v0.0.26/blood")
ifeq ($(shell uname -s),Darwin)
FRAMEWORKS := $(foreach f,AppKit ApplicationServices Carbon CoreFoundation IOKit,-framework $(f))
endif

.PHONY: all check test benchmark clean
all: build/keyhopper build/keyhopper-recv

build/keyhopper: package.blood $(wildcard src/*.blood) $(wildcard src/*.c src/*.h)
	mkdir -p build
	$(BLOOD) build --release -o $@

build/keyhopper-recv: build/keyhopper
	ln -f $< $@

check:
	$(BLOOD) check
	$(BLOOD) lint
	$(BLOOD) test

# Backend checks which need no sandbox. They also run on macOS.
.PHONY: test-native
test-native:
	mkdir -p build
	$(CC) -std=gnu11 -Wall -o build/input-test tests/input.c -lm
	$(CC) -std=gnu11 -Wall -o build/posix-test tests/posix.c $(FRAMEWORKS)
	build/input-test
	build/posix-test
ifneq ($(FRAMEWORKS),)
	$(CC) -std=gnu11 -Wall -o build/macos-test tests/macos.c $(FRAMEWORKS)
	build/macos-test
endif

test: all check test-native
	python3 tests/lab.py

benchmark: all
	python3 tests/lab.py --benchmark

clean:
	rm -f build/keyhopper build/keyhopper-recv build/input-test build/posix-test build/macos-test

.PHONY: benchmark-transports
benchmark-transports: all
	python3 tests/lab.py --transports

.PHONY: benchmark-delay
benchmark-delay: all
	python3 tests/lab.py --transports --delay

.PHONY: benchmark-input
benchmark-input: all
	python3 tests/lab.py --input --delay

.PHONY: benchmark-power
benchmark-power: all
	python3 tests/lab.py --power
