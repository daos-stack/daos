---
id: flow-nvme-device-states
kind: flow
related: [control, rebuild]
---
# Flow: NVMe device state transitions without VMD

This chart follows drive B replacing drive A and includes the supported unplug/replug and
same-device-revive paths. For the standard replacement procedure and recovery cautions, see
[drive replacement](drive-replace.md).

The state shown by `dmg storage query list-devices` is derived from the device's plugged, faulty,
and SMD-membership flags in `src/mgmt/srv_query.c::ds_mgmt_smd_list_devs`. `UNPLUGGED` takes
precedence over the other flags: it can hide whether the persisted SMD device is normal or faulty.
When that same drive is reinserted, its underlying state is shown again. `UNKNOWN` is the protobuf
default, not a normal lifecycle state.

With VMD disabled, a newly inserted drive must be bound to a userspace driver using
`dmg storage nvme-rebind` before DAOS can discover it as `NEW`.

```mermaid
flowchart TD
  START["Start<br/>A: NORMAL<br/>B: not installed or discovered"]
  EVICT["Fault detected automatically or run dmg storage set nvme-faulty<br/>A: EVICTED<br/>B: not installed or discovered<br/>Faulty-device reaction rebuilds A's targets"]
  UNPLUG_FAULTY["Physically remove A<br/>A: UNPLUGGED (SMD still records faulty)<br/>B: not installed or discovered"]
  UNPLUG_HEALTHY["Physically remove healthy A<br/>A: UNPLUGGED (SMD still records normal)<br/>B: not installed or discovered"]
  REPLUG_FAULTY["Reinsert A<br/>A: EVICTED (fault state persists)<br/>B: not installed or discovered"]
  REPLUG_HEALTHY["Reinsert A<br/>A: NORMAL<br/>B: not installed or discovered"]
  READY_EVICTED["Insert B, then run dmg storage nvme-rebind<br/>A: EVICTED (still physically present)<br/>B: NEW"]
  READY_UNPLUGGED["Insert B, then run dmg storage nvme-rebind<br/>A: UNPLUGGED (faulty SMD record persists)<br/>B: NEW"]
  REPLACE["Run dmg storage replace nvme --old-uuid=A --new-uuid=B<br/>Requires A faulty and out of service; B discoverable and not in SMD"]
  REPLACED["Replacement succeeds; SMD target mapping moves to B and reintegration is triggered<br/>A: EVICTED if still plugged; otherwise no longer listed<br/>B: NORMAL"]
  B_GONE_EVICTED["If B is removed before replacement<br/>A: EVICTED<br/>B: not listed (unassigned NEW device was removed)"]
  B_GONE_UNPLUGGED["If B is removed before replacement<br/>A: UNPLUGGED<br/>B: not listed (unassigned NEW device was removed)"]
  REUSE["Test/accidental-recovery only: replace A with itself<br/>A: NORMAL<br/>B: not installed or discovered<br/>No incremental reintegration"]

  START -->|Fault or manual eviction| EVICT
  START -->|Remove while healthy| UNPLUG_HEALTHY
  UNPLUG_HEALTHY -->|Auto-faulty after sufficient reported I/O errors| UNPLUG_FAULTY
  UNPLUG_HEALTHY -->|Reinsert same A| REPLUG_HEALTHY
  EVICT -->|Remove A| UNPLUG_FAULTY
  UNPLUG_FAULTY -->|Reinsert same A| REPLUG_FAULTY
  EVICT -->|Leave A plugged; install and rebind B| READY_EVICTED
  UNPLUG_FAULTY -->|Install and rebind B| READY_UNPLUGGED
  READY_EVICTED --> REPLACE
  READY_UNPLUGGED --> REPLACE
  REPLACE -->|Success| REPLACED
  EVICT -->|Optional same-UUID revive; A must be plugged| REUSE
  READY_EVICTED -->|B removed before replace| B_GONE_EVICTED
  READY_UNPLUGGED -->|B removed before replace| B_GONE_UNPLUGGED
  B_GONE_EVICTED -->|Reinsert B and rebind| READY_EVICTED
  B_GONE_UNPLUGGED -->|Reinsert B and rebind| READY_UNPLUGGED
```

While A is unplugged, failed I/O can accumulate read/write errors
(`src/bio/bio_recovery.c::bio_xsctxt_health_check` and `bio_media_error`). When enabled,
auto-faulty marks its SMD record faulty once the combined count exceeds the configured threshold
(`src/bio/bio_monitor.c::is_bbs_faulty` and `auto_faulty_detect`). The default threshold is 10
(`src/bio/bio_xstream.c::bio_nvme_init_ext`); a WAL or metadata device is faulted on any read/write
error, and stalled I/O also triggers auto-faulty regardless of that setting. The reported state
remains `UNPLUGGED` until A is reinserted, when it is shown as `EVICTED`. This transition is not
guaranteed merely by unplugging: qualifying errors or stalled I/O must be reported.

`EVICTED` means the device is faulty and not in use; physically removing it makes the reported
state `UNPLUGGED` while its faulty SMD record remains. A successful replacement removes A's SMD
record. Thus, if A was already unplugged, it is no longer listed after replacement; if it is still
plugged, it remains visible as `EVICTED` until removed or the engine restarts. (If DAOS rediscovers
A, it would report NEW.)
A new, unassigned B that is removed before replacement is not an SMD device and is no longer listed,
rather than being reported as `UNPLUGGED`.
