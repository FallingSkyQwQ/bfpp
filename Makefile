CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -pedantic

WINDOWS := $(filter Windows_NT,$(OS))$(findstring mingw,$(MAKE_HOST))
ifneq ($(WINDOWS),)
BIN := bfpp.exe
PYTHON ?= python
ifeq ($(origin CC),default)
CC := gcc
endif
else
BIN := bfpp
PYTHON ?= python3
endif

.PHONY: all test bench clean

all: $(BIN)

$(BIN): bfpp.c
	$(CC) $(CFLAGS) -o $@ $<

test: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN)

bench: $(BIN)
	$(PYTHON) tests/benchmark.py ./$(BIN)

clean:
	$(PYTHON) -c "from pathlib import Path; [p.unlink() for p in [Path('$(BIN)'), *Path('examples').glob('*.bfc')] if p.is_file()]"
