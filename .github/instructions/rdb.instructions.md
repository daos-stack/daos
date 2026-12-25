---
applyTo: "src/rdb/**,src/include/daos_srv/rdb.h"
description: "rdb (Raft-replicated metadata database) context and rules"
---
# Working in rdb

Read [docs/kb/modules/rdb.md](../../docs/kb/modules/rdb.md) first; the service framework on top is
[docs/kb/modules/rsvc.md](../../docs/kb/modules/rsvc.md). The data model, TX semantics and caller
locking rules are in the header comment of `src/include/daos_srv/rdb.h`.

- `src/rdb/raft` is a submodule (`daos-stack/raft`); don't edit it here.
- A database is used from the system xstream (xs 0) only, and relies on Argobots' non-preemptive
  scheduling instead of locks. Don't add cross-xstream access.
- Every update goes through `rdb_tx_commit()` as one Raft entry, applied in order by
  `rdb_tx_apply()` on every replica. Apply must stay deterministic: same entry, same result.
- Never call `rdb_stop()` from an rdb callback or inside a TX; use the `dc_stop` callback path.
- Keep deletions "critical" (exempt from the free-space check) so a full database can recover.
- On-media layout changes (`src/rdb/rdb_layout.h`) need a `RDB_LAYOUT_VERSION` bump and upgrade
  handling; RPC format changes need a `DAOS_RDB_VERSION` bump.
- Tests: `src/rdb/tests`, `src/rdb/raft_tests/raft_tests.py`; service-level
  `src/tests/ftest/pool/svc.py`.
