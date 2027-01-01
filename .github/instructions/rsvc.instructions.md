---
applyTo: "src/rsvc/**,src/include/daos_srv/rsvc.h,src/include/daos/rsvc.h,src/common/rsvc.c"
description: "rsvc (replicated service framework) context and rules"
---
# Working in rsvc

Read [docs/kb/modules/rsvc.md](../../docs/kb/modules/rsvc.md) first; storage and Raft are in
[docs/kb/modules/rdb.md](../../docs/kb/modules/rdb.md), and replica creation end-to-end is in
[docs/kb/flows/pool-create.md](../../docs/kb/flows/pool-create.md).

- rsvc is shared by the pool service (which also hosts the container service) and the
  engine-side management service; changes to `struct ds_rsvc_class` or `enum ds_rsvc_state`
  affect all of them.
- Serve requests only between `ds_rsvc_lookup_leader()` / `ds_rsvc_get_leader()` and
  `ds_rsvc_put_leader()`; step-down waits for those references.
- `sc_step_up` must handle a database that hasn't been bootstrapped (return `+DER_UNINIT`).
  Leader-only state must be tagged with the term and rebuilt on each step-up.
- Don't stop a service from inside an rdb callback; `rsvc_stop_cb` defers to a ULT.
- Client leader search (`src/common/rsvc.c`) is common code linked into libdaos and the engine;
  keep it free of server-only dependencies.
- Tests: `src/rsvc/tests`, `src/common/tests/rsvc_tests.c`; service-level
  `src/tests/ftest/pool/svc.py`.
