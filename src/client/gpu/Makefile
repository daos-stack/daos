# (C) Copyright 2026 Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: BSD-2-Clause-Patent
CXX ?= c++
CC ?= cc
CXXFLAGS ?= -O2 -g
BUILD ?= build
WARN = -std=c++17 -Wall -Wextra -Werror
.PHONY: test clean
test: $(BUILD)/test_queue $(BUILD)/test_codec $(BUILD)/test_rpc $(BUILD)/test_cpu_peer
	$(BUILD)/test_queue
	$(BUILD)/test_codec
	$(BUILD)/test_rpc
	$(BUILD)/test_cpu_peer
$(BUILD):
	mkdir -p $@
$(BUILD)/test_queue: tests/test_queue.cpp include/daos_gpu/queue.cuh include/daos_gpu/requests.cuh | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) -pthread -Iinclude $< -o $@
$(BUILD)/wire.o: ../../cart/native/wire.c ../../cart/native/wire.h | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_codec: tests/test_codec.cpp ../../cart/native/gpu/codec.cuh $(BUILD)/wire.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/wire.o -o $@
clean:
	rm -f $(BUILD)/test_queue $(BUILD)/test_codec $(BUILD)/test_rpc $(BUILD)/test_cpu_peer $(BUILD)/wire.o $(BUILD)/cpu_rpc.o

$(BUILD)/test_rpc: tests/test_rpc.cpp ../../cart/native/gpu/rpc.cuh ../../cart/native/gpu/codec.cuh | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/cpu_rpc.o: ../../cart/native/rpc.c ../../cart/native/rpc.h | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_cpu_peer: tests/test_cpu_peer.cpp ../../cart/native/gpu/rpc.cuh ../../cart/native/gpu/codec.cuh $(BUILD)/wire.o $(BUILD)/cpu_rpc.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/wire.o $(BUILD)/cpu_rpc.o -o $@
