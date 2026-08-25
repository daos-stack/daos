# Per-Pool Node Authentication

DAOS user authentication establishes *who* is connecting to a pool: the
agent verifies the local process's identity and signs a credential that
the servers trust. It does not establish *where* the connection comes
from — any machine running a trusted agent can present credentials for
any pool.

Per-pool node authentication adds that missing dimension. When enabled
on a pool, a client must first present a certificate proving that its
machine (or tenant group) has been explicitly granted access to that
pool. If the client fails to prove that it is even allowed to attempt
to connect, then its request is rejected immediately, regardless of
the connecting user's ACL permissions.

Typical uses:

- **Multi-tenant clusters**: restrict each tenant's pools to that
  tenant's compute nodes.
- **Sensitive pools**: limit access to a small set of hardened nodes,
  even though the whole cluster shares one DAOS system.

## How It Works

Each protected pool has its own intermediate **pool CA**, signed by the
DAOS CA, and stored as a property on the pool. The administrator then
uses the pool CA to issue certificates to clients:

- A **node certificate** (`node:<hostname>`) is meant for exactly one
  client machine. The server checks that the certificate's name matches
  the machine name the client's agent reports.
- A **tenant certificate** (`tenant:<name>`) is shared by a group of
  machines. Any node holding the tenant certificate and key may
  connect.

The machine name comes from the client's agent and is not verified. A
node certificate guards against misdeployment, not against a
compromised host; revoking the certificate identity does. Short
hostnames must be unique across the tenants sharing a pool.

At pool connect time, the agent attaches the certificate and a signed,
time-limited proof-of-possession to the connection request. The server
validates the certificate chain against the pool CA, checks the name
and revocation state, and verifies the proof-of-possession before
allowing the connection. Pools without a pool CA are unaffected — the
connect path is unchanged.

All node authentication administration lives under one command group:

```
dmg pool node-auth enable      Enable node authentication on a pool
dmg pool node-auth generate-ca Generate a pool CA without contacting the system
dmg pool node-auth disable     Disable node authentication on a pool
dmg pool node-auth status      Show CAs and revocations for a pool
dmg pool node-auth issue       Issue node/tenant certificates
dmg pool node-auth generate-cert Mint node/tenant certificates without contacting the system
dmg pool node-auth revoke      Revoke a node or tenant identity
dmg pool node-auth add-ca      Add a CA to the pool's bundle (rotation)
dmg pool node-auth remove-ca   Remove a CA from the pool's bundle
```

## Requirements

- Servers and clients at a DAOS version supporting pool protocol v8.
  Older servers ignore the feature entirely; older clients cannot
  connect to a pool that requires node authentication (the connection
  fails with `-DER_PROTO`).
- Transport security enabled (`allow_insecure: false` on servers,
  agents, and dmg). This implies that the DAOS CA public certificate
  (`daosCA.crt`) has been distributed to servers and agents, as it is
  required to validate certificate chains.
- Access to the DAOS CA private key (`daosCA.key`) only when generating
  pool CAs. dmg looks for it in the DAOS CA directory, the `daosCA`
  directory that `gen_certificates.sh` wrote when the system's
  certificates were generated. It expects that directory at
  `/etc/daos/daosCA`; if yours is elsewhere, set `ca_dir` in
  `daos_control.yml`. The directory is readable only by root unless
  its permissions were changed, so run these commands as root.

