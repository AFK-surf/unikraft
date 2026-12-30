# SPDX-License-Identifier: BSD-3-Clause

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror -std=gnu11
TARGET := l4h-storage-linux

STORAGE_GEN_DIR ?= ../build/generated
TRACE_HDR := $(STORAGE_GEN_DIR)/trace_sqlite.h

SRCS := main_linux.c ../common/storage_core.c
HDRS := ../common/storage_blk.h ../common/storage_core.h

.PHONY: all clean trace

all: $(TARGET)

trace: $(TRACE_HDR)

$(TRACE_HDR): ../tools/capture_sqlite_trace.py ../tools/io_trace_hook.c
	@mkdir -p $(dir $@)
	python3 ../tools/capture_sqlite_trace.py --out $@

$(TARGET): $(SRCS) $(HDRS) $(TRACE_HDR)
	$(CC) $(CFLAGS) -I$(STORAGE_GEN_DIR) -o $@ $(SRCS)

clean:
	rm -f $(TARGET)
