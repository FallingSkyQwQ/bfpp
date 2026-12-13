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

SOURCES := $(wildcard src/*.c)
OBJECTS := $(patsubst src/%.c,build/%.o,$(SOURCES))
DEPS := $(OBJECTS:.o=.d)
INCLUDES := -Iinclude -Isrc

.PHONY: all test test-vm test-jit bench bench-jit clean
.DELETE_ON_ERROR:
all: $(BIN)

$(BIN): $(OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c | build
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) -MMD -MP -c -o $@ $<

build:
ifneq ($(WINDOWS),)
	cmd /c "if not exist build mkdir build"
else
	mkdir -p build
endif

test: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN)

test-vm: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN) --no-jit

test-jit: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN) --jit

bench: $(BIN)
	$(PYTHON) tests/benchmark.py ./$(BIN)

bench-jit: $(BIN)
	$(PYTHON) tests/benchmark.py ./$(BIN) --baseline ./$(BIN) --jit

clean:
	$(PYTHON) -c "from pathlib import Path; [p.unlink() for p in [Path('$(BIN)'), *Path('build').glob('*.o'), *Path('build').glob('*.d'), *Path('examples').glob('*.bfc')] if p.is_file()]"

-include $(DEPS)
