---
id: flow-drive-replace
kind: flow
related: [control, pool, rebuild, flow-nvme-device-states]
---
# Flow: replace a drive and verify recovery

This flow distinguishes device-level NVMe replacement from offline engine/rank storage recovery.
For the state transitions of both the old and replacement drives, see the
[NVMe device-state flow](nvme-device-states.md).
`dmg storage format --replace` is not a single-device replacement command: `--replace` reuses a
rank identity, and a format request can format all NVMe devices configured for an engine that
needs its superblock. Treat the engine's local pool data as lost and recover it through rebuild.
Device state and pool-target state are different: `dmg storage query list-devices` verifies the
device, while pool queries verify target membership and rebuild progress. See
[SSD management](../../admin/administration.md#ssd-management),
[pool reintegration](../../admin/pool_operations.md#reintegration), and the
[rebuild flow](rebuild.md).

## Online NVMe replacement

Use this path for a regular NVMe SSD that supports online hotplug. SysXS failures terminate the
engine and use the offline path below. The SSD management commands are dispatched through
`src/control/cmd/dmg/storage_query.go::nvmeReplaceCmd.Execute` and
`src/control/server/ctl_smd_rpc.go::singleDevSmdManage`.

```mermaid
flowchart TD
  A[Query device UUID, rank, targets, state] --> B{Device already EVICTED?}
  B -- No --> C[Mark faulty, unless auto-evicted]
  C --> D[Old device NORMAL to EVICTED; affected targets rebuild]
  B -- Yes --> D
  D --> E[Hot-remove old SSD]
  E --> F[Insert replacement SSD]
  F --> G{VMD enabled?}
  G -- No --> H[Bind new SSD to userspace driver with nvme-rebind]
  G -- Yes --> I[New SSD appears as NEW]
  H --> I
  I --> J[Run storage replace nvme with old and new UUIDs]
  J --> K[Verify new UUID NORMAL; old UUID remains EVICTED until unplugged]
  K --> L[Check affected pool rebuild and target state]
  L --> M{Target is still excluded and should return?}
  M -- Yes --> N[Run pool reintegrate for pool, rank, and target index]
  M -- No --> O[No pool reintegrate needed]
  N --> P[Verify rebuild completes and target becomes UPIN]
  O --> Q[Recovery complete]
  P --> Q
```

1. Record the old device UUID, its rank, and target indices:

   ```bash
   dmg -l <host> storage query list-devices
   ```

   Before a fault, the old device is normally `NORMAL`. If it is already `EVICTED`, do not issue
   `set nvme-faulty` again. `dmg storage query list-devices --show-evicted` can list evicted
   devices only.
2. If the device has not already been evicted automatically, mark it faulty:

   ```bash
   dmg storage set nvme-faulty --host=<host> --uuid=<old-device-uuid>
   ```

   The device changes from `NORMAL` to `EVICTED`; DAOS starts the faulty-device reaction, which
   rebuilds the targets on that SSD. Check the old UUID with `dmg storage query list-devices`.
3. Hot-remove the old SSD and insert the replacement. The old device remains `EVICTED` until it
   is unplugged. The replacement is expected to appear as `NEW` before it is assigned for use.
   Query again to confirm both UUIDs and host/rank association.
4. If VMD is not enabled, bind the inserted SSD to a userspace driver, then replace the device:

   ```bash
   dmg storage nvme-rebind -a <new-device-pci-address> -l <host>
   dmg storage replace nvme --host=<host> \
     --old-uuid=<old-device-uuid> --new-uuid=<new-device-uuid>
   ```

   On success, the new device transitions `NEW` -> `NORMAL`; the old device remains `EVICTED`
   until physically unplugged. Verify device state and health:

   ```bash
   dmg -l <host> storage query list-devices --health
   ```

   The new UUID should be `NORMAL` and show the expected rank and target IDs. The old UUID should
   be absent after unplugging (or remain `EVICTED` if still present).
5. Verify storage and pool recovery separately:

   ```bash
   dmg -l <host> storage query list-pools --uuid=<pool-uuid> --verbose
   dmg pool query <pool-uuid>
   ```

   `list-pools` shows the pool-to-rank/target association; `pool query` reports pool target and
   rebuild status. A `NORMAL` device alone does not prove that a pool target has returned to the
   healthy `UPIN` state. If a target remains excluded and should return to this pool, reintegrate
   only the affected target(s):

   ```bash
   dmg pool reintegrate <pool-uuid> --ranks=<rank> --target-idx=<target-index-list>
   ```

   Verify rebuild completion and that the target is `UPIN` in the pool map. Do not use
   `dmg system reintegrate` for a device-only hot replacement unless the whole rank needs to be
   returned to all of its pools.

## Missing SSD at startup: offline device replacement

An SSD removed or lost while the engine is down cannot normally be replaced with `dmg` after
restart. `src/bio/bio_xstream.c::assign_xs_bdev` requires the SMD-mapped device to be present
even when its persisted state is `FAULTY`; `src/bio/bio_xstream.c::init_xs_blobstore_ctxt`
fails if it is absent. A replacement at the same PCI address has a different device UUID and
does not satisfy that mapping. The control-plane startup scan may fail even earlier for a missing
configured PCI address (`src/control/server/storage/bdev/backend.go::groomDiscoveredBdevs`).
With VMD, finding another backing device for the configured VMD address can pass that scan, but
does not satisfy the SMD UUID lookup.

While the rank is down, surviving pool services can exclude it and rebuild its data, depending on
the self-heal policy and available redundancy. This can affect the whole rank, not just the missing
device (`src/pool/srv_pool.c::pool_svc_check_node_status`).

If the original device is still discoverable and SMD records it as `FAULTY`, the engine can start
with its blobstore out of service; the online replacement path can then be used. If it is absent,
reinserting the original device may restore startup. Otherwise, `ddb dev_replace`, introduced by
DAOS-17180, provides an offline SMD mapping repair for eligible cases:

```mermaid
flowchart TD
  A[Engine stopped; mapped SSD missing] --> B[Install and expose unused replacement]
  B --> C{Can ddb initialize and list both records?}
  C -- No --> X[Stop; investigate or use engine recovery]
  C -- Yes --> D[ddb dev_replace: map new UUID as FAULTY]
  D --> E[Start engine with replacement discoverable]
  E --> F[dmg replace: new UUID as both old and new]
  F --> G[Verify device, rank, pool targets and rebuild]
```

This is a low-level, version-dependent recovery operation, not the documented online hotplug
procedure. Confirm support for the deployed version and platform before modifying SMD. The
original DAOS-17180 change notes that it cannot handle a missing system SSD in MD-on-SSD mode;
use the failure-specific engine recovery procedure for a SysXS failure. Further constraints:

- Both `src/utils/ddb/ddb_vos.c::dv_dev_list` and
  `src/utils/ddb/ddb_vos.c::dv_dev_replace` initialize standalone VOS using target 0. If that
  target requires the missing device, initialization can fail before the SMD mapping is repaired.
- DDB reads `daos_nvme.conf` from the sys-db directory and initializes SPDK. The existing SPDK
  configuration must load successfully and discover the replacement; changing only the server
  `bdev_list` does not itself rewrite this file. Resolve configuration or discovery failures
  using the deployment's supported procedure; do not edit SMD or format drives speculatively.
- BIO may attempt to initialize a blobstore when loading one from a discovered device fails
  (`src/bio/bio_xstream.c::create_bio_bdev`). Ensure the replacement is truly unused and protect
  other devices from unintended initialization. Run the two DDB commands in separate processes
  because NVMe-backed DDB operations cannot safely
  reinitialize SPDK in one process; see [DDB limitations](../../../src/utils/ddb/README.md#limitations).

1. Stop the affected engine before accessing its sys DB. Install and prepare the unused
   replacement, and ensure the SPDK configuration can discover it. Identify the affected engine's
   sys-db directory, original device UUID, rank and target IDs from existing records.
2. List devices and confirm the absent original UUID is `inuse:yes, plugged:no` and the
   replacement UUID is `plugged:yes, inuse:no`:

   ```bash
   ddb dev_list -p <sys-db-directory>
   ```

   If DDB cannot initialize or the records are not as expected, stop. Do not substitute another
   UUID. `src/bio/bio_device.c::bio_dev_list` includes both discovered devices and SMD records
   for absent devices.
3. In a separate DDB process, replace the original SMD mapping:

   ```bash
   ddb dev_replace -p <sys-db-directory> <old-device-uuid> <new-device-uuid>
   ```

   `src/bio/smd/smd_device.c::smd_dev_replace` moves the target mappings to the new UUID and
   records it as `FAULTY`; this does not restore pool data. Start the engine with the replacement
   discoverable, and check `dmg system query -v` and `dmg -l <host> storage query list-devices`.
4. Once the engine is available and the replacement is faulty/out of service, revive **the new
   UUID**, using it for both arguments:

   ```bash
   dmg storage replace nvme --host=<host> \
     --old-uuid=<new-device-uuid> --new-uuid=<new-device-uuid>
   ```

   `src/bio/bio_device.c::revive_dev` starts device setup and requests reintegration. Verify the
   device is `NORMAL`, inspect each affected pool with `dmg pool query`, and confirm rebuild and
   reintegration complete with the expected targets `UPIN`. If targets remain excluded, reintegrate
   the affected targets as in the online procedure; if the whole rank was excluded, use the
   appropriate rank reintegration procedure. A restart can miss automatic reintegration
   (`src/bio/bio_device.c::replace_dev`).

If offline repair cannot initialize or is unsuitable, use the applicable engine/rank recovery
procedure below. `dmg storage format --replace` is not a single-device substitute: it selects
rank identity, and formatting can destroy data on other SSDs assigned to that engine.

## Offline engine or rank recovery

Use device-level replacement when it is supported and viable, rather than formatting the engine.
The documented `dmg storage replace nvme` procedure assumes online hotplug; the offline DDB path
above has additional prerequisites and limitations.

The following offline procedure is for engine/rank storage recovery when formatting is required,
such as a SysXS failure or loss of engine metadata. It is not a way to ask DAOS to replace only one
NVMe device. The `--replace` option preserves the old rank identity; it does not limit formatting to
the failed device. When the engine needs a new superblock, `formatEngineBdevs()` formats the NVMe
tiers configured for that engine. Local data on those devices, including healthy devices in the same
engine, must be treated as lost and reconstructed by rebuild. Preserve metadata for other engines
on a multi-engine host. See `src/control/server/instance_storage_rpc.go::formatEngineBdevs`.

```mermaid
flowchart TD
  A[Verify rank and failed device] --> B[Stop daos_server and replace hardware]
  B --> C[Perform failure-specific storage repair]
   C --> D[Start daos_server and format engine storage with --replace]
  D --> E{Engine rejoins with original rank?}
  E -- No --> X[Stop and resolve format or rank issue]
  E -- Yes --> F[Verify system rank Joined]
  F --> G[Verify replacement device NORMAL and healthy]
  G --> H[Run system reintegrate for rank]
  H --> I[Verify pool rebuild completes and targets become UPIN]
```

1. Verify the affected rank and device before stopping the server:

   ```bash
   dmg system query -v
   dmg -l <host> storage query list-devices
   ```

   The engine/rank may be `Errored` or `Excluded`; the device query identifies the failed device,
   its role, and whether it is `EVICTED` or `UNPLUGGED`.
2. Stop `daos_server`, replace the device, and perform the failure-specific repair. For documented
   SysXS recovery, remove only the failed engine's superblock as described in
   [SysXS device failure recovery](../../admin/administration.md#sysxs-device-failure-recovery).
3. Restart `daos_server`, then format the recovered engine using its prior rank. This can reset
   every NVMe device configured for that engine, not just the failed SSD; only proceed when this
   broader data loss and rebuild are intended:

   ```bash
   dmg storage format --replace -l <host>
   ```

   `--replace` preserves the old rank identity; it is not a device selector. Before format
   completes, the new device may be `NEW`. After format, verify the expected devices are `NORMAL`
   and healthy, and verify that the engine joined with the original rank:

   ```bash
   dmg system query -v
   dmg -l <host> storage query list-devices --health
   ```

4. Reintegrate the returned rank into all pools and verify the resulting rebuild:

   ```bash
   dmg system reintegrate --ranks=<rank>
   dmg pool query <pool-uuid>
   ```

   The pool targets transition through `UP` while reintegration/rebuild is pending and become
   `UPIN` when healthy. Confirm rebuild completion for every affected pool.