# VOS Iterator and Removal Safety for DAOS-19769

- Branch: `grom72/DAOS-19769`
- Base: `origin/master`
- Status: current local implementation and test scope; not a declaration of production readiness
- Scope: VOS recursive iterators, yield-time object eviction, direct RECX removal, checksum scrubber state, and randomized VOS command testing

## 1. Summary

- **Problem:** A VOS recursive iterator may yield or be invalidated by another operation while an object, key tree, or EVT cursor is still in use. A resumed iterator may observe a changed anchor, an evicted cache object, or reclaimed memory.
- **Implementation:** Revalidate nested cursors after scheduler interleaving, detect eviction independently of scheduler sequence changes, reset scrubber object state after eviction, and track ordinary nested iterators in a thread-local object registry. Direct RECX removal returns `DER_BUSY` when the object is registered on the current thread.
- **Retry behavior:** Remove/retry stress callers handle `DER_AGAIN` and `DER_BUSY` transiently. The implementation does not require aggregation to defer its own object-wide work.
- **Impact:** Iterators can restart from a higher level or continue from a validated cursor. Direct array removal is rejected before its update begins when an ordinary nested iterator on the current thread holds the object.
- **Compatibility:** No persistent pool-format or container-format changes are introduced. Runtime object and iterator fields only are added.

## 2. Problem

`vos_iterate_obj()` visits a hierarchy of cursors:

```text
OBJ -> DKEY -> AKEY -> RECX/SINGLE
```

A callback or nested preparation can yield while another ULT punches, aggregates, discards, evicts, or removes an object. The cursor structure may remain valid while the underlying object or subtree has changed.

The original risk is not solved only by scheduler-sequence validation:

- An unchanged scheduler sequence does not prove that an object cache entry was evicted.
- An anchor describes a search position but does not pin a persistent tree root.
- EVT unsorted probes require the exact extent; a removed RECX anchor cannot automatically advance to the next sibling.
- A callback can invalidate or evict an object without yielding through the scheduler sequence check.
- GC and aggregation can reclaim memory after logical punch or physical removal actions.

## 3. Goals and Non-Goals

### 3.1 Goals

1. Validate the current leaf cursor after scheduler interleaving.
2. Detect eviction independently of scheduler sequence changes.
3. Restart recursive iteration from OBJ or the affected probe level when the existing cursor is invalid.
4. Reset checksum-scrubber duplicate and object state after eviction.
5. Return `DER_BUSY` for direct `vos_obj_array_remove()` calls while an ordinary nested iterator on the current thread holds the object.
6. Retry transient `DER_AGAIN` and `DER_BUSY` removal conflicts in the randomized VOS command test and server object/EC paths.
7. Improve assertion diagnostics for EVT node magic corruption.

### 3.2 Non-Goals

- This branch is not a global distributed lock or a per-DKEY/akey ownership lock.
- This branch does not add object-wide aggregation deferral to preserve HAE.
- This branch does not guarantee a real ULT migration or cross-execution-stream scheduling result.
- This branch does not change pool format version or persistent layout.
- This branch does not claim that every PMEM/EVT node is pinned by an anchor.
- This branch does not replace production scrubber/snapshot/DTX correctness logic.

## 4. Implementation

### 4.1 Iterator Eviction Detection

`vos_iter_obj_evicted()` inspects nested DKEY, AKEY, SINGLE, and RECX iterators and returns true when their cache object was marked evicted.

It is checked:

- Before scheduler-sequence parent-chain validation.
- Immediately after callbacks.
- After child recursion returns.
- Before continuing a recursive OBJ walk.

For key-tree iterators or iterators without a cache object, eviction detection is disabled.

### 4.2 Leaf-Cursor Validation

`vos_iter_validate_current()` saves the current anchor, re-probes it, and fetches SINGLE/RECX entries when needed.

If the probe fails or moves the saved anchor, the iterator sets `ia_probe_level` to the affected level. The recursive stage machine can restart or re-probe instead of continuing with an invalid cursor.

The validation path includes eviction even if `vos_iter_sched_check()` does not report a scheduler-sequence change.

### 4.3 OBJ-Level Restart

When a nested object is evicted, the iterator sets `ia_probe_level = VOS_ITER_OBJ`. Child anchors are reset and the OBJ level re-probes the object position.

If the object still exists, the walk can find the current object again. If it was removed, GE/parent behavior determines whether iteration proceeds to the next surviving entry.

### 4.4 Object Iterator Registration

Ordinary nested iterators at DKEY through RECX are registered against their cached object with `obj_iter_refs` and `obj_iter_link`. The generic iterator stores `it_obj_pinned` so the final iterator release drops the registration.

`vos_obj_iter_hold()`:

