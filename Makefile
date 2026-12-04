# Static binaries so the guest initramfs needs no shared libraries for them.
# LIBURING_ROOT: an unpacked liburing-dev deb (dev box, no root); unset on CI
# where liburing-dev comes from apt.
B ?= build
CC ?= gcc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -Isrc/uapi -Isrc -pthread
ifdef LIBURING_ROOT
CFLAGS += -I$(LIBURING_ROOT)/usr/include
LDLIBS_URING = $(LIBURING_ROOT)/usr/lib/x86_64-linux-gnu/liburing.a
else
LDLIBS_URING = -l:liburing.a
endif
LDFLAGS += -static -pthread

all: $(B)/nano-ublk $(B)/nano-ublk-node $(B)/zwriter

$(B)/nano-ublk: src/nano_ublk.c src/backends.c src/nub.h src/proto.h | $(B)
	$(CC) $(CFLAGS) -o $@ src/nano_ublk.c src/backends.c $(LDFLAGS) $(LDLIBS_URING)

$(B)/nano-ublk-node: src/node.c src/proto.h | $(B)
	$(CC) $(CFLAGS) -o $@ src/node.c $(LDFLAGS)

$(B)/zwriter: tools/zwriter.c | $(B)
	$(CC) $(CFLAGS) -o $@ tools/zwriter.c $(LDFLAGS)

$(B):
	mkdir -p $@

clean:
	rm -rf $(B)
.PHONY: all clean
