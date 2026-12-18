---
id: rdb
kind: module
layer: server/metadata
depends_on: [vos, engine, cart]
used_by: [rsvc, pool, container, mgmt]
related: [rsvc, pool, container]
---
# rdb (`src/rdb`)

Overview: [src/rdb/README.md](../../../src/rdb/README.md). API and data-model rules (read the
header comment first): `src/include/daos_srv/rdb.h`. Opcodes:
[generated/rpcs.md](../generated/rpcs.md#rdb). Service framework on top: [rsvc](rsvc.md).

## Purpose

Replicated database for service metadata. An rdb database is a hierarchy of key-value stores
(KVSs) addressed by paths (`rdb_path_t`), changed only through transactions. Each transaction's
updates are encoded into one Raft log entry, replicated to a majority, then applied to a VOS pool
on every replica. Used by the pool service (which also holds the container service's KVSs) and,
through [rsvc](rsvc.md), by any replicated service. Raft itself is the `src/rdb/raft` submodule
(`daos-stack/raft`); rdb supplies its storage, RPC and timer callbacks.

## File map

| File | Role |
|---|---|
| `src/rdb/rdb.c` | Database lifecycle: `rdb_create`, `rdb_open`, `rdb_start`, `rdb_stop`, `rdb_destroy`, replica membership (`rdb_modify_replicas`), `rdb_dictate`, checkpoint ULT (MD-on-SSD) |
| `src/rdb/rdb_raft.c` | Raft integration: callbacks, log containers, snapshots, compaction, leadership (`rdb_raft_step_up`, `rdb_raft_verify_leadership`), `rdb_raft_append_apply`, Raft RPC handlers |
| `src/rdb/rdb_tx.c` | Transactions: begin/commit, op encoding into a log entry, apply on each replica (`rdb_tx_apply`), queries |
| `src/rdb/rdb_kvs.c` | KVS cache (LRU) and path lookup |
| `src/rdb/rdb_path.c` | `rdb_path_t` helpers |
| `src/rdb/rdb_layout.c`, `src/rdb/rdb_layout.h` | On-media layout and `RDB_LAYOUT_VERSION` |
| `src/rdb/rdb_rpc.c`, `src/rdb/rdb_internal.h` | Raft RPC formats (`RDB_PROTO_SRV_RPC_LIST`), sending and receiving, internal structs |
| `src/rdb/rdb_util.c` | VOS helpers, free-space query (`rdb_scm_left`) |
| `src/rdb/rdb_module.c` | Module registration (`rdb_module`) |

## Entry points

- Lifecycle (normally called by [rsvc](rsvc.md), not services directly): `rdb_create()` /
  `rdb_open()` return a `struct rdb_storage`; `rdb_start()` turns it into a running
  `struct rdb` with Raft; `rdb_stop()` / `rdb_close()` / `rdb_destroy()` reverse it.
- Transactions: `src/rdb/rdb_tx.c::rdb_tx_begin` -> queries (`rdb_tx_lookup()`,
  `rdb_tx_fetch()`, `rdb_tx_iterate()`) and updates (`rdb_tx_update()`, `rdb_tx_delete()`,
  `rdb_tx_create_kvs()`, ...) -> `src/rdb/rdb_tx.c::rdb_tx_commit` -> `rdb_tx_end()`.
- Leadership and membership: `rdb_is_leader()`, `rdb_get_leader()`, `rdb_resign()`,
  `rdb_campaign()`, `rdb_get_ranks()`, `rdb_modify_replicas()`.
- Callbacks to the service (`src/include/daos_srv/rdb.h::rdb_cbs`): `dc_step_up`, `dc_step_down`,
  `dc_stop`.

## Commit path

1. `rdb_tx_begin()` waits until this term's first entry (`d_debut`) is applied, then
   `src/rdb/rdb_raft.c::rdb_raft_verify_leadership` confirms leadership with a majority (leader
   leases if `RDB_USE_LEASES`, otherwise an empty log entry).
2. Updates are queued in the TX entry buffer (`rdb_tx_append()`); queries do not see them.
3. `rdb_tx_commit()` rechecks leader and term, refuses non-critical TXs with `-DER_NOSPACE`
   when free space is low (after trying compaction), then
   `src/rdb/rdb_raft.c::rdb_raft_append_apply` appends the entry and waits until it is committed
   and applied.
4. Every replica applies committed entries in log order with `src/rdb/rdb_tx.c::rdb_tx_apply`
   into VOS. If one op fails, the whole TX is rolled back on that replica.

## Key structures

- `src/rdb/rdb_internal.h::rdb`: per-database state (Raft instance, log container `d_lc`,
  staging log container `d_slc`, applied index, ULT handles).
- `src/include/daos_srv/rdb.h::rdb_tx`: caller-allocated TX; holds the term and entry buffer.
- `src/include/daos_srv/rdb.h::rdb_kvs_attr` / `rdb_kvs_class`: KVS key ordering (generic,
  integer, lexical).
- `src/include/daos_srv/rdb.h::rdb_replica_id_t`: replica identity (rank + generation).

## Threading

- A database is accessed from one xstream only, the system xstream (xs 0); rdb relies on
  Argobots' non-preemptive scheduling instead of internal locking.
- Per-database ULTs, created with `DSS_XS_SELF` in `src/rdb/rdb_raft.c::rdb_raft_start`:
  `rdb_recvd` (RPC replies), `rdb_timerd` (Raft ticks and elections), `rdb_callbackd` (step
  up/down events), `rdb_compactd` (log compaction); plus `rdb_chkptd` for MD-on-SSD.
- `rdb_tx_begin()` and `rdb_tx_commit()` may Argobots-block.

## Invariants and gotchas

- Begin every TX in the term your caches are valid for; on a term change commits return
  `-DER_NOTLEADER` and the caller must give up the request.
- Queries in a TX do not see that TX's uncommitted updates.
- Follow the caller locking order documented in `src/include/daos_srv/rdb.h` (write lock before
  `rdb_tx_commit()`, release after).
- Never call `rdb_stop()` from an rdb callback or inside a TX; `dc_stop` asks the service to stop
  the replica from another context.
- Deletions (`rdb_tx_delete()`, `rdb_tx_destroy_kvs()`, `rdb_tx_destroy_root()`) and
  `rdb_tx_update_critical()` are "critical" and bypass the free-space check, so a full database
  can still free space.
- Changing the on-media layout (`src/rdb/rdb_layout.h`) needs a `RDB_LAYOUT_VERSION` bump and
  upgrade handling.
- Do not change `src/rdb/raft` here; it is a submodule maintained in `daos-stack/raft`.
- `rdb_dictate()` (via `DS_RSVC_DICTATE`, used by the checker when a pool service has lost its
  quorum) forcibly resets membership to this replica and can lose committed entries.
- Tunables are engine environment variables: `RDB_ELECTION_TIMEOUT`, `RDB_REQUEST_TIMEOUT`,
  `RDB_LEASE_MAINTENANCE_GRACE`, `RDB_USE_LEASES`, `RDB_COMPACT_THRESHOLD`,
  `RDB_AE_MAX_ENTRIES`, `RDB_AE_MAX_SIZE`.

## Tests

- `src/rdb/tests` (`rdbt` tool and `rdb_test.c` test service), `src/rdb/raft_tests/raft_tests.py`
  (both run from `utils/utest.yaml`).
- Service-level: `src/tests/ftest/pool/svc.py`, `src/tests/suite/daos_pool.c`.

## Where to look for...

| Question | Look at |
|---|---|
| Why a request got `-DER_NOTLEADER` | `src/rdb/rdb_tx.c::rdb_tx_leader_check`, `src/rdb/rdb_raft.c::rdb_raft_verify_leadership` |
| Why metadata updates fail with `-DER_NOSPACE` | `src/rdb/rdb_tx.c::rdb_tx_commit`, `src/rdb/rdb_util.c::rdb_scm_left`, `src/rdb/rdb_raft.c::rdb_raft_compact` |
| Elections and leader changes | `src/rdb/rdb_raft.c::rdb_timerd`, `src/rdb/rdb_raft.c::rdb_raft_step_up`, `src/rdb/rdb_raft.c::rdb_raft_step_down` |
| Adding or removing replicas | `src/rdb/rdb.c::rdb_modify_replicas`, [rsvc](rsvc.md) |
| Slow follower catch-up | `src/rdb/rdb_raft.c::rdb_raft_cb_send_installsnapshot`, `src/rdb/rdb_raft.c::rdb_installsnapshot_handler` |
| Pool service key layout | `src/pool/srv_layout.h` |
