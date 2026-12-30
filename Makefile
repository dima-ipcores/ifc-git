# Copyright (c) 2026 DVV
# Revision: 0.11
# SPDX-License-Identifier: MPL-2.0
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Standalone build entry point for the IFC Git engine.
CC ?= gcc
CFLAGS ?= -O3 -std=gnu11 -fno-strict-aliasing -fopenmp -Wall -Wextra
CORE_SRC ?= src
BUILD_DIR ?= build
COMMON = $(CORE_SRC)/ifcparse.c $(CORE_SRC)/ifcstore.h $(CORE_SRC)/ifcroot_types.h

all: $(BUILD_DIR)/ifcparse $(BUILD_DIR)/ifcdiff2 $(BUILD_DIR)/ifcpatch2 $(BUILD_DIR)/ifcmerge2

$(BUILD_DIR)/ifcparse: $(CORE_SRC)/main.c $(COMMON)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC)/main.c $(CORE_SRC)/ifcparse.c -lm

$(BUILD_DIR)/ifcdiff2: $(CORE_SRC)/diff.c $(COMMON)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC)/diff.c $(CORE_SRC)/ifcparse.c -lm

$(BUILD_DIR)/ifcpatch2: $(CORE_SRC)/patch.c $(COMMON)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC)/patch.c $(CORE_SRC)/ifcparse.c -lm

$(BUILD_DIR)/ifcmerge2: $(CORE_SRC)/merge.c $(CORE_SRC)/patch.c $(COMMON) $(BUILD_DIR)/ifcdiff2
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC)/merge.c $(CORE_SRC)/ifcparse.c -lm

test: all
	python3 tests/integration.py

MODELS_DIR ?= models
prepare-models:
	python3 tools/prepare_models.py --models-dir "$(MODELS_DIR)"

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all test prepare-models clean