- Adds the object to `iterated_objects` on the first nested hold.
- Increments the object count for additional nested iterators.

`vos_obj_iter_release()`:

- Decrements the count.
- Removes the object from the thread-local registry at zero.

`iterated_objects` is scoped to the OS thread. It is not a global lock and is not a durable PMEM pin. It sees ULTs on the same execution stream, but does not detect an iterator running on another OS thread.

### 4.5 Direct RECX Removal

`vos_obj_array_remove()` checks `vos_obj_is_iterated(vos_hdl2cont(coh), oid)` before starting the update.

If active ordinary iterator use is found, the function returns `DER_BUSY`.

No direct removal update is started in that case.

### 4.6 Removal Semantics and DKEY/AKEY Deletion

`VOS_OF_REMOVE` reaches `evt_remove_all()` from `akey_update_recx()`. EVT finds visible overlapping extents in the epoch range and inserts removal records into the EVT tree. This changes EVT metadata and can invalidate a cursor, but does not immediately free the old payload; later aggregation and GC reclaim storage.

DKEY/AKEY punch is different: it updates incarnation-log state and is not a direct `dbtree_delete()`. Aggregation can later mutate or remove tree entries. `vos_obj_del_key()` is the physical-delete path: it calls `key_tree_delete()`/`dbtree_delete()` and is intended for system DB use or space reclaim after data movement. It does not currently consult `vos_obj_is_iterated()`. VOS251 tests cover DKEY/AKEY punch during iteration, not physical deletion of the current DKEY/AKEY; audit that path and add a focused test before claiming equivalent protection.

## 5. Conflict Retry Handling

The shared `OBJ_CHECK_EAGAIN()` macro retries:

- `DER_AGAIN`.
- `DER_BUSY`.

It yields and jumps to the caller's remove/update retry label. A warning is emitted at coarse time intervals to avoid flooding logs.

This applies to server-side EC/migration and VOS command-line remove operations that use the macro.

### 5.1 VOS999 Randomized Stress Test

`write_key()` now retries remove operations at the local `again:` label for `DER_AGAIN` and `DER_BUSY`.

The pool setup test also opens its backing file with `O_CREAT | O_TRUNC | O_RDWR`, preventing stale `/mnt/daos/pool.vos` state from making repeated VOS999 runs return `DER_EXIST`.

The VOS999 completion checker accepts no other remove status as success. Real errors still fail the test.

## 6. Scrubber State Reset

In `vos_pool_scrub.c`, `sc_verify_obj_value()` detects eviction and calls `sc_reset_object_checks()`.

Object-owned state reset clears:

- Current OID.
- Current DKEY.
- Current IOD.
- Scrub value/reset state.

Container reset continues to clear container UUID state independently.

This prevents a scrubber from comparing or deduplicating an evicted object's old key state against a reloaded object.

## 7. Diagnostics

`D_ASSERTEQ()` evaluates operands once and reports actual and expected values in a failed equality assertion.

EVT node magic validation now uses `D_ASSERTEQ(node->tn_magic, EVT_NODE_MAGIC)` in `evt_priv.h`, producing enough detail to identify a corrupted or reused EVT node.

The direct removal busy path currently has no dedicated log message. Callers can log or trace the returned `DER_BUSY` when diagnosing retries.

## 8. Standalone Test Build

The VOS test objects use `VOS_STANDALONE=1` in `src/vos/tests/SConscript`. `vts_io.c` requires this definition and rejects a standalone build assembled without it.

The CMocka command-line filter buffer is static instead of stack-local, preserving test filtering across nested command and CMocka invocations.

## 9. Tests

### 9.1 VOS251

`VOS251.0` through `VOS251.7` cover:

- Object callback punch/aggregation.
- DKEY, AKEY, and RECX sibling continuity.
- SINGLE callback mutation.
- Direct RECX removal under active iteration.
- Post-RECX callback mutation.
- Simulated scheduler-sequence yield.

These tests are controlled VOS callbacks/hooks. DKEY/AKEY cases use logical punch plus aggregation/GC; they do not call `vos_obj_del_key()` to physically unlink the current B-tree key. They do not prove cross-execution-stream safety.

### 9.2 Pool Scrubber

CSUM scrubber cases 15 through 24 cover punch/aggregation at yield, live eviction, discard, HAE behavior, max epochs, optimization-disabled pools, and a cached object reference.

### 9.3 VOS999

The randomized command test now:

- Cleans stale pool backing files with `O_TRUNC`.
- Retries remove operations on `DER_AGAIN` and `DER_BUSY`.
- Yields between retries.
- Continues randomized write/punch/remove/aggregate/iterate operations.

### 9.4 VOS202.1

The object reservation test covers:

