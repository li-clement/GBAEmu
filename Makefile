# GBA emulator build targets
CXX ?= clang++
CXXFLAGS ?= -std=c++20 -O3 -flto=thin -mcpu=native -DACCELERATE_NEW_LAPACK -Wall -Wextra
CORE_CXXFLAGS := $(CXXFLAGS) -Isrc -Isrc/core
CORE_LDFLAGS := -framework Accelerate
OBJCXXFLAGS ?= $(CXXFLAGS) -fobjc-arc -Isrc -Isrc/core -Isrc/platform
PLATFORM_LDFLAGS ?= -framework Cocoa -framework Metal -framework MetalKit -framework AudioToolbox -framework Accelerate
LDFLAGS ?= -arch arm64 -flto=thin

SRC_DIR := src
BUILD_DIR := build
BIN_DIR := bin
CORE_SRCS := $(filter-out $(SRC_DIR)/test/%, $(wildcard $(SRC_DIR)/core/*.cpp) $(wildcard $(SRC_DIR)/core/Accel/*.cpp))
CORE_OBJS := $(CORE_SRCS:$(SRC_DIR)/%.cpp=$(BUILD_DIR)/%.o)
PLATFORM_SRCS := $(wildcard $(SRC_DIR)/platform/*.mm)
PLATFORM_OBJS := $(PLATFORM_SRCS:$(SRC_DIR)/%.mm=$(BUILD_DIR)/%.o)
TEST_OBJ := $(BUILD_DIR)/test/TestCPU.o
BENCH_OBJ := $(BUILD_DIR)/test/BenchCore.o
BENCH_ACCEL_OBJ := $(BUILD_DIR)/test/BenchAccel.o
BENCH_REPORT_OBJ := $(BUILD_DIR)/test/BenchReport.o
TARGET := $(BIN_DIR)/GBAEmu

.PHONY: all check test bench bench-accel bench-report pgo clean run directories

all: directories $(TARGET)

check: test

test: directories $(BUILD_DIR)/TestCPU
	@echo "Running Tests..."
	@$(BUILD_DIR)/TestCPU

bench: directories $(BUILD_DIR)/BenchCore
	@echo "Running Benchmarks..."
	@$(BUILD_DIR)/BenchCore

bench-accel: directories $(BUILD_DIR)/BenchAccel
	@echo "Running Accel Benchmarks..."
	@$(BUILD_DIR)/BenchAccel

bench-report: directories $(BUILD_DIR)/BenchReport
	@echo "Running Stage-4 Comprehensive Benchmark Report..."
	@$(BUILD_DIR)/BenchReport

$(BUILD_DIR)/TestCPU: $(TEST_OBJ) $(CORE_OBJS)
	@echo "Linking TestCPU"
	@$(CXX) $(CORE_CXXFLAGS) $(CORE_LDFLAGS) -o $@ $^

$(BUILD_DIR)/BenchCore: $(BENCH_OBJ) $(CORE_OBJS)
	@echo "Linking BenchCore"
	@$(CXX) $(CORE_CXXFLAGS) $(CORE_LDFLAGS) -o $@ $^

$(BUILD_DIR)/BenchAccel: $(BENCH_ACCEL_OBJ) $(CORE_OBJS)
	@echo "Linking BenchAccel"
	@$(CXX) $(CORE_CXXFLAGS) $(CORE_LDFLAGS) -o $@ $^

$(BUILD_DIR)/BenchReport: $(BENCH_REPORT_OBJ) $(CORE_OBJS)
	@echo "Linking BenchReport"
	@$(CXX) $(LDFLAGS) -framework Foundation -framework Metal -framework Accelerate -o $@ $^

$(TARGET): $(CORE_OBJS) $(PLATFORM_OBJS)
	@echo "Linking $@"
	@$(CXX) $(LDFLAGS) $(PLATFORM_LDFLAGS) -o $@ $^

directories:
	@mkdir -p $(BUILD_DIR) $(BIN_DIR)

$(BUILD_DIR)/core/%.o: $(SRC_DIR)/core/%.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(CORE_CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/test/TestCPU.o: $(SRC_DIR)/test/TestCPU.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(CORE_CXXFLAGS) -UNDEBUG -c $< -o $@

$(BUILD_DIR)/test/%.o: $(SRC_DIR)/test/%.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(CORE_CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/test/%.o: $(SRC_DIR)/test/%.mm
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(BUILD_DIR)/platform/%.o: $(SRC_DIR)/platform/%.mm
	@mkdir -p $(dir $@)
	@echo "Compiling $<"
	@$(CXX) $(OBJCXXFLAGS) -c $< -o $@

clean:
	@test -n "$(BUILD_DIR)" && test -n "$(BIN_DIR)"
	@rm -rf $(BUILD_DIR) $(BIN_DIR)

pgo:
	@echo "=== Step 1: 构建 PGO 插桩采样程序 ==="
	@$(MAKE) clean
	@$(MAKE) directories $(BUILD_DIR)/BenchCore $(BUILD_DIR)/BenchReport \
		CXXFLAGS="$(CXXFLAGS) -fprofile-instr-generate" \
		LDFLAGS="$(LDFLAGS) -fprofile-instr-generate"
	@echo "=== Step 2: 采集热点运行期剖面数据 ==="
	@LLVM_PROFILE_FILE="$(BUILD_DIR)/core-%p.profraw" $(BUILD_DIR)/BenchCore > /dev/null
	@LLVM_PROFILE_FILE="$(BUILD_DIR)/report-%p.profraw" $(BUILD_DIR)/BenchReport > /dev/null
	@xcrun llvm-profdata merge -output=$(BUILD_DIR)/default.profdata $(BUILD_DIR)/*.profraw
	@rm -f $(BUILD_DIR)/*.profraw
	@echo "=== Step 3: 使用 PGO 剖面引导全量优化重编 ==="
	@find $(BUILD_DIR) -name '*.o' -delete
	@$(MAKE) all \
		CXXFLAGS="$(CXXFLAGS) -fprofile-instr-use=$(CURDIR)/$(BUILD_DIR)/default.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date" \
		LDFLAGS="$(LDFLAGS) -fprofile-instr-use=$(CURDIR)/$(BUILD_DIR)/default.profdata"

run: all
	@cd $(BIN_DIR) && ./$(notdir $(TARGET))
