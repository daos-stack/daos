# Design: Certificate Generation

## 1. Summary

The `daos_cert` tool will be a maintainable replacement for the existing certificate-generation
script, which was never intended for production usage. This tool will enable customizable
CA and certificate lifetimes, modern key-generation algorithms, and using an organization's
internal CA rather than a self-signed DAOS CA.

As part of developing this tool, a Go API will be made available to third-party tools that need
to generate valid DAOS certificates.

## 2. Background

Early in DAOS development, we predicted that real-life administrators and deployments
would have an existing certificate-management infrastructure to generate and manage their DAOS
component certificates. The `gen_certificates.sh` script was provided as an example to indicate
the certificate requirements, and for use in testing DAOS, but was never intended for use in
production. In practice, many customer deployments have used the script to create their DAOS
certificates. The rigidity of the script has caused complaints over matters like the lifetime
of the certificates and the mandatory use of a self-signed certificate authority (CA).

Additionally, the script produces only RSA certificates. As we begin to implement post-quantum
cryptography (PQC) support, other keypair-generation algorithms are needed.

## 3. Scope (Goals and Non-Goals)

The certificate generation tool will replace the `gen_certificates.sh` script and extend its
functionality.

### 3.1. Goals

- The tool must be able to generate a self-signed DAOS certificate authority (CA).
- The tool must be able to generate any or all DAOS component certificates, signed by any CA that
  the caller has keys for. If the administrator has a CA used for other internal certificates, they
  can reuse that CA to sign their DAOS component certificates. A DAOS CA is not required in this case.
- All DAOS component certificates must be signed by the same CA.
- The tool must support common key generation algorithms valid for TLS 1.2 and 1.3: RSA, ECDSA,
  Ed25519, and ML-DSA.
- The tool must select sane defaults for key generation parameters and certificate duration.
- The user must be able to specify the lifetime of the certificates.
- An underlying native Go API must be available to allow integration with external tools.
- The command line tool must be able to run on an air-gapped system.

### 3.2. Non-Goals

- The tool is not intended to provide a complete certificate management solution for DAOS.
- The tool does not change anything about the DAOS use of certificates in its design.

## 4. Design

### 4.1. Native Go API

The native Go API will be provided in a sub-package of the DAOS `control` package, `lib/certificate`.

#### 4.1.1. Types and Constants

##### 4.1.1.1. KeyType

This type provides a way to indicate different keypair-generation algorithms.

- `KeyTypeUnknown`
- `KeyTypeRSA`
- `KeyTypeECDSA`
- `KeyTypeED25519`
- `KeyTypeMLDSA`

##### 4.1.1.2. ComponentType

This type provides a set of valid DAOS components that the API can generate certificates for.

- `ComponentTypeServer` - "server"
- `ComponentTypeAgent` - "agent"
- `ComponentTypeAdmin` - "admin"

##### 4.1.1.3. KeyParams

This is an interface that indicates details about the desired key to be generated.

```go
type KeyParams interface {
    Type() KeyType
    Params() any
}
```

There is a structure adhering to this interface for each key type:

- `RSAKeyParams` - `Params()` returns an integer indicating bit size. If unset, use 3072.
- `ECDSAKeyParams` - `Params()` returns the `elliptic.Curve` to use. If unset, use P384.
- `ED25519KeyParams` - No parameters allowed. Should only have the key type.
- `MLDSAKeyParams` - `Params()` returns the `mldsa.Param` to use. If unset, use ML-DSA-87.

#### 4.1.2. Generate a self-signed CA

- `func GenerateSelfSignedCA(params KeyParams, duration time.Duration) (*x509.Certificate, crypto.PrivateKey, error)`

This function generates a self-signed CA that can be used to sign other DAOS certificates. It returns
the certificate and private key.

#### 4.1.3. Generate a component certificate

- `func GenerateComponentCertificate(params KeyParams, comp ComponentType, duration time.Duration, parentCert *x509.Certificate, parentKey crypto.PrivateKey) (*x509.Certificate, crypto.PrivateKey, error)`

This function generates a given component certificate. A parent (CA) certificate and key must be passed
in to sign the component certificate.

#### 4.1.4. Output in PEM format

- `func WritePEMCertificate(out io.Writer, cert *x509.Certificate) error`

This function writes the certificate to a given output in PEM format. It uses the same default
certificate permissions expected by the DAOS `security` package.

