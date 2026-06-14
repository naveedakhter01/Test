# Makefile for the ftserver / ftclient file-transfer tools.
#
# Targets:
#   make            build ftserver and ftclient
#   make test_unit  build the unit-test binary
#   make check      build everything, run unit tests, then the integration tests
#   make clean      remove build artifacts
#
# Only the C standard library and POSIX are used; the sole link dependency is
# the POSIX threads library, pulled in via the compiler's -pthread driver flag.

CC      ?= cc
CSTD    ?= -std=c11
WARN    ?= -Wall -Wextra -Wpedantic
OPT     ?= -O2 -g

# Feature-test macros: enable POSIX.1-2008 APIs (realpath, getaddrinfo, mmap,
# clock_gettime, ...) and 64-bit file offsets for large files on 32-bit hosts.
FEATURES = -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64

CFLAGS  ?= $(CSTD) $(WARN) $(OPT)
# -MMD -MP makes the compiler emit .d files recording each object's header
# dependencies, so editing a header triggers the right recompiles (see -include
# at the bottom of this file).
CFLAGS  += $(FEATURES) -Isrc -pthread -MMD -MP
LDFLAGS += -pthread

BUILD = build

COMMON_OBJS = \
	$(BUILD)/common.o \
	$(BUILD)/net.o \
	$(BUILD)/protocol.o \
	$(BUILD)/checksum.o \
	$(BUILD)/delta.o

SERVER_OBJS = $(COMMON_OBJS) $(BUILD)/server.o
CLIENT_OBJS = $(COMMON_OBJS) $(BUILD)/client.o
TEST_OBJS   = $(COMMON_OBJS) $(BUILD)/test_unit.o

.PHONY: all check clean

all: ftserver ftclient

ftserver: $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

ftclient: $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test_unit: $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Compile rules.
$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/test_unit.o: tests/test_unit.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

# Build and run the full test suite (unit + integration).
# The integration script is invoked via `bash` so it runs even on checkouts that
# did not preserve its executable bit (e.g. from a Windows filesystem).
check: all test_unit
	./test_unit
	bash tests/run_integration.sh

clean:
	rm -rf $(BUILD) ftserver ftclient test_unit ftserver.exe ftclient.exe test_unit.exe

# Pull in the auto-generated header dependencies (no-op on a clean tree).
-include $(wildcard $(BUILD)/*.d)
