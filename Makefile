CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -pedantic
WINDOWS := $(filter Windows_NT,$(OS))$(findstring mingw,$(MAKE_HOST))
ifneq ($(WINDOWS),)
BIN ?= bfpp.exe
PYTHON ?= python
ifeq ($(origin CC),default)
CC := gcc
endif
else
BIN ?= bfpp
PYTHON ?= python3
endif

BUILD_DIR ?= build/default
SOURCES := $(wildcard src/*.c)
OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
DEPS := $(OBJECTS:.o=.d)
INCLUDES := -Iinclude -Isrc

.PHONY: all test test-vm test-jit bench bench-jit verify measure test-core test-levenshtein bench-levenshtein clean FORCE
.DELETE_ON_ERROR:
all: $(BIN)

$(BIN): $(OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

$(BUILD_DIR)/%.o: src/%.c $(BUILD_DIR)/config | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	$(PYTHON) -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"

$(BUILD_DIR)/config: FORCE | $(BUILD_DIR)
	$(PYTHON) tests/build_config.py $@ "$(CC)" "$(CPPFLAGS)" "$(CFLAGS)" "$(LDFLAGS)" "$(LDLIBS)"

FORCE:

verify:
	$(PYTHON) tests/verify.py --cc $(CC)

measure: $(BUILD_DIR)/measure$(suffix $(BIN))

$(BUILD_DIR)/measure$(suffix $(BIN)): tests/measure.c $(SOURCES) $(wildcard include/bfpp/*.h src/internal/*.h) $(BUILD_DIR)/config | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) -DBFPP_PROFILE $(LDFLAGS) -o $@ tests/measure.c $(filter-out src/cli.c,$(SOURCES)) $(LDLIBS) $(if $(WINDOWS),-lpsapi,)

test-core: $(BUILD_DIR)/core-tests$(suffix $(BIN))
	$(PYTHON) -c "import subprocess; subprocess.run(['./$(BUILD_DIR)/core-tests$(suffix $(BIN))'], check=True)"

$(BUILD_DIR)/core-tests$(suffix $(BIN)): tests/core_tests.c $(filter-out $(BUILD_DIR)/cli.o,$(OBJECTS)) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/core_tests.c $(filter-out $(BUILD_DIR)/cli.o,$(OBJECTS)) $(LDLIBS)

test: $(BIN) test-core test-levenshtein
	$(PYTHON) tests/run_tests.py ./$(BIN)

test-vm: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN) --no-jit

test-jit: $(BIN)
	$(PYTHON) tests/run_tests.py ./$(BIN) --jit

test-levenshtein: $(BIN)
	$(PYTHON) tests/test_levenshtein.py ./$(BIN)

bench-levenshtein: $(BIN)
	$(PYTHON) tests/benchmark_levenshtein.py ./$(BIN) --cc $(CC)

bench: $(BIN)
	$(PYTHON) tests/benchmark.py ./$(BIN)

bench-jit: $(BIN)
	$(PYTHON) tests/benchmark.py ./$(BIN) --baseline ./$(BIN) --jit

clean:
	$(PYTHON) -c "from pathlib import Path; [p.unlink() for p in [Path('$(BIN)'), Path('$(BUILD_DIR)/measure$(suffix $(BIN))'), Path('$(BUILD_DIR)/core-tests$(suffix $(BIN))'), *Path('$(BUILD_DIR)').glob('*.o'), *Path('$(BUILD_DIR)').glob('*.d'), *Path('examples').glob('*.bfc')] if p.is_file()]"

-include $(DEPS)
