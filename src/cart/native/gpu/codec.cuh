/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_CODEC_CUH
#define CRT_NATIVE_GPU_CODEC_CUH
extern "C" {
#include "../wire.h"
}
#include <stddef.h>
#include <stdint.h>
#if defined(__CUDACC__) || defined(__CUDA__)
#define CRT_GPU_HD __host__ __device__
#else
#define CRT_GPU_HD
#endif
namespace crt_gpu
{
/* Exact existing native CaRT envelope and CRTP scalar codec. No heap, alignment
 * assumptions or application-payload copies; span returns a bounded view.
 * Do not use this as a DAOS object encoder: that protocol requires its complete
 * versioned field schema, including transaction and bulk-lease semantics.
 */
struct codec {
	uint8_t *buffer;
	size_t   capacity, position;
	bool     decode, failed;
	CRT_GPU_HD
	codec(void *p, size_t n, bool reading)
	    : buffer(static_cast<uint8_t *>(p)), capacity(n), position(0), decode(reading),
	      failed(!p)
	{
	}
	CRT_GPU_HD uint8_t *
	span(size_t n)
	{
		if (failed || position > capacity || n > capacity - position) {
			failed = true;
			return nullptr;
		}
		auto *p = buffer + position;
		position += n;
		return p;
	}
	CRT_GPU_HD uint64_t
	integer(uint64_t value, unsigned width)
	{
		if (width != 1 && width != 2 && width != 4 && width != 8) {
			failed = true;
			return 0;
		}
		auto *p = span(width);
		if (!p)
			return 0;
		if (decode) {
			value = 0;
			for (unsigned i = 0; i < width; i++)
				value = (value << 8) | p[i];
		} else {
			for (unsigned i = 0; i < width; i++)
				p[width - i - 1] = static_cast<uint8_t>(value >> (i * 8));
		}
		return value;
	}
	CRT_GPU_HD bool
	prefix()
	{
		const uint8_t expected[8] = {'C', 'R', 'T', 'P', 1, 0, 0, 0};
		auto         *p           = span(8);
		if (!p)
			return false;
		for (unsigned i = 0; i < 8; i++) {
			if (decode && p[i] != expected[i])
				failed = true;
			if (!decode)
				p[i] = expected[i];
		}
		return !failed;
	}
	CRT_GPU_HD bool
	finish() const
	{
		return !failed && (!decode || position == capacity);
	}
};
CRT_GPU_HD inline bool
valid(const crt_native_header &h)
{
	return h.request_id && h.release_count <= 32 &&
	       (h.type == CRT_NATIVE_REQUEST || h.type == CRT_NATIVE_REPLY ||
		h.type == CRT_NATIVE_RELEASE) &&
	       (h.type != CRT_NATIVE_REQUEST || !h.status) &&
	       (h.type != CRT_NATIVE_RELEASE ||
		(!h.status && !h.opcode && !h.payload_size && h.release_count < 32));
}
CRT_GPU_HD inline bool
envelope(void *buffer, size_t bytes, crt_native_header &h, bool decode)
{
	codec c(buffer, bytes, decode);
	if (bytes < CRT_NATIVE_HEADER_SIZE || (!decode && !valid(h)))
		return false;
	const uint8_t magic[4] = {'C', 'R', 'T', 'N'};
	for (unsigned i = 0; i < 4; i++)
		if (c.integer(magic[i], 1) != magic[i])
			return false;
	if (c.integer(CRT_NATIVE_WIRE_VERSION, 1) != CRT_NATIVE_WIRE_VERSION)
		return false;
	crt_native_header v{};
	// Validate the wire integer before constructing a C++ enum. Casting an
	// arbitrary byte first makes malformed-frame validation itself undefined.
	uint64_t          type = c.integer(h.type, 1);
	if (type != CRT_NATIVE_REQUEST && type != CRT_NATIVE_REPLY && type != CRT_NATIVE_RELEASE)
		return false;
	v.type          = static_cast<crt_native_message_type>(type);
	v.release_count = static_cast<uint16_t>(c.integer(h.release_count, 2));
	v.request_id    = c.integer(h.request_id, 8);
	v.opcode        = static_cast<uint32_t>(c.integer(h.opcode, 4));
	v.payload_size  = static_cast<uint32_t>(c.integer(h.payload_size, 4));
	v.status        = static_cast<uint32_t>(c.integer(h.status, 4));
	if (c.integer(0, 4) || c.failed || !valid(v) ||
	    v.payload_size > bytes - CRT_NATIVE_HEADER_SIZE ||
	    static_cast<size_t>(v.release_count) * 8 >
		bytes - CRT_NATIVE_HEADER_SIZE - v.payload_size)
		return false;
	if (decode) {
		if (bytes != CRT_NATIVE_HEADER_SIZE + v.payload_size + v.release_count * 8)
			return false;
		codec ids(c.buffer + CRT_NATIVE_HEADER_SIZE + v.payload_size, v.release_count * 8,
			  true);
		for (unsigned i = 0; i < v.release_count; i++)
			if (!ids.integer(0, 8))
				return false;
		h = v;
	}
	return true;
}
} // namespace crt_gpu
#endif
