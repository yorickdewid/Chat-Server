CC ?= cc
WARNFLAGS = -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes
BASEFLAGS = -std=c11 -pthread $(WARNFLAGS)
CFLAGS ?= -O2

.PHONY: all debug test clean

all: chat_server

chat_server: chat_server.c
	$(CC) $(BASEFLAGS) $(CFLAGS) $(EXTRA_CFLAGS) chat_server.c -o chat_server

debug: chat_server_dbg

chat_server_dbg: chat_server.c
	$(CC) $(BASEFLAGS) -g -O0 $(EXTRA_CFLAGS) chat_server.c -o chat_server_dbg

test: chat_server
	python3 tests/test_chat_server.py ./chat_server

clean:
	$(RM) chat_server chat_server_dbg