Key custody by operation: generating a pool CA (`enable`/`add-ca`)
signs with the **DAOS CA key**; issuing client certificates (`issue`)
signs with the **pool CA key**; revoking needs *no* key at all — see
[Revoking Access](#revoking-access).

## Enabling Node Authentication on a Pool

Generate a pool CA, signed by the DAOS CA, and install it on the pool:

```console
$ dmg pool node-auth enable tank
Pool CA written to /etc/daos/daosCA/pools/<pool_uuid>_ca.<fp>.crt and
  /etc/daos/daosCA/pools/<pool_uuid>_ca.<fp>.key
Node authentication enabled on tank
Handles evicted: 0
Pool CA valid until 2029-06-14T09:30:00Z; rotate before then (add-ca, reissue, remove-ca)
```

The pool CA is valid until the DAOS CA itself expires unless
`--validity` asks for less (`90d`, `26w`, `2y`); it can never outlast the DAOS CA.
See [Certificate Lifetimes and Renewal](#certificate-lifetimes-and-renewal).

The pool CA is signed with the DAOS CA key in the DAOS CA directory
(`--daos-ca-cert` and `--daos-ca-key` override). The CA *certificate*
is stored on the pool; the CA *private key* is written only on the
admin node, to `pools/` in the DAOS CA directory (the *pool CA
directory*), beside the DAOS CA key and under the same protection.
`issue` looks for it there. A pool can have more
than one CA, so the file names carry the first eight characters of the
CA's fingerprint (`<fp>`). Pass `--output` to keep it somewhere else.
See [Protecting the Pool CA Key](#protecting-the-pool-ca-key).

If the DAOS CA key is kept on a host without a connection to the
system (an air-gapped signing host), generate the pool CA there and
import only the certificate:

```console
# on the signing host, which holds daosCA.key and does NOT require access to
# the running system:
$ dmg pool node-auth generate-ca <pool_uuid> --daos-ca-cert /path/to/daosCA.crt \
    --daos-ca-key /path/to/daosCA.key -o /path/to/pool_cas
Pool CA written to /path/to/pool_cas/<pool_uuid>_ca.<fp>.crt and
  /path/to/pool_cas/<pool_uuid>_ca.<fp>.key
Pool CA valid until 2029-06-14T09:30:00Z
Install it with: dmg pool node-auth enable <pool_uuid> --cert /path/to/pool_cas/<pool_uuid>_ca.<fp>.crt

# on the normally-connected admin node:
$ dmg pool node-auth enable tank --cert /path/to/pool_cas/<pool_uuid>_ca.<fp>.crt
```

`generate-ca` takes the pool UUID (`dmg pool query tank` shows it),
since it cannot resolve a label without the system. The private key
stays on the signing host; mint node certificates there too, with
`generate-cert` — see [Issuing Client Certificates on a signing
host](#issuing-client-certificates-on-a-signing-host).

A pool CA is bound to one pool, and the server refuses to install a CA
generated for a different pool, as well as any CA that does not chain
to the DAOS CA.

From the moment authentication is enabled, **every connection to the
pool requires a certificate**: existing handles are evicted, and
clients reconnect once their certificates are deployed. Pass
`--no-evict` to keep existing handles open until they close on their
own.

Inspect a pool's node authentication state at any time:

```console
$ dmg pool node-auth status tank
Node authentication: enabled
CA Certificate [0]:
  Subject:     ...
  Issuer:      ...
  Not Before:  ...
  Not After:   ...
  Fingerprint: 3f2a...
Revocations: none
```

`status --issued` also lists the certificates `issue` has staged on this
admin host for the pool, with each one's expiry (`--output` names another
staging directory):

```console
$ dmg pool node-auth status tank --issued
...
Issued certificates: 2
  node:client01  2027-08-26T17:22:05Z
  node:client02  2026-11-07T17:22:05Z
    WARNING: node:client02 expires in 9 day(s), on 2026-11-07
Revocations: none
```

## Issuing Client Certificates on an admin node

`dmg pool node-auth issue` issues client certificates signed with the
pool CA key on the admin node. These certificates must be securely
distributed to the client nodes that will use them. In this mode, dmg
contacts the management service to resolve the pool and perform revocation
watermark bookkeeping, if necessary.

Per-node certificates take the client's *short* hostname (`client01`,
not `client01.example.com`):

```console
$ dmg pool node-auth issue tank --node client01 --node client02
  node:client01: /etc/daos/daosCA/pools/<pool_uuid>/client01/<pool_uuid>.crt, .../<pool_uuid>.key (valid until 2027-08-26T14:02:11Z)
  node:client02: /etc/daos/daosCA/pools/<pool_uuid>/client02/<pool_uuid>.crt, .../<pool_uuid>.key (valid until 2027-08-26T14:02:11Z)
Certificates issued for 2 node(s)
Copy each pair to its node and install it there with: daos_agent node-cert install <certificate file>
```

A tenant certificate is shared by a group of machines:

```console
$ dmg pool node-auth issue tank --tenant teamA
```

Client certificates are valid until the pool CA expires unless
`--validity` asks for less (`90d`, `26w`, `2y`). `issue` signs with
the pool's newest CA, whose key it expects in the pool CA directory,
and stages the results under `<pool_uuid>/<name>/` there;
`--pool-ca-key` and `--output` override, and `--pool-ca-cert` names the
certificate when it is not the `.crt` file beside the key.
`--node` takes hostlist syntax (`client[01-16]`) and may be repeated;
`--node` and `--tenant` cannot be mixed. Names are
limited to alphanumerics, `-`, and `_`; a tenant name may also contain
`.`, and a node name is the client's short host name.

### Issuing Client Certificates on a signing host

When the pool CA key is kept on a host without a system connection,
`generate-cert` mints the same certificates there:

```console
# on the signing host, which holds the pool CA key
$ dmg pool node-auth generate-cert <pool_uuid> --pool-ca-key /path/to/pool_cas/<pool_uuid>_ca.<fp>.key \
    --node client01 --node client02 -o /path/to/node_certs
  node:client01: /path/to/node_certs/client01/<pool_uuid>.crt, .../<pool_uuid>.key (valid until 2027-08-26T14:02:11Z)
  node:client02: /path/to/node_certs/client02/<pool_uuid>.crt, .../<pool_uuid>.key (valid until 2027-08-26T14:02:11Z)
Certificates issued for 2 node(s)
Copy each pair to its node and install it there with: daos_agent node-cert install <certificate file>
Revocation state was not consulted: revoke before minting a replacement for a revoked identity
```

### Reissuing a certificate

Reissuing normally follows a revocation — see [Revoking
Access](#revoking-access): revoke the identity, then `issue` it a new
certificate, which is dated past the revocation and valid immediately.
`issue --replace` does both in one step.

Issuing without revoking does not invalidate the earlier certificate;
it stays usable until it expires. `issue` therefore refuses to
overwrite a node certificate it previously staged from the same CA
unless that identity has since been revoked:

```console
$ dmg pool node-auth issue tank --node client01
ERROR: certificate already issued for node(s) client01 in
  /etc/daos/daosCA/pools/<pool_uuid>; reissuing leaves the existing
  certificate valid until it expires. Pass --replace to revoke it
  first, or --output to issue alongside it
```

`--replace` revokes the identity and then issues a certificate dated
past the revocation:

```console
$ dmg pool node-auth issue tank --node client01 --replace
Revoked the existing certificate(s) for node(s) client01
  node:client01: /etc/daos/daosCA/pools/<pool_uuid>/client01/...
```

Tenant certificates are held by many machines, so `issue` does not
refuse a staged copy and rejects `--replace` for `--tenant`. To rotate
a tenant, issue under a new name, deploy to every holder, then revoke
the old name. Revoking a name invalidates every certificate issued
under it, including one issued a moment earlier.

### Choosing node vs. tenant certificates

| | Node certificate | Tenant certificate |
|---|---|---|
| Grants access to | one named machine | any machine holding it |
| Server checks machine name | yes, as reported by the agent | no |
| Deployment | unique file per node | same file on every node |
| Revocation blast radius | that node's handles | **all** pool handles (default) |

Prefer node certificates; use tenant certificates when per-node
issuance is impractical.

## Deploying Certificates to Clients

Copy each certificate and key to its client node over a secure
channel, and install the pair there as root:

```console
# on the admin host, as root
$ scp /etc/daos/daosCA/pools/<pool_uuid>/client01/<pool_uuid>.* client01:
# on client01, as root
$ daos_agent node-cert install ~/<pool_uuid>.crt
```

`install` refuses a pair that cannot work on the node: one issued for
another machine, one that has expired, or a key that does not match.
Otherwise it places both files in the agent's node certificate
directory (default `/etc/daos/certs/node_certs/`) with the owner and
modes the agent requires, removes the copies it was given unless
`--keep-original` is set, and runs the check described under
[Verifying a Deployment](#verifying-a-deployment). The key is taken
from the `.key` file beside the certificate unless it is given as a
second argument.

A node holds one certificate per pool: its node certificate or a
tenant certificate. The agent picks up new or replaced files without a
restart. It refuses a key it cannot read or whose mode is wider than
0400, and a directory that group or others can write.

Once a pair is deployed and verified, delete the staged copy from the
admin host (`/etc/daos/daosCA/pools/<pool_uuid>/<node>/`). `issue` writes
every private key there in plaintext, and until the copies are deleted
the admin host holds every node identity it has minted. `status
--issued` lists only what is still staged.

## Configuring Agents

The agent looks for `<pool_uuid>.crt` and `<pool_uuid>.key` in its
node certificate directory (`credential_config.node_cert_dir`, default
`/etc/daos/certs/node_certs/`) at every connect, so a newly deployed or
reissued pair is used without a restart. The only required
configuration is for transport security to be enabled.

With no file for the pool, the connect proceeds without a certificate;
if the pool requires one it is refused with `-DER_NO_NODE_CERT`. A
file that is present but cannot be used (expired, wrong machine name,
key does not match, unreadable, or kept in a directory that group or
others can write) fails the connect with `-DER_BAD_CERT` before it
reaches the server; `daos_agent node-cert check` names the problem.

Set `credential_config.node_cert_dir` in `daos_agent.yml` to use a
directory other than the default of `/etc/daos/certs/node_certs/`.

## Verifying a Deployment

`install` ends with `node-cert check`, which can also be run on its
own on the client node as root. It verifies every link, from a running
agent and management-service reachability through to the certificate
chaining to the pool's *current* CA and the identity not being revoked:

```console
$ sudo daos_agent node-cert check tank
running as daos_agent, the owner of /etc/daos/certs/agent.key
daos_agent logging to file /var/log/daos/daos_agent.log
loaded agent config from path: /etc/daos/daos_agent.yml
  agent:               running
  management service:  reachable
  pool:                8f2e... (requires node certificates)
  cert dir:            /etc/daos/certs/node_certs (exists)
  cert file:           8f2e....crt  found, parses OK
  key file:            8f2e....key  found, mode 0400, owner daos_agent, matches cert
  CN:                  node:client01
  machine name:        client01  (match)
  validity:            2026-08-14 .. 2027-08-14 (OK)
  chain:               verifies against the pool's current CA
  revocation:          not revoked
```

Without a pool, it checks every certificate deployed on the node.

Within 30 days of an expiry, or before a certificate's validity
starts, the check passes and marks the line `WARN`:

```console
  validity:            WARN 2026-08-14 .. 2026-09-10 (certificate expires in 15 day(s), on 2026-09-10; reissue)
  pool CA:             WARN pool CA "DAOS Pool CA 8f2e..." expires in 15 day(s), on 2026-09-10; rotate the pool CA with dmg pool node-auth add-ca
```

For failures, see [Troubleshooting](#troubleshooting).

## Revoking Access

`dmg pool node-auth revoke` invalidates every certificate issued to an
identity — every copy, dated before the revocation — and evicts pool
handles. It needs pool admin privileges, not the pool CA key:

```console
$ dmg pool node-auth revoke tank --node client01
Revoked node:client01
  Watermark:       2026-08-13T17:22:05Z
  Handles evicted: 3 (machine)
  Revocation is by certificate identity: a host connecting with a tenant certificate reconnects; revoke the tenant to cut it off
To restore access, issue a new certificate: dmg pool node-auth issue
```

Revocation is by identity, not by host:

- `--node client01` invalidates `node:client01` and evicts that
  machine's handles. A machine connected with a tenant certificate
  reconnects.
- `--tenant teamA` invalidates `tenant:teamA` and evicts **every
  handle on the pool**; clients holding other certificates reconnect.
- `--evict-all-handles` makes a node revocation evict pool-wide;
  `--no-evict` leaves existing handles alive (new connections with the
  revoked certificate are still refused).

To restore access, revoke first, then `issue` ([Reissuing a
certificate](#reissuing-a-certificate)). A revocation is dated
`transport_config.cert_max_clock_skew` ahead of the server clock; certificates
dated before it are refused. `Handles evicted: 0` on a node revocation
usually means a misspelled name — revoking an unknown identity succeeds.

Revocations are listed by `node-auth status`:

```console
$ dmg pool node-auth status tank
...
Revocations:
  node:client01  2026-08-13T17:22:05Z
```

A revocation is retained until every CA in the pool's bundle postdates
it — that is, until the CA it applied to has been rotated out.

## Certificate Lifetimes and Renewal

An expired certificate is refused at connect like a revoked one:

| Certificate | Default lifetime | Override |
|---|---|---|
| Pool CA | Until the DAOS CA expires (`gen_certificates.sh` mints that for 3 years) | `--validity` on `enable`, `add-ca`, `generate-ca` |
| Client (node/tenant) | Until the pool CA expires | `--validity` on `issue`, `generate-cert` |

`--validity` takes days, weeks, or years: `90d`, `26w`, `2y`. A
certificate never outlasts its signer: a pool CA lifetime past the DAOS
CA's expiry, or a client certificate's past the pool CA's, is refused.
With the defaults, nothing expires until the DAOS CA does, and there is no
renewal to schedule beyond the rotation the DAOS CA already requires.
A site that wants client certificates to expire on their own sets
`--validity` and takes on reissuing them before that date. When the
pool CA expires, every new connection to the pool fails while existing
handles keep working; rotate the CA before that date.

Where the dates are visible:

- `enable`, `add-ca`, `generate-ca`, `issue`, and `generate-cert` print
  `valid until` for what they minted.
- `dmg pool node-auth status` lists `Not After` for each CA and adds a
  `WARNING` line within 30 days of expiry; `--issued` does the same for
  the client certificates staged on the admin host.
- `daos_agent node-cert check <pool>` marks the `validity` line `WARN`
  within 30 days of the node certificate's expiry and adds a `pool CA`
  line within 30 days of any CA in the bundle.

Renewal:

- Client certificate: `issue --replace` (node); for a tenant, issue
  under a new name, deploy, then revoke the old name.
- Pool CA: [Rotating a Pool CA](#rotating-a-pool-ca), before its
  `Not After`.
- DAOS CA: outside this document; every pool CA signed by the old root
  must be rotated afterwards.

## Rotating a Pool CA

To rotate a pool's CA without interrupting clients:

1. `dmg pool node-auth add-ca tank` — install the new CA alongside the
   old one (`--cert` imports one from `generate-ca`). Both are now
   accepted, and `issue` signs with the new CA from here on. For a CA
   imported with `--cert`, whose key is kept elsewhere, `issue` refuses;
   issue there with `generate-cert`. A bundle holds at most three CAs.
2. Issue new client certificates and deploy them, replacing the old
   files. The old certificates keep working until step 4.
3. `dmg pool node-auth status tank` — note the old CA's fingerprint.
4. `dmg pool node-auth remove-ca tank --fingerprint <old_fp>` —
   certificates issued by the old CA are no longer accepted, and the
   old CA's key is deleted from the pool CA directory. `remove-ca`
   refuses to remove the last CA; use `disable` to turn node
   authentication off.

To back out before step 4, remove the new CA instead: its key is
deleted, every node already moved to it is refused with `-DER_BAD_CERT`
until it is issued a certificate from the old CA again, and `issue`
signs with the old CA, whose key is still in the pool CA directory.

## Disabling Node Authentication

```console
$ dmg pool node-auth disable tank
Node authentication disabled on tank (1 CA(s) removed)
```

The pool reverts to standard authentication immediately. Deployed
client certificates can be deleted at leisure: the server ignores a
valid one. Delete one that has expired, or connects to that pool fail
with `-DER_BAD_CERT` until it is removed.

## Configuration Reference

`daos_agent.yml`, under `credential_config`:

| Parameter | Default | Description |
|---|---|---|
| `node_cert_dir` | `/etc/daos/certs/node_certs/` | Directory searched for `<pool_uuid>.crt` / `<pool_uuid>.key`. Must be an absolute path, and not writable by group or others. |

`daos_control.yml`:

| Parameter | Default | Description |
|---|---|---|
| `ca_dir` | `/etc/daos/daosCA` | The DAOS CA directory written by `gen_certificates.sh`. dmg signs pool CAs with `private/daosCA.key` in it and keeps pool CA keys and issued certificates under `pools/` in it. Must be an absolute path. |

`daos_server.yml`, under `transport_config`:

| Parameter | Default | Description |
|---|---|---|
| `cert_max_clock_skew` | `5m` | Clock tolerance for proof-of-possession freshness and certificate NotBefore; revocations are dated this far ahead. Raise (e.g. `10m`) for deployments with poor clock synchronization. Values require a unit suffix. |

## Protecting the Pool CA Key

- It is never stored on DAOS servers. `enable`, `add-ca` and
  `generate-ca` each write one, mode 0400, in `pools/` in the DAOS CA
  directory; back it up with the DAOS CA key, or use `--output` to
  place it under your PKI's key store.
- Only `issue` and `generate-cert` need it. Revocation, status, and
  `disable` do not; `enable` and `add-ca` sign with the DAOS CA key.
- Anyone holding it can mint certificates for any node or tenant name.
  If it is compromised, rotate the CA ([Rotating a Pool
  CA](#rotating-a-pool-ca)); revocation cannot help, since the holder
  can mint fresh, postdated certificates.
- If it is lost, existing clients keep working but no new certificates
  can be issued: `add-ca` a fresh CA, reissue every client from it,
  then `remove-ca` the old one. Node authentication stays on
  throughout.

## Troubleshooting

For any connection failure, first run `daos_agent node-cert check
<pool>` on the affected client node.

Connection errors visible to the client:

| Error | Meaning | Check |
|---|---|---|
| `-DER_NO_NODE_CERT` | The pool requires a node certificate and this node presented none: none is deployed, or the agent predates the feature. | `node-cert check`; if the node was never issued a certificate, `issue` one and deploy it. |
| `-DER_NO_CERT` | The server could not load a certificate it needs: the agent's certificate in `client_cert_dir`, or its DAOS CA when transport security is disabled. Not specific to node authentication. | Paths and permissions under `transport_config`; the `daos_server` log names the file it could not load. |
| `-DER_BAD_CERT` | The agent or the server refused the certificate: wrong CA, wrong key type (ECDSA P-384 only), expired, revoked, machine-name mismatch, or unsafe file or directory permissions. | `node-cert check`; if it passes, check for a rotated CA or a revocation (`node-auth status`) and the server log. |
| `-DER_NO_PERM` (with valid ACLs) | Proof-of-possession invalid or stale. | Clock synchronization between client and servers; consider `transport_config.cert_max_clock_skew`. |
| `-DER_PROTO` | Client too old to present certificates, but the pool requires them. | Upgrade the client, or `disable` node authentication on the pool. |

Server-side rejection details are logged on the control plane
(`daos_server` log, `node cert rejected (pool=..., status=...)`) and
are not returned to unauthenticated clients.
