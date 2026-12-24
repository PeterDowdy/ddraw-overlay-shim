# Copyright (c) 2026 Peter Dowdy
# SPDX-License-Identifier: MIT

MINGW_CC ?= i686-w64-mingw32-gcc
CFLAGS   ?= -O2 -Wall -Wextra -Werror
LDFLAGS  ?= -shared -s -static-libgcc -Wl,--enable-stdcall-fixup
LIBS     := -lgdi32 -luser32
TARGET   := ddraw.dll

.PHONY: all clean

all: $(TARGET)

$(TARGET): ddraw.c ddraw.def
	$(MINGW_CC) $(CFLAGS) $(LDFLAGS) ddraw.c ddraw.def -o $(TARGET) $(LIBS)

clean:
	rm -f $(TARGET) *.zip *.sha256
