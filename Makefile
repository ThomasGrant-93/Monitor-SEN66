.PHONY: help firmware firmware-configure firmware-clean release \
        sim sim-configure sim-clean test test-configure test-clean clean

IDF_PY ?= idf.py
BUILD_JOBS ?= $(shell nproc)
SIM_DIR := sim
SIM_BUILD_DIR := $(SIM_DIR)/build
TEST_DIR := tests
TEST_BUILD_DIR := $(TEST_DIR)/build

help:
	@echo "Monitor-SEN66 build targets:"
	@echo "  make firmware           Build ESP32-S3 firmware"
	@echo "  make firmware-configure Reconfigure ESP-IDF project"
	@echo "  make firmware-clean     Clean ESP-IDF build"
	@echo "  make release            Build and write artifacts to dist/"
	@echo "  make sim                Build SDL2 simulator"
	@echo "  make sim-configure      Configure simulator"
	@echo "  make sim-clean          Clean simulator build"
	@echo "  make test               Build and run the host tests"
	@echo "  make test-clean         Clean the host test build"
	@echo "  make clean              Clean both builds"

# ESP-IDF firmware
firmware:
	$(IDF_PY) build

firmware-configure:
	$(IDF_PY) reconfigure

firmware-clean:
	$(IDF_PY) fullclean

# Release artifacts. Sources are read, never modified: everything this produces
# goes to dist/, which is gitignored like build/. See tools/release.sh for what
# each file is and how the web installer consumes it.
release: firmware
	bash tools/release.sh

# SDL2 desktop simulator
sim: sim-configure
	cmake --build $(SIM_BUILD_DIR) -j$(BUILD_JOBS)

sim-configure:
	cmake -S $(SIM_DIR) -B $(SIM_BUILD_DIR)

sim-run: sim
	./$(SIM_BUILD_DIR)/sen66_sim

sim-clean:
	rm -rf $(SIM_BUILD_DIR)

# Host tests for the pure logic modules (no ESP-IDF, no LVGL, no board)
test: test-configure
	cmake --build $(TEST_BUILD_DIR) -j$(BUILD_JOBS)
	ctest --test-dir $(TEST_BUILD_DIR) --output-on-failure

test-configure:
	cmake -S $(TEST_DIR) -B $(TEST_BUILD_DIR)

test-clean:
	rm -rf $(TEST_BUILD_DIR)

# Clean everything
clean: firmware-clean sim-clean test-clean