- Direct discard versus aggregation iterator exclusion.
- Ordinary iterator versus discard/aggregation exclusion.
- Releasing an iterator before reuse.
- Independent objects remaining independent.

## 10. Compatibility and On-Disk Impact

No pool-format or persistent data structure format was changed.

Runtime-only fields and lists:

- `struct vos_object::obj_iter_link`.
- `struct vos_object::obj_iter_refs`.
- `struct vos_iterator::it_obj_pinned`.
- `iterated_objects` thread-local list.

The direct array-removal API returns `DER_BUSY` instead of modifying the EVT tree while an ordinary nested iterator on the current thread holds the object. Callers must handle that status; `OBJ_CHECK_EAGAIN()` retries it in server-side removal paths. This guard does not cover physical DKEY/AKEY deletion through `vos_obj_del_key()`.

## 11. Logging and Debugging

Terminal command:

```bash
LD_LIBRARY_PATH=/opt/daos/lib64/daos_srv:/opt/daos/lib64 \
PMEMOBJ_CONF=sds.at_create=0 \
D_LOG_MASK=DEBUG \
DD_SUBSYS=vos,tree,object,common \
DD_MASK=all \
D_LOG_FILE=stderr \
./build/dev/gcc/src/vos/tests/vos_tests \
-r '-c pool -x key@10-400 -i -d -o pool -a -i -d -D'
```

`D_LOG_MASK=DEBUG` enables debug messages. `DD_SUBSYS` selects VOS facilities, `DD_MASK=all` enables debug masks, and `D_LOG_FILE=stderr` directs terminal-visible output instead of a DAOS log file.

The VS Code launch configuration uses the same environment and the `-r` nested command string as one argument.

## 12. Risks and Mitigations

| Risk | Mitigation |
| --- | --- |
| Thread-local registry misses another execution stream | Validate the single-execution-stream assumption or provide shared synchronization; add an engine-level test |
| Infinite remove retry | The macro retries transient statuses indefinitely; add a bounded retry or ownership-progress check if production paths can remain blocked |
| Eviction state is lost between cache entries | Re-probe/eviction checks operate on the iterator's cache object and clear child anchors |
| Unsigned or stale RECX anchor | Leaf validation and probe-level restart prevent blind continuation |
| Pool file is stale across VOS999 runs | `O_TRUNC` creates a clean backing file before pool creation |
| Debugging changes scheduler timing | GDB and debug logging can alter ULT scheduling; compare repeated runs and VOS251/scrubber suites |
| Memcheck reports Argobots reachability | Add only a narrow suppression for reachable ULT stack descriptors, not all lost memory |

## 13. Verification Status

Historical local verification from an earlier iteration (not rerun after the commit reorganization):

- VOS999 randomized command passes under a build with retry handling.
- Pool scrubber suite passes 29/29 in prior local iteration.
- VOS251 passes under prior controlled builds.
- `git diff --check` passed for the source edits at that time.
- Real ULT migration and engine-level concurrency remain engine-test requirements.

No claim is made that the current branch is validated on Jenkins or a cluster without matching CI artifacts.

## 14. Implementation Files

| File | Implemented role |
| --- | --- |
| `src/vos/vos_iterator.c` | Eviction detection, leaf validation, parent/OBJ re-probe |
| `src/vos/vos_obj.h` | Iterator hold fields and runtime declarations |
| `src/vos/vos_obj_cache.c` | Thread-local active iterator registry |
| `src/vos/vos_io.c` | Direct array removal conflict check |
| `src/vos/vos_tree.c` | Existing key-tree creation and physical DKEY/AKEY deletion helper |
| `src/object/srv_internal.h` | `DER_AGAIN`/`DER_BUSY` transient retry macro |
| `src/vos/vos_pool_scrub.c` | Scrubber object state reset after eviction |
| `src/include/gurt/debug.h` | `D_ASSERTEQ()` diagnostic macro |
| `src/vos/evt_priv.h` | EVT node magic diagnostic using `D_ASSERTEQ()` |
| `src/vos/tests/vos_cmd.c` | Pool cleanup and remove retry |
| `src/vos/tests/vts_io.c` | VOS251 controlled iteration/removal tests |
| `src/vos/tests/pool_scrubbing_tests.c` | Yield, eviction, discard, and HAE scrubber tests |

## 15. Future Work

- Replace any indefinite retry loop with bounded progress or ownership release logic.
- Establish whether affected iterator/removal operations are confined to one execution stream; otherwise provide shared cross-stream protection and tests.
- Audit `vos_obj_del_key()` and other physical B-tree mutation paths for active-iterator safety, then add a test for deleting the current DKEY/AKEY.
- Evaluate whether object-granular RECX protection causes material `DER_BUSY` contention before designing narrower key/range tracking.
- Add CI/Jenkins results to verification status.
