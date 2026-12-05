/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_QUEUE_CUH
#define DAOS_GPU_QUEUE_CUH
#include <stddef.h>
#include <stdint.h>

#if defined(__CUDACC__) || defined(__CUDA__)
#define DG_HD __host__ __device__
#else
#define DG_HD
#endif

/* One producer (a GPU thread or elected warp leader) per lane. One consumer
 * claims requests in order; completions may arrive out of order. Neither a
 * timeout nor cancellation releases payload memory. Only release() after a
 * completion permits slot reuse. System-scope atomics require coherent memory
 * shared by the host and GPU. The object factory uses managed storage with
 * GPU-only concurrent access; host access is restricted to setup/teardown.
 * Do not memcpy queue storage or mutate descriptor fields after publication.
 */
namespace daos_gpu
{
enum class status : int32_t {
	ok            = 0,
	again         = 1,
	invalid       = 2,
	stale         = 3,
	busy          = 4,
	stopped       = 5,
	unsupported   = 6,
	canceled      = 7,
	exhausted     = 8,
	backend       = 9,
	protocol      = 10,
	recovery      = 11,
	not_empty     = 12,
	not_directory = 13,
	is_directory  = 14
};
enum class opcode : uint32_t {
	fetch     = 1,
	update    = 2,
	read      = 3,
	write     = 4,
	stat      = 5,
	sync      = 6,
	punch     = 7,
	truncate  = 8,
	lookup    = 9,
	create    = 10,
	mkdir     = 11,
	close     = 12,
	readdir   = 13,
	rewinddir = 14,
	unlink    = 15,
	rmdir     = 16,
	rename    = 17
};
enum class state : uint32_t { free = 0, ready = 1, active = 2, done = 3 };
struct atomic32 {
	alignas(4) uint32_t value;
};
DG_HD inline uint32_t
load(const atomic32 &a)
{
#ifdef __CUDA_ARCH__
	uint32_t v = atomicAdd_system(const_cast<unsigned *>(&a.value), 0);
	__threadfence_system();
	return v;
#else
	return __atomic_load_n(&a.value, __ATOMIC_ACQUIRE);
#endif
}
DG_HD inline void
store(atomic32 &a, uint32_t v)
{
#ifdef __CUDA_ARCH__
	__threadfence_system();
	atomicExch_system(&a.value, v);
#else
	__atomic_store_n(&a.value, v, __ATOMIC_RELEASE);
#endif
}
DG_HD inline uint32_t
exchange(atomic32 &a, uint32_t v)
{
#ifdef __CUDA_ARCH__
	__threadfence_system();
	uint32_t old = atomicExch_system(&a.value, v);
	__threadfence_system();
	return old;
#else
	return __atomic_exchange_n(&a.value, v, __ATOMIC_ACQ_REL);
#endif
}
struct request {
	opcode   operation;
	uint32_t handle; /* Immutable context-local host-exported handle index. */
	uint32_t buffer; /* Registered allocation ID, or destination parent for rename. */
	uint32_t reserved;
	uint64_t buffer_offset, length, file_offset;
	uint64_t record_offset, epoch; /* Internal array extent/snapshot; zero for KV requests. */
	uint32_t dkey_length, akey_length;
	uint8_t  dkey[255];
	union {
		uint8_t akey[257];
		uint8_t destination[255]; /* Rename destination component, akey_length bytes. */
	};
};
enum result_flags : uint32_t {
	needs_recovery     = 1u,
	may_have_committed = 2u,
	partial_io         = 4u,
	directory_eof      = 8u
};
struct result {
	status   code;
	int32_t  backend_rc; /* Device object/DFS I/O: negative DER. */
	uint64_t bytes;
	uint32_t flags = 0;
	uint64_t value = 0, epoch = 0; /* File stat: size and maximum modification epoch. */
};
struct ticket {
	uint64_t sequence;
	uint32_t lane;
	uint32_t reserved;
};
struct alignas(64) slot {
	atomic32 phase, cancel;
	uint64_t sequence;
	request  req;
	result   completion;
};
struct alignas(64) lane {
	uint64_t produced, consumed; /* Each has exactly one owner. */
};
struct context {
	slot    *slots;
	lane    *lanes;
	uint32_t lane_count, depth;
	atomic32 accepting;
};
DG_HD inline bool
valid(const context &c, uint32_t l)
{
	return c.slots && c.lanes && c.depth && l < c.lane_count;
}
DG_HD inline status
submit(context &c, uint32_t l, const request &r, ticket &out)
{
	if (!valid(c, l) || r.reserved ||
	    (!r.length && (r.operation == opcode::fetch || r.operation == opcode::update)) ||
	    r.dkey_length > sizeof(r.dkey) ||
	    (r.operation == opcode::rename ? r.akey_length > sizeof(r.destination)
					   : r.akey_length > sizeof(r.akey)) ||
	    r.operation < opcode::fetch || r.operation > opcode::rename ||
	    r.buffer_offset > UINT64_MAX - r.length || r.file_offset > UINT64_MAX - r.length)
		return status::invalid;
	if ((r.operation == opcode::fetch || r.operation == opcode::update) &&
	    (!r.dkey_length || !r.akey_length))
		return status::invalid;
	if (!load(c.accepting))
		return status::stopped;
	uint64_t n = c.lanes[l].produced;
	/* Never recycle a sequence number; callers create a new drained context. */
	if (n == UINT64_MAX)
		return status::exhausted;
	slot &s = c.slots[static_cast<size_t>(l) * c.depth + n % c.depth];
	if (load(s.phase) != static_cast<uint32_t>(state::free))
		return status::again;
	s.sequence = n;
	s.req      = r;
	store(s.cancel, 0);
	store(s.phase, static_cast<uint32_t>(state::ready));
	c.lanes[l].produced = n + 1;
	out                 = ticket{n, l, 0};
	return status::ok;
}
/* Owner-only claim, used by the device request engine.
 * Consumer cannot read a producer's sequence counter (a non-atomic field).
 */
DG_HD inline slot *
claim(context &c, uint32_t l)
{
	if (!valid(c, l))
		return nullptr;
	uint64_t n = c.lanes[l].consumed;
	if (n == UINT64_MAX)
		return nullptr;
	slot &s = c.slots[static_cast<size_t>(l) * c.depth + n % c.depth];
	if (load(s.phase) != static_cast<uint32_t>(state::ready) || s.sequence != n)
		return nullptr;
	store(s.phase, static_cast<uint32_t>(state::active));
	c.lanes[l].consumed = n + 1;
	return &s;
}
DG_HD inline status
complete(slot &s, const result &r)
{
	if (load(s.phase) != static_cast<uint32_t>(state::active))
		return status::invalid;
	if (r.bytes > s.req.length)
		return status::invalid;
	s.completion = r;
	store(s.phase, static_cast<uint32_t>(state::done));
	return status::ok;
}
DG_HD inline status
lookup(context &c, ticket t, slot *&out)
{
	out = nullptr;
	if (!valid(c, t.lane) || t.reserved)
		return status::invalid;
	slot    &s = c.slots[static_cast<size_t>(t.lane) * c.depth + t.sequence % c.depth];
	uint32_t p = load(s.phase);
	if (p == static_cast<uint32_t>(state::free) || s.sequence != t.sequence)
		return status::stale;
	out = &s;
	return status::ok;
}
/* Ticket operations belong to the lane producer, serialized with submit(). */
DG_HD inline status
poll(context &c, ticket t, result &out)
{
	slot  *s;
	status rc = lookup(c, t, s);
	if (rc != status::ok)
		return rc;
	if (load(s->phase) != static_cast<uint32_t>(state::done))
		return status::again;
	out = s->completion;
	return status::ok;
}
DG_HD inline status
cancel(context &c, ticket t)
{
	slot  *s;
	status rc = lookup(c, t, s);
	if (rc == status::ok)
		store(s->cancel, 1);
	return rc;
}
DG_HD inline status
release(context &c, ticket t)
{
	slot  *s;
	status rc = lookup(c, t, s);
	if (rc != status::ok)
		return rc;
	if (load(s->phase) != static_cast<uint32_t>(state::done))
		return status::busy;
	store(s->phase, static_cast<uint32_t>(state::free));
	return status::ok;
}
} /* namespace daos_gpu */
#endif
