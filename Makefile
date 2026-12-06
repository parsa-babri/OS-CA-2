CXX := g++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -MMD -MP
TARGET := os_project2
SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(SOURCES))

# ---- test support ------------------------------------------------------
# Unit tests link against the library sources only (no main.cpp).
TEST_DIR := build/test
TEST_FLAGS := -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude
FAULT_BINS := $(TEST_DIR)/os_project2_fault1 $(TEST_DIR)/os_project2_fault2 $(TEST_DIR)/os_project2_fault3

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CXX) $(CXXFLAGS) $^ -o $@

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build:
	mkdir -p build

$(TEST_DIR):
	mkdir -p $(TEST_DIR)

$(TEST_DIR)/test_protocol: tests/test_protocol.cpp src/protocol.cpp | $(TEST_DIR)
	$(CXX) $(TEST_FLAGS) $^ -o $@

$(TEST_DIR)/test_numeric: tests/test_numeric.cpp src/numeric.cpp | $(TEST_DIR)
	$(CXX) $(TEST_FLAGS) $^ -o $@

# Test-only binaries: window 1 misbehaves on purpose (kind 1: exit status 3,
# 2: truncated answer, 3: exit 0 without an answer). The hook is compiled in
# ONLY here; the normal binary has no fault-injection code.
$(TEST_DIR)/os_project2_fault%: $(SOURCES) | $(TEST_DIR)
	$(CXX) $(TEST_FLAGS) -DOS_P2_FAULT_WORKER=1 -DOS_P2_FAULT_KIND=$* $(SOURCES) -o $@

# Any failing step stops make with a non-zero exit status.
test: all $(TEST_DIR)/test_protocol $(TEST_DIR)/test_numeric $(FAULT_BINS)
	timeout 60 $(TEST_DIR)/test_protocol
	timeout 60 $(TEST_DIR)/test_numeric
	python3 tests/run_tests.py ./$(TARGET) --fault-dir $(TEST_DIR)

clean:
	rm -rf build $(TARGET)

# Automatically rebuild files when their included headers change.
-include $(OBJECTS:.o=.d)