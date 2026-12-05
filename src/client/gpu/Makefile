# (C) Copyright 2026 Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: BSD-2-Clause-Patent
CXX ?= c++
CC ?= cc
CXXFLAGS ?= -O2 -g
BUILD ?= build
GPU_HEADERS = $(wildcard ../../cart/native/gpu/*.cuh)
CPU_HEADERS = $(wildcard ../../cart/native/*.h)
WARN = -std=c++17 -Wall -Wextra -Werror
.PHONY: test clean
test: $(BUILD)/test_rename $(BUILD)/test_remove $(BUILD)/test_transaction $(BUILD)/test_directory $(BUILD)/test_namespace_file $(BUILD)/test_namespace $(BUILD)/test_layout $(BUILD)/test_oid $(BUILD)/test_dfs $(BUILD)/test_object $(BUILD)/test_queue $(BUILD)/test_codec $(BUILD)/test_rpc $(BUILD)/test_cpu_peer $(BUILD)/test_bulk $(BUILD)/test_rpc_bulk $(BUILD)/test_bulk_peer
	$(BUILD)/test_rename
	$(BUILD)/test_remove
	$(BUILD)/test_transaction
	$(BUILD)/test_directory
	$(BUILD)/test_namespace_file
	$(BUILD)/test_namespace
	$(BUILD)/test_layout
	$(BUILD)/test_oid
	$(BUILD)/test_dfs
	$(BUILD)/test_object
	$(BUILD)/test_queue
	$(BUILD)/test_codec
	$(BUILD)/test_rpc
	$(BUILD)/test_cpu_peer
	$(BUILD)/test_bulk
	$(BUILD)/test_rpc_bulk
	$(BUILD)/test_bulk_peer
$(BUILD):
	mkdir -p $@
$(BUILD)/test_queue: tests/test_queue.cpp include/daos_gpu/queue.cuh include/daos_gpu/requests.cuh | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) -pthread -Iinclude $< -o $@
$(BUILD)/wire.o: ../../cart/native/wire.c $(CPU_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_codec: tests/test_codec.cpp $(GPU_HEADERS) $(BUILD)/wire.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/wire.o -o $@
clean:
	rm -f $(BUILD)/test_rename $(BUILD)/test_remove $(BUILD)/test_transaction $(BUILD)/test_directory $(BUILD)/test_namespace_file $(BUILD)/test_namespace $(BUILD)/test_layout $(BUILD)/test_oid $(BUILD)/test_dfs $(BUILD)/test_object $(BUILD)/test_queue $(BUILD)/test_codec $(BUILD)/test_rpc $(BUILD)/test_cpu_peer $(BUILD)/wire.o $(BUILD)/cpu_rpc.o $(BUILD)/cpu_bulk.o $(BUILD)/cpu_proc.o $(BUILD)/test_bulk $(BUILD)/test_rpc_bulk $(BUILD)/test_bulk_peer $(BUILD)/cpu_bulk_session.o

$(BUILD)/test_rpc: tests/test_rpc.cpp $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/cpu_rpc.o: ../../cart/native/rpc.c $(CPU_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_cpu_peer: tests/test_cpu_peer.cpp $(GPU_HEADERS) $(BUILD)/wire.o $(BUILD)/cpu_rpc.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/wire.o $(BUILD)/cpu_rpc.o -o $@

$(BUILD)/cpu_bulk.o: ../../cart/native/bulk.c $(CPU_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/cpu_proc.o: ../../cart/native/proc.c $(CPU_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_bulk: tests/test_bulk.cpp $(GPU_HEADERS) $(BUILD)/cpu_bulk.o $(BUILD)/cpu_proc.o $(BUILD)/wire.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/cpu_bulk.o $(BUILD)/cpu_proc.o $(BUILD)/wire.o -o $@

$(BUILD)/test_rpc_bulk: tests/test_rpc_bulk.cpp $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/cpu_bulk_session.o: ../../cart/native/bulk_session.c $(CPU_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(BUILD)/test_bulk_peer: tests/test_bulk_peer.cpp $(GPU_HEADERS) $(BUILD)/cpu_bulk_session.o $(BUILD)/cpu_bulk.o $(BUILD)/cpu_proc.o $(BUILD)/cpu_rpc.o $(BUILD)/wire.o | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< $(BUILD)/cpu_bulk_session.o $(BUILD)/cpu_bulk.o $(BUILD)/cpu_proc.o $(BUILD)/cpu_rpc.o $(BUILD)/wire.o -o $@

$(BUILD)/test_object: tests/test_object.cpp tests/object_fixture.h object.cuh object_types.h include/daos_gpu/queue.cuh include/daos_gpu/requests.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_dfs: tests/test_dfs.cpp tests/object_fixture.h dfs.cuh placement.cuh object.cuh object_types.h include/daos_gpu/queue.cuh include/daos_gpu/requests.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_oid: tests/test_oid.cpp oid.cuh oid_types.h include/daos_gpu/queue.cuh | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) -pthread $< -o $@

$(BUILD)/test_layout: tests/test_layout.cpp layout.cuh layout_types.h placement.cuh object.cuh object_types.h $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_namespace: tests/test_namespace.cpp tests/namespace_fixture.h tests/object_fixture.h namespace.cuh xattr.cuh xattr_types.h metadata.cuh rename.cuh rename_types.cuh akey.cuh remove.cuh remove_types.cuh transaction.cuh transaction_types.h directory.cuh directory_types.h namespace_file.cuh rebind.cuh namespace_types.h layout.cuh layout_types.h oid.cuh object.cuh include/daos_gpu/queue.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_namespace_file: tests/test_namespace_file.cpp tests/namespace_fixture.h tests/object_fixture.h namespace.cuh xattr.cuh xattr_types.h metadata.cuh rename.cuh rename_types.cuh akey.cuh remove.cuh remove_types.cuh transaction.cuh transaction_types.h directory.cuh directory_types.h namespace_file.cuh rebind.cuh namespace_types.h layout.cuh layout_types.h dfs.cuh oid.cuh object.cuh include/daos_gpu/queue.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_directory: tests/test_directory.cpp tests/namespace_fixture.h tests/object_fixture.h namespace.cuh xattr.cuh xattr_types.h metadata.cuh rename.cuh rename_types.cuh akey.cuh remove.cuh remove_types.cuh transaction.cuh transaction_types.h directory.cuh directory_types.h namespace_file.cuh rebind.cuh namespace_types.h layout.cuh object.cuh include/daos_gpu/queue.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_transaction: tests/test_transaction.cpp tests/object_fixture.h xattr_types.h transaction.cuh transaction_types.h object.cuh $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_remove: tests/test_remove.cpp tests/remove_fixture.h tests/namespace_fixture.h tests/object_fixture.h namespace.cuh xattr.cuh xattr_types.h metadata.cuh rename.cuh rename_types.cuh akey.cuh remove.cuh remove_types.cuh transaction.cuh transaction_types.h directory.cuh namespace_file.cuh layout.cuh layout_types.h $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@

$(BUILD)/test_rename: tests/test_rename.cpp tests/remove_fixture.h tests/namespace_fixture.h tests/object_fixture.h $(wildcard *.cuh *.h include/daos_gpu/*.cuh) $(GPU_HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WARN) $< -o $@
