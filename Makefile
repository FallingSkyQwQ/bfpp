CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -pedantic
BIN := bfpp

.PHONY: all test clean

all: $(BIN)

$(BIN): bfpp.c
	$(CC) $(CFLAGS) -o $@ $<

test: $(BIN)
	./tests/run_tests.sh

clean:
	rm -f $(BIN) examples/*.bfc
