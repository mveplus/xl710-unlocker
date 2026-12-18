TARGETS = xl710_unlock

CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2
TEST_CFLAGS = -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined

INST_DIR ?= /usr/sbin

all: $(TARGETS)

xl710_unlock: xl710_unlock.c unlock.c unlock.h syscalls.h
	$(CC) $(CFLAGS) $(LDFLAGS) xl710_unlock.c unlock.c -o $@

xl710_unlock_static: xl710_unlock.c unlock.c unlock.h syscalls.h
	$(CC) $(CFLAGS) $(LDFLAGS) -static xl710_unlock.c unlock.c -o $@

tests/test_unlock: tests/test_unlock.c unlock.c unlock.h
	$(CC) $(TEST_CFLAGS) tests/test_unlock.c unlock.c -o $@

test: tests/test_unlock xl710_unlock
	./tests/test_unlock
	./tests/cli.sh ./xl710_unlock

clean:
	rm -f $(TARGETS) xl710_unlock_static tests/test_unlock

install:
	mkdir -p $(DESTDIR)/$(INST_DIR)
	install -m 750 $(TARGETS) $(DESTDIR)/$(INST_DIR)

.PHONY: all test clean install
