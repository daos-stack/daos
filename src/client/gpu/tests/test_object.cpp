/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Interpreter/state-machine tests. test_object_schema.cpp separately compares
 * the production plans with real DAOS CPU serializers. */
#include "object_fixture.h"
int
main()
{
	{
		fixture f;
		auto    bad           = f.binding.fetch;
		bad.patches[1].offset = bad.patches[0].offset;
		assert(!plan_valid(bad));
		bad                  = f.binding.fetch;
		bad.patches[0].width = 1;
		assert(!plan_valid(bad));
		bad          = f.binding.fetch;
		bad.bytes[0] = 0;
		assert(!plan_valid(bad));
		uint64_t v = 0;
		assert(clock_stamp(f.clock, 1, v));
		auto previous = v;
		assert(clock_stamp(f.clock, 1, v) && v > previous);
		assert(!clock_stamp(f.clock, f.clock.max_age_ns + 1, v));
		assert(!clock_observe(f.clock, 1, v + f.clock.max_skew_hlc + 1));
		f.clock.timer_ns = 2;
		assert(!clock_stamp(f.clock, 1, v));
	}
	{
		fixture f;
		auto    id = f.issue();
		assert(cancel(f.q, id) == status::ok);
		assert(object_drive(f.engine, 1) == status::ok);
		result r{};
		assert(poll(f.q, id, r) == status::ok && r.code == status::canceled);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	{
		fixture f;
		auto    id = f.issue();
		assert(object_drive(f.engine, 1) == status::ok);
		assert(cancel(f.q, id) == status::ok);
		assert(object_drive(f.engine, 2) == status::ok);
		assert(f.exports[0].phase == crt_gpu::export_phase::free);
		result r{};
		assert(poll(f.q, id, r) == status::ok && r.code == status::canceled);
	}
	for (bool fetch : {false, true}) {
		fixture f;
		auto    id = f.issue(fetch ? opcode::fetch : opcode::update);
		f.send();
		f.reply();
		result r{};
		assert(object_drive(f.engine, 2) == status::ok);
		assert(poll(f.q, id, r) == status::again); // reply+ACK cannot free active SEND
		f.sent();
		assert(object_drive(f.engine, 3) == status::ok);
		assert(poll(f.q, id, r) == status::ok && r.code == status::ok && r.bytes == 32 &&
		       !r.flags);
		assert(release(f.q, id) == status::ok &&
		       f.exports[0].phase == crt_gpu::export_phase::free);
	}
	{
		fixture f;
		auto    id = f.issue();
		f.send();
		f.reply(0, 7, false);
		f.sent();
		assert(object_drive(f.engine, 2) == status::ok);
		result r{};
		assert(poll(f.q, id, r) == status::again);
		assert(object_drive(f.engine, 30000000002ULL) == status::recovery);
		assert(poll(f.q, id, r) == status::again && release(f.q, id) == status::busy);
		assert(f.exports[0].phase == crt_gpu::export_phase::published);
		assert(!load(
		    f.q.accepting)); // no false completion or premature buffer release on timeout
	}
	for (int32_t backend : {0, -1006}) {
		fixture f;
		auto    id = f.issue();
		f.send();
		f.reply(backend, 8);
		f.sent();
		assert(object_drive(f.engine, 2) == status::recovery);
		result r{};
		assert(poll(f.q, id, r) == status::ok && (r.flags & needs_recovery));
		assert(r.backend_rc == backend &&
		       r.code == (backend ? status::backend : status::ok));
		assert(bool(r.flags & may_have_committed) == bool(backend));
		assert(!load(f.q.accepting));
	}
	{
		fixture f;
		f.binding.writable = 0;
		auto id            = f.issue();
		assert(object_drive(f.engine, 1) == status::ok);
		result r{};
		assert(poll(f.q, id, r) == status::ok && r.code == status::unsupported);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	{
		fixture f;
		f.regions[0].access = CRT_NATIVE_REMOTE_READ;
		auto id             = f.issue(opcode::fetch);
		assert(object_drive(f.engine, 1) == status::ok);
		result r{};
		assert(poll(f.q, id, r) == status::ok && r.code == status::invalid);
	}
	{
		fixture f;
		auto    id = f.issue();
		f.send();
		crt_gpu::fail(f.rpc, crt_gpu::error::transport);
		assert(object_drive(f.engine, 2) == status::recovery);
		result r{};
		assert(poll(f.q, id, r) == status::again && release(f.q, id) == status::busy);
		assert(f.exports[0].phase == crt_gpu::export_phase::published);
	}
	puts("GPU objects: plan validation, HLC bounds, cancellation, ownership, timeout and "
	     "recovery passed");
}
