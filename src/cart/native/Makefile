# (C) Copyright 2026 Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: BSD-2-Clause-Patent
CC ?= cc
CFLAGS ?= -O2 -g
WARN = -std=c11 -Wall -Wextra -Werror
BUILD ?= build

.PHONY: all test test-native smoke clean
all: $(BUILD)/libcrt_native_verbs.a

$(BUILD)/provider.o: provider.c provider.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -DCRT_HAVE_NATIVE_RC -c $< -o $@

$(BUILD)/doca.o: doca.c provider.h device.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/test_gpu_state: tests/test_gpu_state.c gpu_state.h | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) tests/test_gpu_state.c -o $@

$(BUILD)/test_provider: provider.c provider.h tests/test_provider.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) provider.c tests/test_provider.c -o $@

$(BUILD)/test_provider_enabled: provider.c provider.h tests/test_provider.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -DCRT_HAVE_NATIVE_RC provider.c tests/test_provider.c -o $@


$(BUILD):
	mkdir -p $@

$(BUILD)/device.o: device.c device.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/verbs.o: verbs.c transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/wire.o: wire.c wire.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/bootstrap.o: bootstrap.c bootstrap.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/rpc.o: rpc.c rpc.h wire.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/channel.o: channel.c channel.h rpc.h wire.h bootstrap.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/bulk.o: bulk.c bulk.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/proc.o: proc.c proc.h bulk.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/bulk_session.o: bulk_session.c bulk_session.h bulk.h transport.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@
$(BUILD)/net.o: net.c net.h channel.h bulk_session.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/libcrt_native_verbs.a: $(BUILD)/provider.o $(BUILD)/doca.o $(BUILD)/device.o $(BUILD)/verbs.o $(BUILD)/wire.o $(BUILD)/bootstrap.o $(BUILD)/rpc.o $(BUILD)/channel.o $(BUILD)/bulk.o $(BUILD)/proc.o $(BUILD)/bulk_session.o $(BUILD)/net.o
	$(AR) rcs $@ $^

$(BUILD)/test_doca_gpu: doca.c provider.h device.h tests/test_doca.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -DCRT_HAVE_GPUNETIO -Itests/fake doca.c tests/test_doca.c -o $@

$(BUILD)/test_doca: doca.c provider.h device.h tests/test_doca.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Itests/fake doca.c tests/test_doca.c -o $@

$(BUILD)/test_verbs: verbs.c transport.h tests/test_verbs.c tests/fake/infiniband/verbs.h | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Itests/fake verbs.c tests/test_verbs.c -o $@

$(BUILD)/test_wire: wire.c wire.h tests/test_wire.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) wire.c tests/test_wire.c -o $@

$(BUILD)/test_bootstrap: bootstrap.c bootstrap.h transport.h tests/test_bootstrap.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread bootstrap.c tests/test_bootstrap.c -o $@

$(BUILD)/test_rpc: rpc.c rpc.h wire.c wire.h tests/test_rpc.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) rpc.c wire.c tests/test_rpc.c -o $@

$(BUILD)/test_channel: channel.c channel.h transport.h bootstrap.h rpc.c rpc.h wire.c wire.h tests/test_channel.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread channel.c rpc.c wire.c tests/test_channel.c -o $@

$(BUILD)/test_bulk: bulk.c bulk.h proc.c proc.h transport.h tests/test_bulk.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) bulk.c proc.c tests/test_bulk.c -o $@

$(BUILD)/test_proc: proc.c proc.h bulk.c bulk.h rpc.c rpc.h wire.c wire.h tests/test_proc.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) proc.c bulk.c rpc.c wire.c tests/test_proc.c -o $@

$(BUILD)/test_cart_proc: cart_proc.c cart_proc.h proc.c proc.h bulk.c bulk.h tests/test_cart_proc.c tests/mercury_proc_stubs.c ../../include/cart/api.h ../../include/cart/types.h | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread -Itests/compat -I../../include cart_proc.c proc.c bulk.c tests/mercury_proc_stubs.c tests/test_cart_proc.c -o $@

$(BUILD)/test_bulk_session: bulk_session.c bulk_session.h bulk.c bulk.h rpc.c rpc.h wire.c wire.h tests/test_bulk_session.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) bulk_session.c bulk.c rpc.c wire.c tests/test_bulk_session.c -o $@

