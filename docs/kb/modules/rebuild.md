---
id: rebuild
kind: module
layer: server/resilience
depends_on: [pool, object, dtx, container, placement, vos, engine, mgmt, security]
used_by: [pool, object]
related: [pool, object, dtx, placement, iv]
---
# Rebuild (`src/rebuild` + `src/object/srv_obj_migrate.c`)

Design: [src/rebuild/rebuild_design.md](../../../src/rebuild/rebuild_design.md).
Older overview: [src/rebuild/README.md](../../../src/rebuild/README.md).
Server API: `src/include/daos_srv/rebuild.h`.

This card maps the code. The design doc describes intended behavior and rationale; the
"Design:" links below point to the matching sections. If the two disagree, believe the code.

## Purpose

Restores redundancy and moves data whenever the pool map changes: a target is excluded (failure),
drained, reintegrated, or added (extend), and on layout upgrade. Rebuild is driven by the pool
service leader and executed by every engine of the pool in two phases: **scan** (each target
walks its local objects and works out which shards must exist elsewhere under the new map) and
**pull/migrate** (destination targets fetch the data from surviving replicas, or reconstruct it
from EC, and write it into their VOS).

Design: [§1](../../../src/rebuild/rebuild_design.md#1-purpose-and-scope), [§4](../../../src/rebuild/rebuild_design.md#4-high-level-architecture).

## Operations (`src/include/daos_srv/rebuild.h::daos_rebuild_opc_t`)

| Op | Used for |
|---|---|
| `RB_OP_REBUILD` | All pool-map driven data movement: exclude, drain, reintegrate, extend. The target states in the map (DOWN, DRAIN, UP, NEW) decide what each scan looks for |
| `RB_OP_RECLAIM` | Scheduled after every successful `RB_OP_REBUILD`/`RB_OP_UPGRADE`: delete data that no longer belongs on a target under the new layout |
| `RB_OP_FAIL_RECLAIM` | After a failed rebuild: discard partially rebuilt data above the reclaim epoch |
| `RB_OP_UPGRADE` | Object layout upgrade after a pool upgrade |

Design: [§3](../../../src/rebuild/rebuild_design.md#3-rebuild-operations), [§3.1](../../../src/rebuild/rebuild_design.md#31-operational-variants-under-rb_op_rebuild).

## File map

| File | Role |
|---|---|
| `src/rebuild/srv.c` | Module (`rebuild_module`), task queue (`ds_rebuild_schedule`, `rebuild_ults`), leader (`rebuild_task_ult`, `rebuild_leader_start`, `rebuild_scan_broadcast`, `rebuild_leader_status_check`), target status ULT, admin start/stop, query |
| `src/rebuild/scan.c` | `REBUILD_OBJECTS_SCAN` handler (`rebuild_tgt_scan_handler`), per-target scanner, sending object lists to destinations |
| `src/rebuild/rebuild_iv.c` | Rebuild IV: targets report progress to the leader |
| `src/rebuild/rpc.c`, `src/rebuild/rpc.h` | RPC formats (`REBUILD_PROTO_SRV_RPC_LIST`) |
| `src/rebuild/rebuild_internal.h` | Trackers, task, global state |
| `src/rebuild/ras.c` | RAS events for rebuild |
| `src/object/srv_obj_migrate.c` | Migration engine: receive object lists, fetch + write data |

## Flow

End-to-end, including failure detection and the pool map update that triggers rebuild:
[flows/rebuild.md](../flows/rebuild.md).

```mermaid
sequenceDiagram
  participant PS as Pool service leader (xs 0)
  participant T as Every pool engine (xs 0 + target xstreams)
  participant D as Destination target
  PS->>PS: pool_svc_update_map -> ds_rebuild_schedule (task queue)
  PS->>PS: rebuild_ults -> rebuild_task_ult -> rebuild_leader_start
  PS->>T: REBUILD_OBJECTS_SCAN (collective)
  T->>T: rebuild_tgt_scan_handler -> rebuild_scan_leader -> rebuild_scanner per target
  T->>D: DAOS_OBJ_RPC_MIGRATE (object lists)
  D->>D: ds_obj_migrate_handler -> ds_migrate_object -> migrate_one_ult -> dsc_obj_fetch + vos_obj_update
  T-->>PS: rebuild IV updates (scan_done / pull_done, counters)
  PS->>PS: done -> ds_pool_rebuild_finish (map: UP->UPIN, DOWN->DOWNOUT)
```

1. Trigger: `src/pool/srv_pool.c::pool_svc_update_map` (exclude/drain/reint/extend) calls
   `src/rebuild/srv.c::ds_rebuild_schedule` with `RB_OP_REBUILD` and a short delay to merge
   multi-rank events; `DAOS_SELF_HEAL_DELAY_REBUILD` defers it, and reintegration mode
   `DAOS_REINT_MODE_NO_DATA_SYNC` skips data movement. Design: [§3.2](../../../src/rebuild/rebuild_design.md#32-the-self_heal-property-gate), [§3.3](../../../src/rebuild/rebuild_design.md#33-reintegration-modes).
2. Queue: tasks for the same pool/op are merged; `src/rebuild/srv.c::rebuild_ults` (one ULT, on the
   pool-service xstream) starts `src/rebuild/srv.c::rebuild_task_ult` per task. Design: [§7.1](../../../src/rebuild/rebuild_design.md#71-phase-0-scheduling-and-queueing).
3. Leader: `src/rebuild/srv.c::rebuild_leader_start` creates the global tracker and
   `src/rebuild/srv.c::rebuild_scan_broadcast` sends collective `REBUILD_OBJECTS_SCAN`.
   Design: [§7.2](../../../src/rebuild/rebuild_design.md#72-phase-1-leader-start-rebuild_leader_start).
4. Every engine: `src/rebuild/scan.c::rebuild_tgt_scan_handler` -> `src/rebuild/srv.c::rebuild_tgt_prepare`
   (target tracker, IV) and starts `src/rebuild/scan.c::rebuild_scan_leader` and
   `src/rebuild/srv.c::rebuild_tgt_status_check_ult`.
5. `src/rebuild/scan.c::rebuild_scan_leader` pauses EC aggregation on every local target
   (`src/rebuild/scan.c::rebuild_ec_agg_pause`), waits until DTX resync is done and EC
   aggregation is paused on all engines (global barrier through the rebuild IV), calls
   `dtx_cleanup_orphan()`, then `ds_pool_thread_collective()` runs
   `src/rebuild/scan.c::rebuild_scanner` on each target xstream: `vos_iterate()` over containers
   (`rebuild_container_scan_cb`) and objects (`src/rebuild/scan.c::rebuild_obj_scan_cb`),
   `src/rebuild/scan.c::find_rebuild_shards` (placement: `pl_obj_find_rebuild()`) and
   `rebuild_object_insert()`. Design: [§7.3](../../../src/rebuild/rebuild_design.md#73-phase-2-object-scan-per-target), [§8](../../../src/rebuild/rebuild_design.md#8-dtx-resync-coordination).
6. `src/rebuild/scan.c::rebuild_objects_send_ult` -> `src/object/srv_obj_migrate.c::ds_object_migrate_send`
   sends `DAOS_OBJ_RPC_MIGRATE` to the destination.
7. Destination: `src/object/srv_obj_migrate.c::ds_obj_migrate_handler` ->
   `src/object/srv_obj_migrate.c::ds_migrate_object` (per-target ULTs, `migrate_obj_iter_cb`) ->
   `src/object/srv_obj_migrate.c::migrate_one_ult` -> `src/object/srv_obj_migrate.c::migrate_dkey`,
   which reads from surviving shards with `dsc_obj_fetch()` (or rebuilds EC data/parity:
   `migrate_fetch_update_parity()`) and writes locally (`vos_obj_update()`,
   `src/object/srv_obj_migrate.c::migrate_one_insert_recx`). Design: [§12](../../../src/rebuild/rebuild_design.md#12-erasure-coding-ec-rebuild), [§17](../../../src/rebuild/rebuild_design.md#17-data-migration-pipeline-srv_obj_migratec).
8. Progress: target status ULT pushes counters and `scan_done`/`pull_done` through
   `src/rebuild/rebuild_iv.c::rebuild_iv_update`; on the leader the IV callback calls
   `src/rebuild/srv.c::rebuild_global_status_update`. Design: [§7.4](../../../src/rebuild/rebuild_design.md#74-phase-3-status-reporting-per-target-polling-loop), [§7.5](../../../src/rebuild/rebuild_design.md#75-phase-4-global-status-aggregation-leader-polling-loop).
9. Completion: `rebuild_task_ult` calls `src/pool/srv_pool.c::ds_pool_rebuild_finish` (through
   `rebuild_finish_wait()`) to update target states; `src/rebuild/srv.c::rebuild_task_complete_schedule`
   then queues `RB_OP_RECLAIM` on success, or on failure uses `src/rebuild/srv.c::retry_rebuild_task`
   to decide on a retry (possibly after `RB_OP_FAIL_RECLAIM`); for a non-retryable failure of drain,
   reintegrate or extend, `src/pool/srv_pool.c::ds_pool_rebuild_revert` reverts the map change.
   Design: [§6](../../../src/rebuild/rebuild_design.md#6-rebuild-operation-state-machine), [§7.6](../../../src/rebuild/rebuild_design.md#76-phase-5-teardown), [§7.7](../../../src/rebuild/rebuild_design.md#77-phase-6-successor-scheduling-leader-rebuild_task_complete_schedule), [§9](../../../src/rebuild/rebuild_design.md#9-failure-handling).

## Key structures (`src/rebuild/rebuild_internal.h`)

- `src/rebuild/rebuild_internal.h::rebuild_task`: queued task (pool, map version, op, targets,
  reclaim epoch, schedule time).
- `src/rebuild/rebuild_internal.h::rebuild_global_pool_tracker`: leader-side per-pool state
  (per-rank status, DTX resync version, stable epoch, abort flags).
- `src/rebuild/rebuild_internal.h::rebuild_tgt_pool_tracker`: per-engine per-pool state (object
  trees to send, counters, leader term).
- `src/object/srv_internal.h::migrate_pool_tls`: per-target migration state.
- `src/object/srv_obj_migrate.c::migrate_one`: one dkey/object migration unit.

Design: [§5](../../../src/rebuild/rebuild_design.md#5-data-structures).

## Threading

- Pool-service xstream (xs 0) of the leader: `rebuild_ults`, `rebuild_task_ult`, status checks.
- Every engine: the scan RPC handler starts `rebuild_scan_leader` and
  `rebuild_tgt_status_check_ult` on its own xstream; tracker teardown is forced onto `DSS_XS_SYS`.
- Target main xstreams: `rebuild_scanner`, object send ULTs, migration ULTs.
- `REBUILD_OBJECTS_SCAN` and `DAOS_OBJ_RPC_MIGRATE` are classified as `SCHED_REQ_MIGRATE`
  (`src/rebuild/srv.c::rebuild_get_req_attr`, `src/object/srv_mod.c`), so the scheduler can
  throttle rebuild against client I/O.

Design: [§10](../../../src/rebuild/rebuild_design.md#10-concurrency-model).

## Invariants and gotchas

- One running rebuild per pool; newer map changes queue up (and may be merged) ([§7.1](../../../src/rebuild/rebuild_design.md#71-phase-0-scheduling-and-queueing)).
- Rebuild only starts scanning after DTX resync and the EC aggregation pause ([§7.3](../../../src/rebuild/rebuild_design.md#73-phase-2-object-scan-per-target), [§8](../../../src/rebuild/rebuild_design.md#8-dtx-resync-coordination)).
- Data is fetched at stable epochs. `RB_OP_FAIL_RECLAIM` and the reclaim after a layout upgrade
  discard up to the reclaim epoch recorded in the task; the reclaim after a successful rebuild
  discards up to each target's local HLC and sets a VOS modification fence
  (`src/rebuild/scan.c::reclaim_eph_init`) ([§2.1](../../../src/rebuild/rebuild_design.md#21-epoch-boundaries-and-data-integrity-model), [§13](../../../src/rebuild/rebuild_design.md#13-aggregation-fence-contract)).
- Completion, cancellation, retry and reclaim correctness rules (INV-1 to INV-8): [§11](../../../src/rebuild/rebuild_design.md#11-the-completion-protocol-correctness-invariants).
- Rebuild is driven by pool map state; to understand "why didn't X move", check target states
  in the pool map and `src/placement/pl_map.c::pl_obj_find_rebuild` (the single placement entry
  point for all rebuild ops; the jump/ring map implementations interpret target states).
- Admin control: `dmg pool rebuild stop|start` -> dRPC `DRPC_METHOD_MGMT_POOL_REBUILD_STOP|START`
  -> `ds_pool_rebuild_stop_handler()` / `ds_pool_rebuild_start_handler()` ->
  `src/rebuild/srv.c::ds_rebuild_admin_stop` / `src/rebuild/srv.c::ds_rebuild_admin_start`
  ([§9.4](../../../src/rebuild/rebuild_design.md#94-administrative-stopstart)).
- Self-heal policy: pool property `DAOS_PROP_PO_SELF_HEAL` (`DAOS_SELF_HEAL_AUTO_EXCLUDE`,
  `DAOS_SELF_HEAL_AUTO_REBUILD`, `DAOS_SELF_HEAL_DELAY_REBUILD` in `src/include/daos_prop.h`)
  ([§3.2](../../../src/rebuild/rebuild_design.md#32-the-self_heal-property-gate)).

## Tests

- `src/tests/suite/daos_rebuild.c`, `src/tests/suite/daos_rebuild_simple.c`,
  `src/tests/suite/daos_rebuild_ec.c`, `src/tests/suite/daos_drain_simple.c`,
  `src/tests/suite/daos_extend_simple.c`, `src/tests/suite/daos_inc_reint.c`.
- Functional: `src/tests/ftest/rebuild`.
- Coverage the design calls for, including planned tests: [§20](../../../src/rebuild/rebuild_design.md#20-test-requirements).

## Where to look for...

| Question | Look at |
|---|---|
| Rebuild didn't start | `src/pool/srv_pool.c::pool_svc_update_map` (self-heal, reint mode, delay), `src/rebuild/srv.c::ds_rebuild_schedule` |
| Rebuild hangs | `src/rebuild/srv.c::rebuild_leader_status_check`, `src/rebuild/srv.c::rebuild_tgt_status_check_ult` |
| Which shards are rebuilt | `src/rebuild/scan.c::find_rebuild_shards`, `src/placement/pl_map.c::pl_obj_find_rebuild` |
| Data copy / EC reconstruction | `src/object/srv_obj_migrate.c::migrate_dkey` |
| Rebuild status for `dmg pool query` | `src/rebuild/srv.c::ds_rebuild_query`; design [§9.5](../../../src/rebuild/rebuild_design.md#95-pool-query-rebuild-status-at-each-lifecycle-phase) |
| Rebuild failed, retried or reverted the map | `src/rebuild/srv.c::retry_rebuild_task`, `src/pool/srv_pool.c::ds_pool_rebuild_revert`; design [§6](../../../src/rebuild/rebuild_design.md#6-rebuild-operation-state-machine), [§9](../../../src/rebuild/rebuild_design.md#9-failure-handling) |
| Is this a known issue? | Design [§18](../../../src/rebuild/rebuild_design.md#18-known-issues) |
