CC      ?= gcc
BUILD   ?= build
TARGET  ?= http_proxy
EXTRA   ?=
CFLAGS  := -std=gnu11 -Wall -Wextra -Werror -O2 -g -pthread -Iinclude -MMD -MP $(EXTRA)
LDFLAGS := -pthread $(EXTRA)

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=$(BUILD)/%.o)

.PHONY: all tsan clean
all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $@

tsan:
	$(MAKE) BUILD=build-tsan TARGET=http_proxy_tsan EXTRA="-fsanitize=thread"

clean:
	rm -rf build build-tsan http_proxy http_proxy_tsan

-include $(OBJS:.o=.d)
