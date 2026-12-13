# The helper for the MiSTer's ARM: a static binary, no libraries needed there.
# With zig (any OS):           make
# With an ARM gcc toolchain:   make CC=arm-linux-gnueabihf-gcc CFLAGS="-O2 -s -static"
CC     ?= zig cc -target arm-linux-musleabihf
CFLAGS ?= -O2 -s -static -Wall -Wextra
OUT    := ../Scripts/.config/netbridge/netbridge

$(OUT): netbridge.c sockets.c sockets.h
	$(CC) $(CFLAGS) -o $@ netbridge.c sockets.c

# socket mode on a PC, against tests/sockets_test.py (Linux; on Windows add -lws2_32)
sockets_test: sockets.c sockets.h
	$(HOSTCC) -O2 -Wall -Wextra -DSK_TEST_MAIN -o $@ sockets.c
HOSTCC ?= cc

.PHONY: clean
clean:
	rm -f $(OUT)
