/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/codec.cuh"
#include <cassert>
#include <cstring>
#include <cstdio>
extern "C" {
int
crt_native_encode(const struct crt_native_header *, void *, size_t);
int
crt_native_decode(const void *, size_t, struct crt_native_header *);
}
int
main()
{
	for (unsigned type = CRT_NATIVE_REQUEST; type <= CRT_NATIVE_RELEASE; type++) {
		for (unsigned releases = 0; releases < 32; releases++) {
			uint8_t           cpu[512]{}, gpu[512]{};
			crt_native_header h{};
			h.type          = static_cast<crt_native_message_type>(type);
			h.request_id    = 0x1234567887654321ULL;
			h.opcode        = type == CRT_NATIVE_RELEASE ? 0 : 0x40a0000;
			h.payload_size  = type == CRT_NATIVE_RELEASE ? 0 : 9;
			h.release_count = releases;
			size_t n        = 32 + h.payload_size + 8 * releases;
			assert(crt_native_encode(&h, cpu, sizeof(cpu)) == 0);
			assert(crt_gpu::envelope(gpu, sizeof(gpu), h, false));
			assert(!memcmp(cpu, gpu, 32));
			for (unsigned i = 0; i < releases; i++)
				cpu[32 + h.payload_size + 8 * i + 7] = 1;
			memcpy(gpu, cpu, sizeof(cpu));
			crt_native_header a{}, b{};
			assert(crt_native_decode(cpu, n, &a) == 0);
			assert(crt_gpu::envelope(gpu, n, b, true));
			assert(a.request_id == b.request_id && a.release_count == b.release_count);
			for (unsigned j = 0; j < 32; j++) {
				gpu[j] ^= 0x80;
				bool host_ok = crt_native_decode(gpu, n, &a) == 0;
				assert(crt_gpu::envelope(gpu, n, b, true) == host_ok);
				gpu[j] ^= 0x80;
			}
			assert(!crt_gpu::envelope(gpu, n + 1, b, true));
		}
	}
	uint8_t        data[32]{};
	crt_gpu::codec enc(data, sizeof(data), false);
	assert(enc.prefix());
	enc.integer(0x1020304050607080ULL, 8);
	assert(enc.finish());
	crt_gpu::codec dec(data, 16, true);
	assert(dec.prefix() && dec.integer(0, 8) == 0x1020304050607080ULL && dec.finish());
	assert(!dec.span(1) && !dec.finish());
	puts("GPU codec: CPU wire parity, malformed envelopes and bounded scalars passed");
}
