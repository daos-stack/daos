/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_TRANSACTION_CUH
#define DAOS_GPU_TRANSACTION_CUH
#include "transaction_types.h"
#include "object.cuh"
namespace daos_gpu
{
/* DAOS CPD contains raw C structs as well as native-proc network integers.
 * Encode raw Linux little-endian structs field by field; never copy padding,
 * host pointers or a compiler-dependent GPU structure representation.
 */
DG_HD inline void
tx_raw(crt_gpu::codec &c, uint64_t value, unsigned width)
{
	for (unsigned b = 0; b < width; b++)
		c.integer((value >> (b * 8)) & 255, 1);
}
DG_HD inline void
tx_copy(crt_gpu::codec &c, const uint8_t *source, uint32_t size)
{
	auto *p = c.span(size);
	if (p)
		for (uint32_t i = 0; i < size; i++)
			p[i] = source[i];
}
DG_HD inline void
tx_oid(crt_gpu::codec &c, dg_oid oid, uint32_t shard)
{
	tx_raw(c, oid.lo, 8);
	tx_raw(c, oid.hi, 8);
	tx_raw(c, shard, 4);
	tx_raw(c, 2, 4); // healthy jump-v2 object layout version
}
DG_HD inline bool
tx_is_read(uint32_t kind)
{
	return kind == DG_TX_READ || kind == DG_TX_READ_DKEY;
}
DG_HD inline bool
tx_writes_target(const dg_transaction &t, uint32_t target)
{
	for (uint32_t i = 0; i < t.op_count; i++)
		if (t.ops[i].target == target && !tx_is_read(t.ops[i].kind))
			return true;
	return false;
}
DG_HD inline bool
tx_valid(const dg_transaction_plan &p, const dg_transaction &t)
{
	if (p.abi != DG_TRANSACTION_ABI || !p.version || p.opcode != 0x040a0012 || !t.stamp ||
	    !t.epoch || t.epoch == UINT64_MAX || t.epoch > t.stamp || !t.target_count ||
	    t.target_count > DG_TRANSACTION_TARGETS || !t.op_count ||
	    t.op_count > DG_TRANSACTION_OPS)
		return false;
	uint64_t value_bytes = 0;
	uint32_t attributes  = 0;
	bool     uuid = false, writing = false;
	for (unsigned i = 0; i < 16; i++)
		uuid = uuid || t.uuid[i];
	if (!uuid)
		return false;
	for (uint32_t n = 0; n < t.target_count; n++) {
		if (t.targets[n].rank > 0xffffff || t.targets[n].tag > 255)
			return false;
		bool used = false;
		for (uint32_t i = 0; i < t.op_count; i++)
			used = used || t.ops[i].target == n;
		if (!used)
			return false;
		for (uint32_t j = 0; j < n; j++)
			if (t.targets[n].id == t.targets[j].id ||
			    (t.targets[n].rank == t.targets[j].rank &&
			     t.targets[n].tag == t.targets[j].tag))
				return false;
	}
	for (uint32_t i = 0; i < t.op_count; i++) {
		const auto &o    = t.ops[i];
		uint32_t    type = uint32_t(o.oid.hi >> 56);
		if ((type != 0 && type != 13) || ((o.oid.hi >> 48) & 255) != 1 ||
		    ((o.kind == DG_TX_INODE_UPDATE || o.kind == DG_TX_PUNCH_DKEY ||
		      o.kind == DG_TX_READ_DKEY || o.kind == DG_TX_XATTR_UPDATE ||
		      (o.kind == DG_TX_READ && o.name_length)) &&
		     type != 0))
			return false;
		uint32_t groups = uint32_t(o.oid.hi >> 32) & 65535;
		if (!groups || (groups != 65535 && (groups > DG_MAX_SHARDS || o.shard >= groups)))
			return false;
		if (o.kind > DG_TX_XATTR_UPDATE || o.target >= t.target_count ||
		    o.shard >= DG_MAX_SHARDS || (!o.oid.lo && !o.oid.hi) || o.name_length > 255 ||
		    (o.kind == DG_TX_PUNCH_OBJECT && o.name_length) ||
		    ((o.kind == DG_TX_INODE_UPDATE || o.kind == DG_TX_PUNCH_DKEY ||
		      o.kind == DG_TX_READ_DKEY || o.kind == DG_TX_XATTR_UPDATE) &&
		     !o.name_length))
			return false;
		for (uint32_t b = 0; b < o.name_length; b++)
			if (!o.name[b] || o.name[b] == '/')
				return false;
		if ((o.name_length == 1 && o.name[0] == '.') ||
		    (o.name_length == 2 && o.name[0] == '.' && o.name[1] == '.'))
			return false;
		if (o.kind == DG_TX_XATTR_UPDATE) {
			if (++attributes > DG_XATTR_COUNT || o.akey_length < 2 ||
			    o.akey_length > DG_XATTR_KEY || o.akey[0] != 'x' || o.akey[1] != ':' ||
			    o.value_length > DG_XATTR_VALUE || o.value_offset > t.value_capacity ||
			    o.value_length > t.value_capacity - o.value_offset ||
			    (o.value_length && !t.values))
				return false;
			for (uint32_t b = 0; b < o.akey_length; b++)
				if (!o.akey[b])
					return false;
			value_bytes += o.value_length;
			if (value_bytes > DG_XATTR_VALUE)
				return false;
		}
		if (tx_is_read(o.kind)) {
			if (writing)
				return false;
		} else if (!writing) {
			if (o.target)
				return false;
			writing = true;
		}
	}
	return writing;
}
/* Encodes the CRTP payload, without a CaRT request header. Callers must reserve
 * and retain the RPC slot until both reply and local SEND have completed.
 * A rejected/oversized encode is never a submitted transaction.
 */
DG_HD inline bool
tx_encode(const dg_transaction_plan &p, const dg_transaction &t, uint64_t id, uint32_t timeout,
	  void *output, uint32_t capacity, uint32_t &used)
{
	used = 0;
	if (!output || !id || !timeout || !tx_valid(p, t))
		return false;
	if (capacity > DG_TRANSACTION_FRAME - CRT_NATIVE_HEADER_SIZE)
		capacity = DG_TRANSACTION_FRAME - CRT_NATIVE_HEADER_SIZE;
	crt_gpu::codec c(output, capacity, false);
	c.prefix();
	c.integer(1, 1);
	c.integer(0, 1);
	c.integer(40, 2);
	c.integer(t.stamp, 8);
	c.integer(id, 8);
	c.integer(p.opcode, 4);
	c.integer(0, 4);
	c.integer(UINT32_MAX, 4);
	c.integer((t.targets[0].rank << 8) | t.targets[0].tag, 4);
	c.integer(timeout, 4);
	tx_copy(c, p.pool, 16);
	tx_copy(c, p.coh, 16);
	tx_copy(c, p.container, 16);
	c.integer(p.version, 4);
	c.integer((1u << 9) | (1u << 2), 4); // ORF_LEADER | ORF_DTX_SYNC
	uint32_t groups = 0, leader = 0;
	for (uint32_t i = 0; i < t.target_count; i++)
		groups += tx_writes_target(t, i);
	while (tx_is_read(t.ops[leader].kind))
		leader++;
	c.integer(1, 8); // one transaction per CPD
	c.integer(1, 4); // DCST_HEAD
	c.integer(1, 4);
	tx_copy(c, t.uuid, 16);
	c.integer(t.stamp, 8);
	tx_oid(c, t.ops[leader].oid, t.ops[leader].shard);
	tx_raw(c, t.epoch, 8);
	tx_raw(c, t.epoch, 8);
	tx_raw(c, 0, 8); // chosen epoch, no uncertainty or padding
	uint32_t group_bytes = groups > 1 ? groups * 12 : 0;
	uint32_t data_bytes  = t.target_count * 8 + group_bytes;
	c.integer(16 + data_bytes, 4);
	tx_raw(c, t.target_count, 4);
	tx_raw(c, groups, 4);
	tx_raw(c, data_bytes, 4);
	tx_raw(c, groups == 1 ? 3 : 2, 2); // CONTAIN_LEADER; single-group REP
	tx_raw(c, 0, 2);
	for (uint32_t i = 0; i < t.target_count; i++) {
		tx_raw(c, t.targets[i].id, 4);
		tx_raw(c, tx_writes_target(t, i) ? 0 : 1, 4); // DTF_RDONLY
	}
	// Each non-replicated modified target is its own recovery group.
	if (groups > 1)
		for (uint32_t i = 0; i < t.target_count; i++)
			if (tx_writes_target(t, i)) {
				tx_raw(c, 1, 4);
				tx_raw(c, 1, 2);
				tx_raw(c, 0, 2);
				tx_raw(c, t.targets[i].id, 4);
			}
	c.integer(1, 8);
	c.integer(2, 4); // DCST_REQ_CLI: leader forwarding requires the client tag
	c.integer(t.op_count, 4);
	for (uint32_t i = 0; i < t.op_count; i++) {
		const auto &o     = t.ops[i];
		bool        inode = o.kind == DG_TX_INODE_UPDATE || o.kind == DG_TX_XATTR_UPDATE ||
			     (o.kind == DG_TX_READ && o.name_length);
		c.integer(tx_is_read(o.kind) ? 1 : o.kind == DG_TX_XATTR_UPDATE ? 0 : o.kind, 2);
		c.integer(0, 2); // no EC targets
		c.integer(inode ? 1 : 0, 4);
		tx_oid(c, o.oid, 0); // Client serializer carries shard IDs in dispatch entries
		c.integer(o.name_length, 8);
		tx_copy(c, o.name, o.name_length);
		c.integer(o.name_length ? object_hash(o.name, o.name_length) : 0, 8);
		c.integer(0, 8); // DTX validates reads, no standalone condition flags
		if (!inode)
			continue;
		if (o.kind == DG_TX_INODE_UPDATE || o.kind == DG_TX_XATTR_UPDATE) {
			c.integer(0, 1); // no dkey checksum
			c.integer(1, 4); // one IOD
			c.integer(0, 4); // no EC I/O descriptions
			c.integer(0, 4); // no offsets
			c.integer(0, 1); // no IOD checksums
		}
		const uint8_t key[9] = {'D', 'F', 'S', '_', 'I', 'N', 'O', 'D', 'E'};
		bool          attr   = o.kind == DG_TX_XATTR_UPDATE;
		c.integer(attr ? o.akey_length : 9, 8);
		tx_copy(c, attr ? o.akey : key, attr ? o.akey_length : 9);
		tx_raw(c, attr ? 1 : 2, 4);              // DAOS_IOD_ARRAY (raw enum)
		c.integer(attr ? o.value_length : 1, 8); // SINGLE size or byte records
		c.integer(0, 8);
		c.integer(1, 4);
		if (o.kind == DG_TX_INODE_UPDATE || attr)
			c.integer(attr ? 0 : 1, 4); // IOD_REC_EXIST
		if (!attr) {
			tx_raw(c, 0, 8);
			tx_raw(c, 88, 8);
		}
		if (o.kind == DG_TX_INODE_UPDATE || o.kind == DG_TX_XATTR_UPDATE) {
			c.integer(o.shard, 4); // start shard
			c.integer(0, 4);       // inline SGL
			c.integer(1, 4);
			c.integer(attr && !o.value_length ? 0 : 1, 4);
			c.integer(attr ? o.value_length : 88, 8);
			if (attr) {
				if (o.value_length)
					tx_copy(c, t.values + o.value_offset, o.value_length);
			} else
				tx_copy(c, o.inode, 88);
		}
	}
	c.integer(1, 8);
	c.integer(4, 4); // DCST_ENT
	c.integer(t.target_count, 4);
	for (uint32_t target = 0; target < t.target_count; target++) {
		uint32_t reads = 0, writes = 0;
		for (uint32_t i = 0; i < t.op_count; i++)
			if (t.ops[i].target == target) {
				reads += tx_is_read(t.ops[i].kind);
				writes += !tx_is_read(t.ops[i].kind);
			}
		c.integer(reads, 4);
		c.integer(writes, 4);
		for (uint32_t i = 0; i < t.op_count; i++)
			if (t.ops[i].target == target) {
				tx_raw(c, t.ops[i].shard, 4);
				tx_raw(c, t.ops[i].shard, 4);
				tx_raw(c, i, 4);
				tx_raw(c, 0, 4);
			}
	}
	c.integer(1, 8);
	c.integer(5, 4); // DCST_TGT
	c.integer(t.target_count, 4);
	for (uint32_t i = 0; i < t.target_count; i++) {
		tx_raw(c, t.targets[i].rank, 4);
		tx_raw(c, 0, 8); // shard / shard_id unused by CPU dispatcher
		tx_raw(c, t.targets[i].id, 4);
		tx_raw(c, t.targets[i].tag, 2);
		tx_raw(c, 0, 2);
	}
	if (!c.finish())
		return false;
	used = uint32_t(c.position);
	return true;
}
struct transaction_reply {
	int32_t  rc      = 0;
	uint32_t version = 0;
	uint64_t hlc = 0, epoch = 0;
};
DG_HD inline bool
tx_decode(void *payload, uint32_t bytes, uint64_t id, transaction_reply &r)
{
	crt_gpu::codec c(payload, bytes, true);
	r = {};
	if (!id || !c.prefix() || c.integer(0, 1) != 1 || c.integer(0, 1) || c.integer(0, 2) != 24)
		return false;
	r.hlc = c.integer(0, 8);
	if (c.integer(0, 8) != id)
		return false;
	r.rc = int32_t(c.integer(0, 4));
	if (r.rc)
		return r.rc < 0 && c.finish();
	r.rc      = int32_t(c.integer(0, 4));
	r.version = uint32_t(c.integer(0, 4));
	if (r.rc > 0)
		return false;
	uint64_t count = c.integer(0, 8);
	if (count > 1 || (!r.rc && count != 1))
		return false;
	if (count)
		r.epoch = c.integer(0, 8);
	if (c.integer(0, 8) != count)
		return false;
	if (count) {
		int32_t sub = int32_t(c.integer(0, 4));
		if (sub > 0)
			return false;
		if (!r.rc)
			r.rc = sub;
	}
	return c.finish() && (r.rc || (r.epoch && r.epoch != UINT64_MAX));
}
/* Owns one CPD RPC. The caller must progress the transport and keep plan,
 * transaction and session storage alive until finished, or until host recovery
 * has revoked the session. No retries occur after a possibly accepted mutation.
 */
struct transaction_state {
	crt_gpu::rpc *rpc     = nullptr;
	dg_clock     *clock   = nullptr;
	uint32_t      version = 0, index = 0;
	uint64_t      id = 0, deadline = 0, epoch = 0;
	bool          active = false;
};
DG_HD inline status
tx_start(transaction_state &s, const dg_transaction_plan &p, dg_transaction &t, crt_gpu::rpc &rpc,
	 dg_clock &clock, uint64_t timer, uint32_t timeout_seconds)
{
	if (s.active)
		return status::busy;
	if (!timeout_seconds || timeout_seconds > 3600 || !crt_gpu::configuration(rpc))
		return status::invalid;
	uint64_t timeout = uint64_t(timeout_seconds) * 1000000000ULL;
	if (timer > UINT64_MAX - timeout || !clock_stamp(clock, timer, t.stamp))
		return status::recovery;
	for (unsigned i = 0; i < 16; i++)
		t.uuid[i] = clock.uuid[i];
	if (!tx_valid(p, t))
		return status::invalid;
	uint64_t seconds = t.stamp / 16 / 1000000000ULL + 1609459200ULL;
	if (seconds > UINT32_MAX - timeout_seconds)
		return status::recovery;
	uint32_t index = 0, capacity = 0, bytes = 0;
	uint8_t *payload = nullptr;
	auto     rc      = crt_gpu::reserve(rpc, p.opcode, index, payload, capacity);
	if (rc == crt_gpu::error::again)
		return status::again;
	if (rc != crt_gpu::error::ok)
		return status::recovery;
	uint64_t id = rpc.calls[index].id;
	if (!tx_encode(p, t, id, uint32_t(seconds + timeout_seconds), payload, capacity, bytes)) {
		(void)crt_gpu::abandon(rpc, index);
		return status::invalid;
	}
	if (crt_gpu::commit(rpc, index, bytes) != crt_gpu::error::ok) {
		(void)crt_gpu::abandon(rpc, index);
		return status::recovery;
	}
	s.rpc      = &rpc;
	s.clock    = &clock;
	s.version  = p.version;
	s.index    = index;
	s.id       = id;
	s.deadline = timer + timeout;
	s.epoch    = t.epoch;
	s.active   = true;
	return status::ok;
}
DG_HD inline status
tx_drive(transaction_state &s, uint64_t timer, bool canceled, result &done, bool &finished)
{
	finished = false;
	if (!s.active || !s.rpc || !s.clock)
		return status::invalid;
	auto &rpc = *s.rpc;
	if (canceled && rpc.calls[s.index].state == crt_gpu::call_state::queued) {
		if (crt_gpu::abandon(rpc, s.index) != crt_gpu::error::ok)
			return status::recovery;
		s.active = false;
		done     = {status::canceled, 0, 0};
		finished = true;
		return status::ok;
	}
	const uint8_t *payload = nullptr;
	uint32_t       bytes = 0, remote = 0;
	auto           rc = crt_gpu::result(rpc, s.index, s.id, payload, bytes, remote);
	if (rc == crt_gpu::error::again && timer < s.deadline)
		return status::again;
	if (rc != crt_gpu::error::ok) {
		// No false completion: ownership survives timeout or a broken QP.
		crt_gpu::fail(rpc, crt_gpu::error::recovery);
		return status::recovery;
	}
	transaction_reply reply{};
	bool parsed  = !remote && tx_decode(const_cast<uint8_t *>(payload), bytes, s.id, reply);
	bool recover = !parsed || !clock_observe(*s.clock, timer, reply.hlc) ||
		       reply.version != s.version || reply.rc || reply.epoch != s.epoch;
	done = {parsed ? (reply.rc ? status::backend : status::ok) : status::protocol,
		parsed ? reply.rc : 0, 0};
	done.epoch = parsed ? reply.epoch : 0;
	if (recover) {
		done.flags = needs_recovery | may_have_committed;
		crt_gpu::fail(rpc, crt_gpu::error::recovery);
	}
	// Once sent, cancellation must report the actual commit outcome. Reporting
	// canceled here could cause an application to repeat a completed rename.
	if (crt_gpu::release(rpc, s.index, s.id) != crt_gpu::error::ok)
		return status::recovery;
	s.active = false;
	finished = true;
	return recover ? status::recovery : status::ok;
}
} // namespace daos_gpu
#endif
