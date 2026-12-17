---
id: rsvc
kind: module
layer: client+server/metadata
depends_on: [rdb, engine, cart]
used_by: [pool, container, mgmt, chk]
related: [rdb, pool, container, mgmt]
---
# rsvc (`src/rsvc` + `src/common/rsvc.c`)

Overview: [src/rsvc/README.md](../../../src/rsvc/README.md). Server API:
`src/include/daos_srv/rsvc.h`; client API: `src/include/daos/rsvc.h`. Opcodes:
[generated/rpcs.md](../generated/rpcs.md#rsvc). Storage and Raft underneath: [rdb](rdb.md).

## Purpose

Generic framework for replicated services built on [rdb](rdb.md). A service class registers
callbacks; rsvc starts and stops replicas, turns rdb leadership events into service step-up and
step-down, tracks service state, and runs an optional map-distribution ULT. Two parts:

- **`ds_rsvc`** (server, `src/rsvc`): used by the pool service (`DS_RSVC_CLASS_POOL`, which also
  hosts the container service, `ds_cont_svc_step_up()`) and the engine-side management service
  (`DS_RSVC_CLASS_MGMT`, started without a database via `ds_rsvc_start_nodb()`).
- **`rsvc_client`** (client, `src/common/rsvc.c`, still named `rsvc` rather than `dc_rsvc`):
  finds the current leader from a replica list and `-DER_NOTLEADER` hints, and reports when every
  known replica has failed to lead to a leader (`rsvc_client_stale()`), so the caller can refresh
  the list from the MS.

## File map

| File | Role |
|---|---|
| `src/rsvc/srv.c` | Class registry, service hash, `ds_rsvc_start` / `ds_rsvc_stop`, rdb callbacks (`rsvc_step_up_cb`, `rsvc_step_down_cb`, `rsvc_stop_cb`), state machine, `map_distd`, replica add/remove, distributed start/stop handlers, module (`rsvc_module`) |
| `src/rsvc/srv_common.c` | Attribute helpers over rdb (`ds_rsvc_set_attr`, `ds_rsvc_get_attr`, ...) |
| `src/rsvc/rpc.c`, `src/rsvc/rpc.h` | `RSVC_START` / `RSVC_STOP` collective RPCs (`RSVC_PROTO_SRV_RPC_LIST`) |
| `src/common/rsvc.c` | Client leader search: `rsvc_client_init`, `rsvc_client_choose`, `rsvc_client_complete_rpc`, stale-list detection and refresh (`rsvc_client_stale`, `rsvc_client_refresh`) |
| `src/include/daos_srv/rsvc.h` | `ds_rsvc_class` callbacks, `ds_rsvc` struct, states, start modes |

## Entry points

- Register a class: `ds_rsvc_class_register()` (e.g. `pool_svc_rsvc_class` in `src/pool/srv_pool.c`).
- Create replicas on several ranks: `src/rsvc/srv.c::ds_rsvc_dist_start` broadcasts `RSVC_START`;
  each rank runs `src/rsvc/srv.c::ds_rsvc_start_handler` -> `src/rsvc/srv.c::ds_rsvc_start`
  (mode `DS_RSVC_CREATE`, `DS_RSVC_START` or `DS_RSVC_DICTATE`) -> `rdb_create()` or
  `rdb_open()`, then `rdb_start()`. See [flows/pool-create.md](../flows/pool-create.md).
- Stop or destroy: `src/rsvc/srv.c::ds_rsvc_stop`, `src/rsvc/srv.c::ds_rsvc_dist_stop`.
- Handle a request: `ds_rsvc_lookup_leader()` returns the service only on the leader (otherwise
  `-DER_NOTLEADER` and a hint from `ds_rsvc_set_hint()`); `ds_rsvc_put_leader()` when done.
- Membership: `ds_rsvc_add_replicas()`, `ds_rsvc_remove_replicas()`.
- Map distribution: `ds_rsvc_request_map_dist()` wakes `map_distd`, which calls the class's
  `sc_map_dist` (pool map IV for the pool service).

## Leadership state machine (`src/include/daos_srv/rsvc.h::ds_rsvc_state`)

1. rdb elects this replica: `rsvc_step_up_cb` -> `DS_RSVC_STEPPING_UP` -> class `sc_step_up`.
   Success gives `DS_RSVC_UP`; `+DER_UNINIT` (database never bootstrapped) gives
   `DS_RSVC_UP_EMPTY` (leader of a database that hasn't been bootstrapped yet). On other errors
   the callback fails and rdb steps the replica down.
2. rdb reports loss of leadership: `rsvc_step_down_cb` -> `DS_RSVC_STEPPING_DOWN`, waits for
   leader references to drop, `sc_drain`, `sc_step_down` -> `DS_RSVC_DOWN`.
3. rdb asks to stop (`dc_stop`): `rsvc_stop_cb` schedules `rsvc_stopper` outside rdb context.

## Key structures

- `src/include/daos_srv/rsvc.h::ds_rsvc_class`: per-class callbacks (`sc_locate`, `sc_alloc`,
  `sc_bootstrap`, `sc_step_up`, `sc_step_down`, `sc_drain`, `sc_map_dist`, ...).
- `src/include/daos_srv/rsvc.h::ds_rsvc`: one replica: database handle, term, state, leader
  reference count, map-distribution state. Services embed it (e.g. `pool_svc.ps_rsvc`).
- `src/include/daos/rsvc.h::rsvc_client`, `src/include/daos/rsvc.h::rsvc_hint`: client
  replica list and leader hint.

## Threading

- Runs on the system xstream (xs 0), like rdb; `map_distd` and `rsvc_stopper` are ULTs created
  with `DSS_XS_SELF`.
- Step-up and step-down run from rdb's `rdb_callbackd` ULT.

## Invariants and gotchas

- Only the leader serves requests, and only between `ds_rsvc_get_leader()` and
  `ds_rsvc_put_leader()`; step-down waits for those references.
- Leader-only caches must be tagged with `s_term` and rebuilt on step-up; rdb TXs begin in that
  term.
- `sc_step_up` must not assume the database is initialized: return `+DER_UNINIT` for an empty
  one.
- Do not stop a service from inside an rdb callback; use the `dc_stop` path.
- `DS_RSVC_DICTATE` is catastrophic recovery, used by the checker (`src/chk/chk_leader.c`) when a
  pool service has lost its quorum (see `rdb_dictate()`); it can lose committed data.
- Metadata capacity for new service databases comes from `DAOS_MD_CAP` (MB),
  `src/rsvc/srv.c::ds_rsvc_get_md_cap`.

## Tests

- `src/rsvc/tests/rsvc_srv_tests.c` and `src/common/tests/rsvc_tests.c` (both in
  `utils/utest.yaml`); `src/rdb/tests` uses a test class (`DS_RSVC_CLASS_TEST`).
- Service-level: `src/tests/ftest/pool/svc.py`.

## Where to look for...

| Question | Look at |
|---|---|
| How a pool service replica starts | `src/pool/srv_pool.c::ds_pool_svc_start`, `src/rsvc/srv.c::ds_rsvc_start` |
| What happens when a pool service gets a new leader | `src/rsvc/srv.c::rsvc_step_up_cb`, `src/pool/srv_pool.c::pool_svc_step_up_cb` |
| How clients find the leader | `src/common/rsvc.c::rsvc_client_choose`, `src/pool/cli.c::dc_pool_choose_svc_rank` |
| Client stuck retrying old pool service replicas | `src/common/rsvc.c::rsvc_client_stale`, `src/pool/cli.c::dc_pool_choose_svc_rank` (refreshes replicas from the MS) |
| Pool service replica count and placement | `src/pool/srv_pool.c::ds_pool_svc_dist_create` |
| Pool map distribution after a change | `src/rsvc/srv.c::map_distd`, `src/pool/srv_pool.c::pool_svc_map_dist_cb` |
