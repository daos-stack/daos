/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <daos_gpu/requests.cuh>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
using namespace daos_gpu;
int
main()
{
	slot    slots[4]{};
	lane    lanes[2]{};
	context c{slots, lanes, 2, 2, {1}};
	ticket  t{}, second{};
	result  out{};
	assert(object_io(c, 0, opcode::fetch, 0, "d", 1, "a", 1, 0, 0, 16, t) == status::ok);
	assert(poll(c, t, out) == status::again);
	assert(release(c, t) == status::busy);
	assert(cancel(c, t) == status::ok);
	auto *s = claim(c, 0);
	assert(s && load(s->cancel));
	assert(complete(*s, {status::ok, 0, 17}) == status::invalid);
	assert(complete(*s, {status::canceled, 0, 0}) == status::ok);
	assert(poll(c, t, out) == status::ok && out.code == status::canceled);
	assert(file_io(c, 0, opcode::read, 0, 100, 0, 0, 16, second) == status::ok);
	assert(file_io(c, 0, opcode::read, 0, 100, 0, 0, 16, second) == status::again);
	assert(release(c, t) == status::ok);
	assert(release(c, t) == status::stale);
	s = claim(c, 0);
	assert(s && complete(*s, {status::ok, 0, 3}) == status::ok);
	assert(release(c, second) == status::ok);
	assert(file_io(c, 0, opcode::write, 0, UINT64_MAX, 0, 0, 16, t) == status::invalid);
	assert(object_io(c, 0, opcode::update, 0, "d", 65, "a", 1, 0, 0, 1, t) == status::invalid);
	store(c.accepting, 0);
	assert(file_io(c, 0, opcode::read, 0, 0, 0, 0, 16, t) == status::stopped);

	/* Real concurrent publication/reuse, including wraparound and independent
	 * lanes, catches descriptor/result visibility races under TSan. */
	constexpr unsigned       count = 50000, nlanes = 4, depth = 8;
	std::vector<slot>        qs(nlanes * depth);
	std::vector<lane>        ls(nlanes);
	context                  concurrent{qs.data(), ls.data(), nlanes, depth, {1}};
	std::vector<std::thread> producers;
	for (unsigned l = 0; l < nlanes; l++)
		producers.emplace_back([&, l] {
			for (unsigned i = 0; i < count; i++) {
				ticket id{};
				while (file_io(concurrent, l, opcode::read, l, i, 0, 0, 8, id) ==
				       status::again)
					std::this_thread::yield();
				result r{};
				while (poll(concurrent, id, r) == status::again)
					std::this_thread::yield();
				assert(r.code == status::ok && r.bytes == 8 &&
				       r.backend_rc == int(i));
				assert(release(concurrent, id) == status::ok);
			}
		});
	unsigned completed = 0;
	while (completed < count * nlanes) {
		for (unsigned l = 0; l < nlanes; l++) {
			auto *entry = claim(concurrent, l);
			if (entry) {
				assert(entry->req.handle == l);
				assert(complete(*entry, {status::ok, int(entry->req.file_offset),
							 8}) == status::ok);
				completed++;
			}
		}
	}
	for (auto &p : producers)
		p.join();
	puts("GPU queues: ownership, cancellation, stale tickets and concurrent wraparound passed");
}
