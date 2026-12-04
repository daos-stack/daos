# Experimental GPU namespace client

The namespace client performs **component lookup/open, exclusive file create,
mkdir and close** from a GPU-owned request queue against the existing CPU
DAOS object protocol. It does not use a CPU request service or modify the
server protocol. This is an initial namespace subset, not the full libdfs API.

## Setup and requests

Include `namespace_host.h` on the host and `namespace.cuh` in CUDA code. Call
`namespace_client_create(dfs, config, local_ipv4, options, stream,
handle_capacity, oid_count, &owner, &device)` during host setup. The mounted
DFS, pool and container must remain open until destruction succeeds. Setup
reserves one OID lease and prepares the topology, connections, registrations
and serializer manifests. There is no host progress loop during GPU requests.

The root handle is `1u << 16`. Submit `namespace_request` with a parent handle,
a single component of 1–255 bytes, and `opcode::lookup`, `opcode::create` or
`opcode::mkdir`. Create is exclusive: an existing name returns
`status::backend` with `backend_rc == -DER_EXIST`. Missing lookup returns
`-DER_NONEXIST`. These expected conditional errors do not poison the transport.
The permission bits argument applies only to create/mkdir; credentials are
captured from the setup process. Embedded NUL, slash, `.` and `..` are rejected.
There is no symlink resolution or automatic path walking. Open an existing
component with lookup, which returns a new generation-tagged metadata handle.

One GPU owner calls `progress(device)` while producers use separate lanes.
Poll/release tickets through `*device.engine->queue`. Successful lookup/create/
mkdir returns a handle in `result.value`. `namespace_close` retires the handle;
stale generations are rejected, and wrapped generations are never reused.
The root handle cannot be closed. Handle-table or OID-lease exhaustion is
explicit. A failed or canceled create consumes its allocated OID permanently.

Directory entries use the real DFS layout-v3 `DFS_INODE` byte-array record,
conditional dkey fetch/insert and synchronous DTX update flags. File and
namespace request manifests are produced by actual CPU serializers; device
code rebinds detached manifests using discovered OID/shard offsets. The Linux
inode layout is checked during setup. Inherited chunk sizes are retained;
class overrides incompatible with the reserved lease return unsupported.

## Dynamic placement

`daos_gpu_layout_export` captures a healthy jump-v2 topology with its original
child and target order. It discovers every target URI during setup and checks
that discovery did not change the map version. `layout_place` places arbitrary
supported OIDs on the GPU, including IDs allocated after the kernel starts.
There is no table of pre-opened OIDs. The namespace dispatcher computes the
parent's layout, hashes the component into a logical shard, and uses that
shard's established target session. All rebinding finishes before submission;
accepted calls retain their manifests and registered memory through completion.

The supported map has at most 256 domains and 128 targets, all UPIN, with no
PDA, replication or EC. Object layout version must be 2; S1 through SX-style
non-replicated hashed directories and byte-array files are supported. Pool
changes, remapping and unsupported properties require explicit host recovery.
All target sessions must be revoked before metadata or registrations are freed.

## Validation

Portable state-machine tests cover inode fields, create/lookup/mkdir, expected
errors, 255-byte names, and handle generations. The serializer suite includes
256 namespace fetch/insert requests with dynamic OIDs and shards. The separate
`gpu_layout_test` compares 7,680 OIDs across healthy multi-domain topologies
against the actual CPU jump-v2 implementation.

On the Linux GPU node, build and run:

```sh
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
./install/bin/gpu_layout_test
./install/bin/gpu_object_schema_test
./install/bin/native_gpu_namespace_smoke POOL POSIX_CONTAINER IFACE LOCAL_IPV4
```

Use a disposable relaxed-mode POSIX test container with redundancy disabled,
non-replicated directory/file classes and checksums/compression/dedup/encryption
disabled, as required by the existing GPU object subset. The smoke creates a
uniquely named directory and child on the GPU, checks duplicate/missing names,
then verifies with CPU libdfs and removes the test directory after the GPU and
all sessions stop. It has not yet been executed on hardware in this workspace.
CUDA SDK-header syntax checks are not an NVCC build or a NIC/GPU execution test.

## Still missing

Unlink/rmdir, readdir, transactional rename, symlink/path traversal and full
open flags are not implemented. Balanced DFS mounts and snapshots are rejected.
GPU-opened metadata handles are not yet wired into the positional DFS I/O
factory; that factory still binds a pre-opened host file. Do not treat metadata
lookup as an I/O-capable POSIX file descriptor. Full transaction/recovery and
redundancy support remain outside the current object subset.
