CC := gcc
CFLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -MMD -MP -g -Iinc
LDFLAGS := -pthread

BUILD_DIR := build

COMMON_SRCS := src/common.c src/net.c src/hash.c
TRACKER_SRCS := src/tracker.c $(COMMON_SRCS)
PEER_SRCS := src/peer.c src/seeder.c src/downloader.c $(COMMON_SRCS)

TRACKER_OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(TRACKER_SRCS))
PEER_OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(PEER_SRCS))
DEPS := $(sort $(TRACKER_OBJS:.o=.d) $(PEER_OBJS:.o=.d))

.PHONY: all clean

all: tracker peer

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

tracker: $(TRACKER_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

peer: $(PEER_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR) tracker peer

-include $(DEPS)
