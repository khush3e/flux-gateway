CC ?= gcc
CFLAGS := -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -O2
LDFLAGS :=

DEBUG_CFLAGS := -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -g -O0 -fsanitize=address,undefined
DEBUG_LDFLAGS := -fsanitize=address,undefined

SRC_DIR := src
TEST_DIR := tests
BIN_DIR := bin

# Phase 1–6 sources
CORE_SRCS := $(SRC_DIR)/net.c
GATEWAY_SRCS := $(SRC_DIR)/main.c $(SRC_DIR)/event_loop.c \
                $(SRC_DIR)/connection.c $(SRC_DIR)/buffer.c \
                $(SRC_DIR)/config.c $(SRC_DIR)/lb.c \
                $(SRC_DIR)/health.c $(SRC_DIR)/ratelimit.c \
                $(SRC_DIR)/log.c $(SRC_DIR)/stats.c \
                $(SRC_DIR)/worker.c $(CORE_SRCS)
ECHO_SRCS := $(TEST_DIR)/echo_server.c $(CORE_SRCS)
BENCH_SRCS := $(TEST_DIR)/benchmark.c $(CORE_SRCS)

GATEWAY_BIN := $(BIN_DIR)/gateway
ECHO_BIN := $(BIN_DIR)/echo_server
BENCH_BIN := $(BIN_DIR)/benchmark

.PHONY: all clean debug test

all: $(BIN_DIR) $(GATEWAY_BIN) $(ECHO_BIN) $(BENCH_BIN)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(GATEWAY_BIN): $(GATEWAY_SRCS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -I$(SRC_DIR) $^ -o $@ $(LDFLAGS)

$(ECHO_BIN): $(ECHO_SRCS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -I$(SRC_DIR) $^ -o $@ $(LDFLAGS)

$(BENCH_BIN): $(BENCH_SRCS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -I$(SRC_DIR) $^ -o $@ $(LDFLAGS) -lpthread

debug: CFLAGS := $(DEBUG_CFLAGS)
debug: LDFLAGS := $(DEBUG_LDFLAGS)
debug: clean all

test: $(ECHO_BIN)

clean:
	rm -rf $(BIN_DIR)