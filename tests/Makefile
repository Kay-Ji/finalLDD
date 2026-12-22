CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror -pthread
LDFLAGS ?= -pthread

.PHONY: all clean

all: test_sbpipe

test_sbpipe: test_sbpipe.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f test_sbpipe