$(BUILD)/test_cart_bulk: cart_bulk.c cart_bulk.h cart_proc.c cart_proc.h bulk_session.c bulk_session.h proc.c proc.h bulk.c bulk.h tests/test_cart_bulk.c tests/mercury_proc_stubs.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread -Itests/compat -I../../include cart_bulk.c cart_proc.c bulk_session.c proc.c bulk.c tests/mercury_proc_stubs.c tests/test_cart_bulk.c -o $@

$(BUILD)/test_net: net.c net.h channel.c channel.h rpc.c rpc.h bulk_session.c bulk_session.h bootstrap.c bootstrap.h bulk.c bulk.h wire.c wire.h tests/test_net.c tests/net_syscalls.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread -Daccept=crt_test_accept -Drecv=crt_test_recv -Dpoll=crt_test_poll net.c channel.c rpc.c bulk_session.c bootstrap.c bulk.c wire.c tests/test_net.c tests/net_syscalls.c -o $@

$(BUILD)/test_device: device.c device.h tests/test_device.c | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) device.c tests/test_device.c -o $@

test: $(BUILD)/test_doca_gpu $(BUILD)/test_doca $(BUILD)/test_provider_enabled $(BUILD)/test_device $(BUILD)/test_verbs test-native
	$(abspath $(BUILD))/test_doca_gpu
	$(abspath $(BUILD))/test_doca
	$(abspath $(BUILD))/test_provider_enabled
	$(abspath $(BUILD))/test_device
	$(abspath $(BUILD))/test_verbs

test-native: $(BUILD)/test_gpu_state $(BUILD)/test_provider $(BUILD)/test_wire $(BUILD)/test_bootstrap $(BUILD)/test_rpc $(BUILD)/test_channel $(BUILD)/test_bulk $(BUILD)/test_proc $(BUILD)/test_cart_proc $(BUILD)/test_bulk_session $(BUILD)/test_cart_bulk $(BUILD)/test_net
	$(abspath $(BUILD))/test_gpu_state
	$(abspath $(BUILD))/test_provider
	$(abspath $(BUILD))/test_wire
	$(abspath $(BUILD))/test_bootstrap
	$(abspath $(BUILD))/test_rpc
	$(abspath $(BUILD))/test_channel
	$(abspath $(BUILD))/test_bulk
	$(abspath $(BUILD))/test_proc
	$(abspath $(BUILD))/test_cart_proc
	$(abspath $(BUILD))/test_bulk_session
	$(abspath $(BUILD))/test_cart_bulk
	$(abspath $(BUILD))/test_net
	$(abspath $(BUILD))/test_net --ungrouped

$(BUILD)/verbs_smoke: tests/verbs_smoke.c $(BUILD)/libcrt_native_verbs.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -D_POSIX_C_SOURCE=200809L $^ -libverbs -o $@

smoke: $(BUILD)/verbs_smoke

clean:
	$(RM) $(BUILD)/test_gpu_state $(BUILD)/test_doca_gpu
	$(RM) $(BUILD)/provider.o $(BUILD)/doca.o $(BUILD)/test_doca $(BUILD)/test_provider $(BUILD)/test_provider_enabled
	$(RM) $(BUILD)/device.o $(BUILD)/test_device
	$(RM) $(BUILD)/verbs.o $(BUILD)/wire.o $(BUILD)/bootstrap.o $(BUILD)/rpc.o $(BUILD)/channel.o
	$(RM) $(BUILD)/libcrt_native_verbs.a $(BUILD)/test_verbs $(BUILD)/test_wire $(BUILD)/test_bootstrap
	$(RM) $(BUILD)/test_rpc $(BUILD)/test_channel $(BUILD)/verbs_smoke
	$(RM) $(BUILD)/bulk.o $(BUILD)/test_bulk
	$(RM) $(BUILD)/proc.o $(BUILD)/test_proc
	$(RM) $(BUILD)/test_cart_proc
	$(RM) $(BUILD)/bulk_session.o $(BUILD)/test_bulk_session
	$(RM) $(BUILD)/test_cart_bulk
	$(RM) $(BUILD)/net.o $(BUILD)/test_net
