# DAOS-19769: safe VOS iterators during aggregation and scrubbing

- Branch: `grom72/DAOS-19769`
- Merge base with `origin/master`: `1381bc8b6d0da406664b7f1ba05ce6babdc08948`
- Updated: 2026-12-18, after local commit reorganization.
- Status: current design summary; not a declaration of production readiness.

The current implementation uses cursor revalidation, eviction-triggered restart, and a thread-local object iterator registry for direct RECX removal. It does **not** defer aggregation object-wide or maintain `VOS_OI_AGG_DEFERRED` markers. Appendix B records an earlier prototype and is retained as historical design context only. For current implementation and test details, see [vos-iterator-aggregation-safety.md](../../design/vos-iterator-aggregation-safety.md).

## 1. Problem origin: DAOS-19721

[DAOS-19721](https://daosio.atlassian.net/browse/DAOS-19721) reports an engine rank abort on a test cluster. The scrubber log first reports a checksum mismatch at RECX chunk `#34`, followed by an assertion failure in `btr_probe_embedded()`: `Embedded root is incompatible with integer keys`.

Core analysis and [PR #19182](https://github.com/daos-stack/daos/pull/19182) point to a DKEY iterator probing a freed tree root: the probe accessed `obj->obj_df->vo_tree` after its memory had been freed and reused. The checksum report therefore does not necessarily mean persistent data corruption; in the analyzed case it was a consequence of invalid memory access.

A scenario consistent with the symptom is that the scrubber checks RECX data in chunks and yields; an independent operation punches the object or key in the meantime. Aggregation then considers the entry fully punched, removes its tree, and GC reclaims the memory. When the iterator resumes, a child cursor may still refer to the old root. The exact operation sequence that freed this specific root in the cluster incident was not reconstructed from the logs. The reporter's suggestion of delayed metadata reclamation with MD-on-SSD was a hypothesis, not a confirmed part of the cause.

The report describes I/O workloads during rebuild, followed by container destruction; the abort occurred later, when the system was not actively in use. Related [DAOS-19769](https://daosio.atlassian.net/browse/DAOS-19769) concerns iterator resumption on freed EVT nodes after aggregation and GC.

## 2. General problem and limits of existing protections

Recursive `vos_iterate_obj()` maintains separate cursors for `OBJ → DKEY → AKEY → RECX/SINGLE`. The scrubber may be checking a RECX value checksum while other VOS work removes its parent DKEY/AKEY or the whole object. A punch is a logical deletion; aggregation may subsequently remove tree entries, and GC frees their memory.

Before this branch, iterators had several validation mechanisms, but none alone guaranteed tree lifetime:

- `it_ref_cnt` keeps the iterator structure and parent-child relationship alive; it does not keep every persistent tree root referenced by the cursors alive.
- An anchor describes a position to search again, but does not pin the tree or protect its nodes from reclamation.
- `vos_iter_validate_internal()` reacts to scheduler-sequence changes and validates the parent chain. If the sequence has not changed, this validation path may not run.
- A GE search may find the next entry after the current one is deleted. Code must distinguish “current entry disappeared” from “current entry still exists” to avoid using a child cursor against an old subtree or skipping the next entry.
- RECX checksum data and the checksum pointer may originate from EVT. A cursor or pointer alone does not guarantee that the record remains alive across a yield.

PR #19182 added position validation after re-probing, the correct RECX anchor, and a copy of checksums before yielding. These are general iterator safeguards; they do not protect every tree-reclamation path by themselves.

## 3. Proposed solution sketch

The current branch complements the #19182 cursor validation with two mechanisms:

1. **Revalidate after interleaving.** When VOS observes a scheduler-sequence change, it re-probes the parent chain and current anchor. If the cursor no longer identifies the same entry, the recursive walk restarts at the affected level.
2. **Restart after eviction.** Nested iterators check whether their cache object was evicted even when the scheduler sequence did not change. An invalid child cursor causes a restart from OBJ; the scrubber clears per-object duplicate-detection state.
3. **Guard direct RECX removal.** Ordinary DKEY-through-RECX iterators register their object in a thread-local list. `vos_obj_array_remove()` checks that list and returns `-DER_BUSY` before beginning its update when the object is registered on the current thread.

The registry is object-granular and local to one OS thread. It can observe ULTs on the same execution stream, but is not a cross-stream lock. Punch remains allowed; DKEY/AKEY punch is logical, while aggregation may later mutate trees and reclaim memory. Direct RECX removal inserts EVT removal records and can structurally modify EVT metadata without immediately freeing payload. Physical `vos_obj_del_key()` uses `dbtree_delete()` and is not covered by this guard.

## 4. Architecture-review rationale

The motivating failure is a child cursor outliving the tree state it references. A scheduler sequence is useful evidence of interleaving, but an unchanged sequence does not prove that the cached object was not evicted. Revalidation and eviction restart address those cursor-lifetime cases without requiring aggregation to defer an entire object's subtree.

**Tradeoff:** direct RECX removal currently checks at object granularity. This is conservative and may return `-DER_BUSY` for an unrelated DKEY/AKEY/RECX in the same object. Narrower key/range tracking could reduce false conflicts, but must include all metadata mutations on the path and use correct RECX overlap semantics.

**Remaining safety boundary:** the iterator registry is `__thread`; it does not coordinate another OS thread. `vos_obj_del_key()` physically removes B-tree keys and is not guarded. The VOS251 DKEY/AKEY cases exercise punch plus aggregation, not physical deletion of the current DKEY/AKEY. Those paths require explicit audit and tests before claiming complete mutation coverage.

**Decisions still requiring evidence:** Is same-execution-stream ownership guaranteed at all call sites? Can `vos_obj_del_key()` overlap an active iterator? Do all callers retry `-DER_BUSY` safely? What retry progress or bound is appropriate for the shared `OBJ_CHECK_EAGAIN()` macro?

## Appendix A. Object-use registration details

After successful `vos_iter_prepare()`, an iterator at levels `VOS_ITER_DKEY` through `VOS_ITER_RECX` calls `vos_obj_iter_hold()` and sets `it_obj_pinned`, unless `param->ip_flags == VOS_IT_KEY_TREE`. The test is equality, not a bitmask test; combined flag values are therefore not excluded by that condition.

In [vos_obj.h](../../src/vos/vos_obj.h), the cache object has `obj_iter_refs` and `obj_iter_link`. In [vos_obj_cache.c](../../src/vos/vos_obj_cache.c), `iterated_objects` is a separate list for each OS thread. The first hold adds the object to the list, subsequent holds increment its count, and the last release removes it. Lookup uses container and OID. `iter_decref()` releases the registration when the last iterator reference is dropped.

`it_obj_pinned` means “this iterator registered object use”; it does not prove that every persistent root is pinned. LRU cache references and `obj_iter_refs` are different mechanisms. Registration is not global across OS threads.

## Appendix B. Aggregation, DTX, and HAE details

**Historical prototype; not implemented by the current branch.** Earlier drafts proposed skipping aggregation for an object in use, marking it for a later pass, and withholding HAE advancement. The current branch does not add `oi_iter_defer_if_busy()`, `VOS_OI_AGG_DEFERRED`, or object-wide aggregation deferral. Aggregation and GC remain separate operations whose cursor invalidation is handled by iterator eviction detection and restart.

General VOS semantics still apply: a snapshot is a persistent read point, not a data copy; a punch is logical deletion; aggregation may remove versions and modify trees; GC later reclaims unreferenced memory.

## Appendix C. Eviction and scrubber restart details

`vos_iter_obj_evicted()` checks the cache object associated with DKEY/AKEY/SINGLE/RECX iterators. It is checked before scheduler-sequence validation in `vos_iter_validate_internal()`, after callbacks, and after returning from recursion. On eviction, it sets the probe level to OBJ, clears child anchors, and re-probes the object from its current position (`probe_flags = 0`). If the object still exists, it may be visited again; if it does not, GE may find the next entry.

In the scrubber, `sc_reset_object_checks()` clears the remembered OID, DKEY, IOD, and epochs, while retaining the container ID. This allows an object that still exists to be checked again instead of being treated as already visited. Copying checksums before yield and validating position after re-probing come from #19182.

Cache eviction does not mean removal from the OI or deletion of payload. An entry may be evicted by LRU or explicitly invalidated; if an iterator holds a reference, memory may not be freed immediately, but the eviction mark invalidates cursor assumptions. `CSUM_SCRUBBING_19` forces eviction of a live object without punching it.

## Appendix D. Test details and scope

Historical local verification performed on 2026-12-09 for the older documented HEAD: `pool_scrubbing_tests` 29/29 PASS; the `VOS251` filter exited with code 0. These results were not rerun after the current local commit reorganization and do not represent CI or cluster validation.

| Test | What it checks | What it does not prove by itself |
| --- | --- | --- |
| `CSUM_SCRUBBING_15` | Punches the object during a scrub yield after one checksum chunk, aggregates through epoch 3, and drains GC. Verifies epoch 1/2 fetches are nonexistent, epoch 4 remains readable, and corruption at epoch 3 is detected. | Cross-execution-stream behavior or production scheduling beyond the controlled fault-injection hook. |
| `CSUM_SCRUBBING_16` | Aggregates away an older SINGLE version while the scrubber is positioned at it, then verifies iterator validation requests a restart/re-probe and corruption in the newer version is still detected. | Cross-execution-stream behavior or the original cluster schedule. |
| `CSUM_SCRUBBING_17–18` | Scrubber continuation across later objects and eventual reclamation after punch/aggregation. | Full cross-thread guarantees or progress for every range. |
| `CSUM_SCRUBBING_19` | Explicit eviction of an in-use, still-existing object during scrubbing; the scrubber checks its AKEYs and proceeds to the next object. | All callbacks, DTX abort, or deletion and recreation of the same OID. The yield hook increments the test sequence, so the test does not isolate eviction without a sequence change. |
| `CSUM_SCRUBBING_20` | `vos_discard()` on an object during yield, no epoch-1 data, and continued scrubber work. | Physical removal of the entire object entry from the OI. |
| `CSUM_SCRUBBING_21–23` | Exercise SINGLE aggregation and iterator restart/revalidation at the maximum epoch and with aggregation optimization disabled. | Every HAE, restart, and pool-format combination. |
| `CSUM_SCRUBBING_24` | Holds an additional cached object reference during aggregation and verifies that HAE advances to the requested aggregation epoch. | Physical DKEY/AKEY deletion or overlap with an active ordinary iterator. |

### D.1. `VOS251` iterator tests

These are controlled VOS tests that run `vos_iterate_obj()` with different configurations. Variants `.0–.2` punch the object, current DKEY, or current AKEY and run aggregation/GC; punch is allowed while iterating. Variant `.3` verifies that direct removal of the current RECX returns `-DER_BUSY`, then removes it after iteration. Other variants exercise object punch from RECX/SINGLE callbacks, a post-callback, or a simulated scheduler-sequence hook. They do not call `vos_obj_del_key()` and do not prove physical DKEY/AKEY deletion safety or a real ULT context switch.

| Test | Forced change | Assertion | Limitation |
| --- | --- | --- | --- |
| `VOS251.0` | One object with RECX; RECX callback punches the whole object and forces aggregation/GC. | Iteration completes; data is reclaimed afterward. | Does not test multiple objects or real ULT concurrency. |
| `VOS251.1` | Three DKEYs; RECX callback punches the current DKEY. | Iteration proceeds over remaining DKEYs. | Does not remove the object entry from OI. |
| `VOS251.2` | Three AKEYs; RECX callback punches the current AKEY. | Iteration proceeds over sibling AKEYs. | Does not remove the DKEY or whole object. |
| `VOS251.3` | Three RECXs; callback attempts to remove the current one with `vos_obj_array_remove()`. | Expects `-DER_BUSY`; retries removal after iteration and checks it. | Does not test immediate RECX removal in the callback. |
| `VOS251.4` | Three objects; RECX callback punches the current object. | Remaining objects are visited; data state is checked after reclamation. | Callback deletion is a forced test trigger. |
| `VOS251.5` | Three SINGLE objects; SINGLE callback punches the current object. | Exercises mutation on the SINGLE path. | Does not test RECX or a post callback. |
| `VOS251.6` | Three RECX objects; post-RECX callback punches the object after descending into its subtree. | Exercises mutation in the post callback and continued iteration. | Does not simulate a real scheduler yield. |
| `VOS251.7` | Two objects; a test hook punches/aggregates/GCs while reading the scheduler sequence and increments it. | Validates after the sequence change; an assertion checks one yield. | Not a real ULT switch; does not assert exact visitation of every entry. |

All the above tests are skipped without fault-injection support. They test resilience to invalidated iterator positions, not cluster-level concurrency.

## Appendix E. Changed files and compatibility

| File | Branch role |
| --- | --- |
| [debug.h](../../src/include/gurt/debug.h) | Adds `D_ASSERTEQ` with single evaluation of arguments and value diagnostics. |
| [evt_priv.h](../../src/vos/evt_priv.h) | Uses the new assertion for `EVT_NODE_MAGIC`. |
| [SConscript](../../src/vos/tests/SConscript) | Defines `VOS_STANDALONE` for shared VOS test objects. |
| [vts_io.c](../../src/vos/tests/vts_io.c) | Adds `VOS251` configurations and scheduler-sequence hook. |
| [pool_scrubbing_tests.c](../../src/vos/tests/pool_scrubbing_tests.c) | Changes tests 15–16 and adds tests 17–24 and yield/eviction scenarios. |
| [vos_internal.h](../../src/vos/vos_internal.h) | Adds the iterator object-registration flag. |
| [vos_obj.h](../../src/vos/vos_obj.h) | Adds cache fields and iterator-registration declarations. |
| [vos_obj_cache.c](../../src/vos/vos_obj_cache.c) | Implements the per-thread registry and iterator counts. |
| [vos_io.c](../../src/vos/vos_io.c) | Returns `-DER_BUSY` when direct RECX removal targets a locally registered object. |
| [vos_iterator.c](../../src/vos/vos_iterator.c) | Registers/releases use, detects eviction, and restarts iteration from OBJ. |
| [vos_pool_scrub.c](../../src/vos/vos_pool_scrub.c) | Resets duplicate-detection state after eviction. |
| [srv_internal.h](../../src/object/srv_internal.h) | Retries transient `-DER_AGAIN` and `-DER_BUSY` conflicts. |
| [vos_cmd.c](../../src/vos/tests/vos_cmd.c) | Truncates stale pool files and retries transient remove conflicts. |

The changes do not add persistent structure fields or change the pool-format version. The iterator registry fields are runtime-only.

## Appendix F. Risks and required decisions

| Area | Architecture question / evidence required |
| --- | --- |
| Ownership and concurrency | Is iterator use and direct RECX removal always confined to the same execution stream? The TLS registry does not coordinate another OS thread. |
| Physical key deletion | Can `vos_obj_del_key()` run while an iterator uses that DKEY/AKEY? The helper calls `dbtree_delete()` without consulting the iterator registry; add a focused test or establish call-site exclusion. |
| OID reuse | How are eviction, physical deletion, and recreation of the same OID distinguished? Add a test. |
| Retry progress | `OBJ_CHECK_EAGAIN()` retries indefinitely. Confirm progress or add a retry bound for production call sites. |
| `-DER_BUSY` | Do all direct RECX-removal callers retry or otherwise handle this result? |
| Callbacks | Is revisiting the current object correct for pre/post callbacks, counters, and all `vos_iterate()` users? |
| Performance | The object-granular check can reject removal of an unrelated key/range in the same object. Measure contention before considering narrower tracking. |
| Verification | CI with sanitizers/memcheck, snapshots, discard, wide epochs, MD-on-SSD, and long-running load. Do not claim these without results. |

## Appendix G. Background: VOS data, iteration, and aggregation

Data hierarchy: pool → container → object/OI → DKEY → AKEY → SINGLE or RECX/EVT. An AKEY record has an incarnation log and a root to a value tree; it does not store only a “current value.” The SINGLE tree is indexed by epoch and minor epoch. EVT stores versioned array extents. Payload may be on SCM or NVMe, while persistent trees contain metadata/addresses and checksums.

A snapshot is a persistent read point at an epoch, not a data copy or an aggregation. A snapshot read selects the latest committed version visible at that epoch for each key/range. A punch records logical deletion at an epoch; it does not immediately free history. Aggregation retains versions needed by the latest state and remaining snapshots, and may remove older invisible versions. Destroying a snapshot removes its protection; later aggregation may reclaim data, and GC frees the memory.

`vos_iterate_obj()` starts at OBJ and nests DKEY/AKEY/SINGLE/RECX iterators. Each level has its own cursor but is tied to its parent; the parent reference keeps the iterator object alive, not every node in the persistent tree. An anchor allows a position to be found again, but does not pin the tree. The scheduler sequence detects yields between checks, but an unchanged sequence does not prove that the tree was not invalidated.

## Appendix H. Implementation details and glossary

| Term | Meaning |
| --- | --- |
| `obj_iter_refs` | Number of iterator registrations for the cache object; not an LRU reference count. |
| `obj_iter_link` | Links an object into the `iterated_objects` list. |
| `iterated_objects` | Per-OS-thread list, searched by container and OID. |
| `it_obj_pinned` | Flag that the iterator registered use and must release it. The name does not mean the persistent tree is pinned. |
| `vos_obj_iter_hold/release()` | Adds/releases an object-use registration. |
| `vos_obj_is_iterated()` | Checks the current thread's list; does not automatically scan other threads. |
| `vos_iter_obj_evicted()` | Checks whether the iterator's cache object has been marked evicted. |
| `VOS_ITER_CB_SKIP` | Skips an entry and its subtree in the current traversal. |
| `VOS_ITER_CB_YIELD` | Signals a yield or need for revalidation/re-probe. |
| `VOS_IT_FOR_AGG` | Aggregation iterator mode. |
| `VOS_IT_FOR_DISCARD` | Discard iterator mode. |
| `VOS_IT_FOR_PURGE` | Purge mode selecting `DAOS_INTENT_PURGE`; does not itself run GC. |
| `VOS_IT_KEY_TREE` | Internal mode for iterating an already-open key tree; code compares the flags for equality. |
| `VOS_IT_RECX_ALL` | Iterates all RECX extents in unsorted mode; value `0` is the scrubber's default configuration. |
| `VOS_IT_RECX_VISIBLE` | Limits iteration to visible RECX extents; the scrubber does not set it, and code notes partial extents need additional handling. |
| `VOS_IT_PUNCHED` | Includes punched entries in the aggregation iterator configuration. |
| `VOS_IT_RECX_COVERED` | Used by aggregation to traverse covered RECX extents. |
| HAE | *Highest Aggregated Epoch*, the highest aggregation epoch recorded for a container. |
| HLC | *Hybrid Logical Clock*, timestamp format used for epochs, among other things. |
| DTX | *Distributed Transaction*; prepared/committed/aborted state affects entry visibility. |
| LRU | *Least Recently Used*, cache policy for objects. |
| ULT | *User-Level Thread*, a task scheduled by the DAOS runtime. |
| PMEM | *Persistent Memory*, persistent storage/media used by VOS. |
| RECX | *Record Extent*, a range of array records. |
| EVT | *Extent Tree*, tree indexing versioned RECX ranges. |
| GC | *Garbage Collection*, later reclamation of allocations no longer referenced by trees. |
| `punch` | Logical deletion visible from a given epoch; not immediate physical erasure. |
| `discard` | Operation deleting entries in an epoch range, distinct from punch and ordinary aggregation. |
| `yield` | Gives up execution so another task may change state before resumption. |
| GE | *Greater than or Equal*, probe for the first entry at or after an anchor. |
| `AGG_OP_SKIP` | Aggregation operation type used to count skips; the counter alone does not distinguish reasons. |
| `ia_probe_level` | Re-probe level stored in anchors; `VOS_ITER_OBJ` means restart from the object. |
| `tsc_agg_epoch`, `tsc_pool_version` | Test-context fields selecting aggregation range and an existing test-pool format version. |
| `tsc_iter_deleted`, `tsc_iter_evicted` | Test flags preventing a yield scenario from repeating; deleted does not always mean the whole object was physically removed. |
| `D_ASSERTEQ()` | Assertion that compares values and reports actual and expected values before assertion handling. |
| API | *Application Programming Interface*. |
| CI | *Continuous Integration*. |
| PR | *Pull Request*. |
| MD-on-SSD | *Metadata on Solid-State Drives*. |

**Scrubber flags:** `sc_scrub_cont()` does not assign `param.ip_flags`, so it remains `0` (`VOS_IT_RECX_ALL`): all RECX extents are iterated in unsorted mode. The scrubber does not set `VOS_IT_RECX_VISIBLE`; scanning only visible extents would require additional handling of partial extents. Aggregation sets `VOS_IT_PUNCHED | VOS_IT_RECX_COVERED`, then adds `VOS_IT_FOR_PURGE | VOS_IT_FOR_AGG`.

Local verification commands (in order; the scrubber test uses a fixed pool at `/mnt/daos/vos_scrubbing.pmem` opened with `O_TRUNC`):

```bash
cd /home/gromadzk/repos/daos
. ~/.venvs/daos/bin/activate
./utils/build/build_daos.sh --build-deps=no BUILD_TYPE=dev CMOCKA_FILTER_SUPPORTED=1
export LD_LIBRARY_PATH=/opt/daos/lib64/daos_srv:/opt/daos/lib64
export PMEMOBJ_CONF=sds.at_create=0
./build/dev/gcc/src/vos/tests/pool_scrubbing_tests
./build/dev/gcc/src/vos/tests/vos_tests -f VOS251
```
