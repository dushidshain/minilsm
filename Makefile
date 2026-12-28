CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
INCLUDES := -Iinclude
BUILD_DIR := build
CORE_SRCS := src/crc32.cc src/bloom_filter.cc src/memtable.cc src/wal.cc src/sstable.cc src/db.cc
CORE_OBJS := $(patsubst src/%.cc,$(BUILD_DIR)/%.o,$(CORE_SRCS))

.PHONY: all test demo bench clean

all: $(BUILD_DIR)/minilsm $(BUILD_DIR)/minilsm_tests

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.cc | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/minilsm: $(CORE_OBJS) src/main.cc | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(CORE_OBJS) src/main.cc -o $@

$(BUILD_DIR)/minilsm_tests: $(CORE_OBJS) tests/minilsm_test.cc | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(CORE_OBJS) tests/minilsm_test.cc -o $@

test: $(BUILD_DIR)/minilsm_tests
	./$(BUILD_DIR)/minilsm_tests

demo: $(BUILD_DIR)/minilsm
	./$(BUILD_DIR)/minilsm demo

bench: $(BUILD_DIR)/minilsm
	./$(BUILD_DIR)/minilsm bench

clean:
	rm -rf $(BUILD_DIR)