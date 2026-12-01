CC := gcc
AR := ar
CFLAGS := -std=c11 -O2 -Wall -Wextra -Wpedantic -pthread -Iinclude
LDFLAGS := -pthread

BUILD := build
LIBDIR := lib
COMMON_SRC := src/protocol.c src/socket_wrapper.c src/crc32.c src/logger.c
COMMON_OBJ := $(COMMON_SRC:%.c=$(BUILD)/%.o)
LIB := $(LIBDIR)/libbanknet.a

.PHONY: all clean test security-test deadlock-demo deadlock-test
all: $(LIB) $(BUILD)/bank_server $(BUILD)/bank_client

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): $(COMMON_OBJ)
	@mkdir -p $(LIBDIR)
	$(AR) rcs $@ $^

$(BUILD)/server/bank.o: server/bank.c include/bank.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bank_server: $(BUILD)/server/server.o $(BUILD)/server/bank.o $(LIB)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/bank_client: $(BUILD)/client/client.o $(LIB)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/deadlock_demo: tests/deadlock_demo.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

test: all
	bash tests/run_demo.sh

security-test: all
	bash tests/security_demo.sh

deadlock-demo: $(BUILD)/deadlock_demo

deadlock-test: deadlock-demo
	./$(BUILD)/deadlock_demo

clean:
	rm -rf $(BUILD) $(LIB)