- `func WritePEMPrivateKey(out io.Writer, key crypto.PrivateKey) error`

This function writes the certificate to a given output in PEM format. It uses the same default
private key permissions expected by the DAOS `security` package.

### 4.2. `daos_cert` command-line tool

`daos_cert` is a standalone binary written in Go.

#### 4.2.1. Generate a self-signed CA

Command: `daos_cert ca generate --type (rsa|ecdsa|ed25519|mldsa) [--lifetime <duration>] [--out-dir <path>]`

- `--type`: Type of certificate to generate.
- `--lifetime`: Optional, format years or months as "3y", "6m", etc. Default is 3 years. Minimum 1 day.
- `--out-dir`: Optional. Output directory for the files. Default is the working directory.

#### 4.2.2. Generate a DAOS component certificate

Command: `daos_cert cert generate --type (rsa|ecdsa|ed25519|mldsa) --ca-cert <path> --ca-key <path> [--component (server|agent|admin)] [--lifetime <duration>] [--out-dir <path>]`

- `--type`: Type of certificate to generate.
- `--ca-cert`: Path to public X509 certificate of CA that will sign the component certificate.
- `--ca-key`: Path to private key of the CA that will sign the component certificate.
- `--component`: Optional. If not set, generate all.
- `--lifetime`: Optional, format time as "3y", "6m", etc. Default is 3 years. Minimum 1 day.
- `--out-dir`: Optional. Output directory for the files. Default is the working directory.

#### 4.2.3. One-step CA and component certificate generation

Some users may prefer to do a one-step generation similar to the old `gen_certificates.sh` script.
This command generates the self-signed CA and all of the component certificates.

Command: `daos_cert generate [--type (rsa|ecdsa|ed25519|mldsa)] [--lifetime <duration>] [--out-dir <path>]`

- `--type`: Optional. Type of certificate to generate. If unset, choose RSA by default.
- `--lifetime`: Optional, format time as "3y", "6m", etc. Defaults are used for self-signed CA and components.
- `--out-dir`: Optional. Output directory for the files. Default is the working directory.

## 5. Implementation Phases

### 5.1. Go API

The first phase is to implement a native Go API for the basic functions. This will be used
directly by the tool.

### 5.2. `daos_cert` CLI tool

The second phase is to create the executable and ensure it is correctly packaged with DAOS.

## 6. Compatibility

RSA certificates must be compatible with what is generated by the `gen_certificates.sh` script.
Otherwise there are no interoperability concerns, as DAOS core support for other key generation
algorithms is new.

## 7. External Interfaces

A Go API and a CLI binary will be provided. See section 4 for design details.

## 8. Testing and Validation

### 8.1. Unit testing

All Go APIs will be thoroughly unit tested for error handling and output validity.

Internals of the CLI commands will also be unit tested in Go for input handling.

Unit tests will be written by the developers.

### 8.2. Functional testing

Each functional test should consist of running the tool with various inputs, then (if valid)
setting up an instance of DAOS using those certificates and exercising basic functionality, e.g.:

- Start `daos_server` and `daos_agent` on multiple nodes.
- `dmg storage format` and `dmg system query` - Ensure `dmg` can communicate with the server and that
  all servers joined.
- Create a pool.
- Create a container: `daos cont create ...` - Ensure `daos_agent` can communicate with server.

Test cases include:
- Try all functions with invalid key type, invalid lifetime, invalid output path.
- One step generation with all defaults.
- One step generation with duration set. (Check the resulting certificates for their NotAfter date.)
- One step generation with each key type.
- Individual CA and component generation for each key type.
- Create with different durations for the CA and each individual component.
- Try different `--out-dir` locations.
- Create component certificates with a non-CA `--ca-cert` or `--ca-key`. Fails.

### 8.2. CI integration

The tool needs to be integrated into the automated CI workflow to generate certificates for
existing functional tests.

## 9. Risks, Mitigation, and Future Work

The primary risk is confusion for users unsure which options to choose.
To minimize disruption for existing users, defaults remain similar to those in the original script.

Inline help will be brief but clear to guide users toward the simplest option if they don't know
what they want to do. A `man` page will also be provided for packaging with the tool to provide
guidance. The online Admin Guide will be updated to provide detailed options for certificate
generation and deployment.

There are no plans for future work.
