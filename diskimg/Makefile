CC      ?= gcc
BUILD   ?= build
CFLAGS  ?= -std=c11 -Wall -Wextra -O2
CFLAGS  += -D_FILE_OFFSET_BITS=64 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -MMD -MP

SRCS    := $(wildcard src/*.c) $(wildcard src/container/*.c) $(wildcard src/fs/*.c)
OBJS    := $(SRCS:%.c=$(BUILD)/obj/%.o)
ASAN_OBJS := $(SRCS:%.c=$(BUILD)/asan/%.o)

ASAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1

all: $(BUILD)/diskimg

$(BUILD)/diskimg: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/asan/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -c -o $@ $<

$(BUILD)/diskimg-asan: $(ASAN_OBJS)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ $^

asan: $(BUILD)/diskimg-asan

clean:
	rm -rf $(BUILD)

.PHONY: all asan clean
-include $(OBJS:.o=.d) $(ASAN_OBJS:.o=.d)
