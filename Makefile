BLOOD ?= $(shell command -v blood 2>/dev/null || echo "$(HOME)/.blood/toolchains/v0.0.26/blood")

.PHONY: all check test benchmark clean
all: build/keyhopper build/keyhopper-recv

build/keyhopper: package.blood $(wildcard src/*.blood) src/linux.c
	mkdir -p build
	$(BLOOD) build --release -o $@

build/keyhopper-recv: build/keyhopper
	ln -f $< $@

check:
	$(BLOOD) check
	$(BLOOD) lint
	$(BLOOD) test

test: all check
	python3 tests/lab.py

benchmark: all
	python3 tests/lab.py --benchmark

clean:
	rm -f build/keyhopper build/keyhopper-recv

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
