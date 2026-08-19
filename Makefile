# GBA emulator build targets
CXX ?= clang++
CXXFLAGS ?= -std=c++20 -O3 -Wall -Wextra
CORE_CXXFLAGS := $(CXXFLAGS) -Isrc -Isrc/core
OBJCXXFLAGS ?= $(CXXFLAGS) -fobjc-arc -Isrc -Isrc/core -Isrc/platform
PLATFORM_LDFLAGS ?= -framework Cocoa -framework Metal -framework MetalKit -framework AudioToolbox
LDFLAGS ?= -arch arm64 -flto

SRC_DIR := src
BUILD_DIR := build
BIN_DIR := bin
CORE_SRCS := $(filter-out $(SRC_DIR)/test/%, $(wildcard $(SRC_DIR)/core/*.cpp))
CORE_OBJS := $(CORE_SRCS:$(SRC_DIR)/%.cpp=$(BUILD_DIR)/%.o)
PLATFORM_SRCS := $(wildcard $(SRC_DIR)/platform/*.mm)
PLATFORM_OBJS := $(PLATFORM_SRCS:$(SRC_DIR)/%.mm=$(BUILD_DIR)/%.o)
TEST_OBJ := $(BUILD_DIR)/test/TestCPU.o
TARGET := $(BIN_DIR)/GBAEmu

.PHONY: all check test clean run directories

all: directories $(TARGET)

check: test

test: directories $(BUILD_DIR)/TestCPU
	@echo "Running Tests..."
	@$(BUILD_DIR)/TestCPU

$(BUILD_DIR)/TestCPU: $(TEST_OBJ) $(CORE_OBJS)
	@echo "Linking TestCPU"
	@$(CXX) $(CORE_CXXFLAGS) -o $@ $^

$(TARGET): $(CORE_OBJS) $(PLATFORM_OBJS)
	@echo "Linking $@"
	@$(CXX) $(LDFLAGS) $(PLATFORM_LDFLAGS) -o $@ $^

directories:
	@mkdir -p $(BUILD_DIR) $(BIN_DIR)

$(BUILD_DIR)/core/%.o: $(SRC_DIR)/core/%.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(CORE_CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/test/%.o: $(SRC_DIR)/test/%.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(CORE_CXXFLAGS) -UNDEBUG -c $< -o $@

$(BUILD_DIR)/platform/%.o: $(SRC_DIR)/platform/%.mm
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(OBJCXXFLAGS) -c $< -o $@

clean:
	@test -n "$(BUILD_DIR)" && test -n "$(BIN_DIR)"
	@rm -rf $(BUILD_DIR) $(BIN_DIR)

run: all
	@cd $(BIN_DIR) && ./$(notdir $(TARGET))
