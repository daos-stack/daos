//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"os"
	"os/user"
	"path/filepath"
	"syscall"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/logging"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func TestSecurity_NodeCertLoader_Load(t *testing.T) {
	poolUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	nodeCN := PoolCertCNPrefixNode + testMachineName
	log, _ := logging.NewTestLogger(t.Name())

	for name, tc := range map[string]struct {
		setup  func(t *testing.T, dir string)
		expErr error
	}{
		"not deployed": {
			setup:  func(t *testing.T, dir string) {},
			expErr: ErrNodeCertNotDeployed,
		},
		"key missing": {
			setup: func(t *testing.T, dir string) {
				deployUsableNodeCert(t, dir, poolUUID)
				removeNodeKey(t, dir, poolUUID)
			},
			expErr: syscall.ENOENT,
		},
		"key mismatch": {
			setup: func(t *testing.T, dir string) {
				deployUsableNodeCert(t, dir, poolUUID)
				replaceNodeKey(t, dir, poolUUID, newCertFixture(t).leaf(t, nodeCN).KeyPEM)
			},
			expErr: ErrCertInvalid,
		},
		"dir writable by group": {
			setup: func(t *testing.T, dir string) {
				deployUsableNodeCert(t, dir, poolUUID)
				if err := os.Chmod(dir, 0770); err != nil {
					t.Fatal(err)
				}
			},
			expErr: errors.New("insecure permissions"),
		},
		"usable": {
			setup: func(t *testing.T, dir string) {
				deployUsableNodeCert(t, dir, poolUUID)
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()
			tc.setup(t, dir)

			nc, err := NewNodeCertLoader(dir).Load(log, poolUUID)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, nodeCN, nc.Cert.Subject.CommonName, "CN")
			if err := VerifyCertKey(nc.Key, nc.Cert); err != nil {
				t.Fatal(err)
			}
		})
	}
}

func TestSecurity_NodeCertLoader_Cache(t *testing.T) {
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	log, _ := logging.NewTestLogger(t.Name())
	poolUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	loader := NewNodeCertLoader(dir)
	deployUsableNodeCert(t, dir, poolUUID)

	first, err := loader.Load(log, poolUUID)
	if err != nil {
		t.Fatal(err)
	}
	second, err := loader.Load(log, poolUUID)
	if err != nil {
		t.Fatal(err)
	}
	if first != second {
		t.Fatal("unchanged files were reloaded")
	}

	removeNodeKey(t, dir, poolUUID)
	deployUsableNodeCert(t, dir, poolUUID)
	// Coarse-mtime filesystems would otherwise hide the rewrite.
	future := time.Now().Add(2 * time.Second)
	certPath, keyPath := NodeCertPaths(dir, poolUUID)
	for _, path := range []string{certPath, keyPath} {
		if err := os.Chtimes(path, future, future); err != nil {
			t.Fatal(err)
		}
	}

	third, err := loader.Load(log, poolUUID)
	if err != nil {
		t.Fatal(err)
	}
	if third == first {
		t.Fatal("rewritten files were served from the cache")
	}
}

func TestSecurity_NodeCertLoader_CertAndPoP(t *testing.T) {
	poolUUID := uuid.MustParse("12345678-1234-1234-1234-123456789abc")
	handleUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	log, _ := logging.NewTestLogger(t.Name())

	for name, tc := range map[string]struct {
		deploy  bool
		machine string
		expErr  error
	}{
		"not deployed":  {machine: testMachineName, expErr: ErrNodeCertNotDeployed},
		"wrong machine": {deploy: true, machine: "other", expErr: ErrCertInvalid},
		"usable":        {deploy: true, machine: testMachineName},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()
			if tc.deploy {
				deployUsableNodeCert(t, dir, poolUUID)
			}

			cert, pop, payload, err := NewNodeCertLoader(dir).CertAndPoP(log, poolUUID, handleUUID, tc.machine)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			if err := verifyPoP(cert.Cert.PublicKey, payload, pop); err != nil {
				t.Fatal(err)
			}
			parsed, err := parsePoPPayload(payload)
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, poolUUID, parsed.PoolID(), "pool UUID")
			test.AssertEqual(t, handleUUID, parsed.HandleID(), "handle UUID")
		})
	}
}

func TestSecurity_validateNodeCertForUse(t *testing.T) {
	poolUUID := uuid.MustParse("12345678-1234-1234-1234-123456789abc")
	now := time.Now()
	notBefore := now.Add(-time.Minute)
	notAfter := now.Add(time.Hour)

	for name, tc := range map[string]struct {
		cn        string
		notBefore time.Time
		notAfter  time.Time
		expErr    error
	}{
		"node matches":   {cn: PoolCertCNPrefixNode + testMachineName, notBefore: notBefore, notAfter: notAfter},
		"wrong machine":  {cn: PoolCertCNPrefixNode + "wronghost", notBefore: notBefore, notAfter: notAfter, expErr: ErrCertInvalid},
		"tenant":         {cn: PoolCertCNPrefixTenant + "team-a", notBefore: notBefore, notAfter: notAfter},
		"unknown prefix": {cn: "weird:thing", notBefore: notBefore, notAfter: notAfter, expErr: errors.New("must start with")},
		"expired":        {cn: PoolCertCNPrefixNode + testMachineName, notBefore: notBefore, notAfter: now.Add(-time.Minute), expErr: ErrCertInvalid},
		"not yet valid":  {cn: PoolCertCNPrefixNode + testMachineName, notBefore: now.Add(time.Hour), notAfter: notAfter},
	} {
		t.Run(name, func(t *testing.T) {
			cert := &x509.Certificate{
				Subject:   pkix.Name{CommonName: tc.cn},
				NotBefore: tc.notBefore,
				NotAfter:  tc.notAfter,
			}
			test.CmpErr(t, tc.expErr, validateNodeCertForUse(cert, poolUUID, testMachineName, now))
		})
	}
}

func TestSecurity_NodeCertPoolUUID(t *testing.T) {
	poolUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	rootPEM, rootKey := sectest.NewCA(t, "Test DAOS CA", nil, nil)
	root := sectest.ParseCert(t, rootPEM)
	poolCA, err := GeneratePoolCA(poolUUID, root, rootKey, 0)
	if err != nil {
		t.Fatal(err)
	}
	notBefore, notAfter := time.Now().Add(-time.Minute), time.Now().Add(time.Hour)
	issued, _ := sectest.NewLeaf(t, "node:client01", poolCA.Cert, poolCA.Key, notBefore, notAfter)
	other, _ := sectest.NewLeaf(t, "node:client01", root, rootKey, notBefore, notAfter)

	for name, tc := range map[string]struct {
		certPEM []byte
		expErr  error
	}{
		"issued by a pool CA": {certPEM: issued},
		"issued by another CA": {
			certPEM: other,
			expErr:  errors.New("is not a pool CA"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			got, err := NodeCertPoolUUID(sectest.ParseCert(t, tc.certPEM))
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}
			test.AssertEqual(t, poolUUID, got, "pool")
		})
	}
}

func TestSecurity_InstallNodeCert(t *testing.T) {
	poolUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	rootPEM, rootKey := sectest.NewCA(t, "Test DAOS CA", nil, nil)
	poolCA, err := GeneratePoolCA(poolUUID, sectest.ParseCert(t, rootPEM), rootKey, 0)
	if err != nil {
		t.Fatal(err)
	}
	certPEM, keyPEM := sectest.NewLeaf(t, "tenant:teamA", poolCA.Cert, poolCA.Key,
		time.Now().Add(-time.Minute), time.Now().Add(time.Hour))

	mkdir := func(mode os.FileMode) func(*testing.T, string) {
		return func(t *testing.T, dir string) {
			if err := os.Mkdir(dir, mode); err != nil {
				t.Fatal(err)
			}
			if err := os.Chmod(dir, mode); err != nil {
				t.Fatal(err)
			}
		}
	}

	for name, tc := range map[string]struct {
		setup      func(t *testing.T, dir string)
		expDirMode os.FileMode
		expSetgid  bool
		expErr     error
	}{
		"new directory": {
			expDirMode: 0700,
		},
		"directory others can read keeps its mode": {
			setup:      mkdir(0755),
			expDirMode: 0755,
		},
		"directory others can write loses the bit": {
			setup:      mkdir(0777),
			expDirMode: 0755,
		},
		"setgid directory keeps the bit": {
			setup:      mkdir(0775 | os.ModeSetgid),
			expDirMode: 0755,
			expSetgid:  true,
		},
		"deployed pair": {
			setup: func(t *testing.T, dir string) {
				mkdir(0700)(t, dir)
				certPath, keyPath := NodeCertPaths(dir, poolUUID)
				sectest.WriteCertFiles(t, certPath, keyPath, []byte("old"), []byte("old"))
			},
			expDirMode: 0700,
		},
		"directory is a link": {
			setup: func(t *testing.T, dir string) {
				if err := os.Symlink(filepath.Dir(dir), dir); err != nil {
					t.Fatal(err)
				}
			},
			expErr: errors.New("must be a directory, not a symbolic link"),
		},
		"directory is a file": {
			setup: func(t *testing.T, dir string) {
				if err := os.WriteFile(dir, nil, 0600); err != nil {
					t.Fatal(err)
				}
			},
			expErr: errors.New("is not a directory"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			parent, cleanup := test.CreateTestDir(t)
			defer cleanup()
			dir := filepath.Join(parent, "node_certs")
			if tc.setup != nil {
				tc.setup(t, dir)
			}

			test.CmpErr(t, tc.expErr, InstallNodeCert(dir, poolUUID, certPEM, keyPEM, -1, -1))
			if tc.expErr != nil {
				return
			}

			insp := InspectNodeCert(dir, poolUUID, "client01", time.Now(), 0)
			if err := insp.Err(); err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expDirMode, insp.Dir.Mode, "directory mode")
			info, err := os.Stat(dir)
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expSetgid, info.Mode()&os.ModeSetgid != 0, "setgid")
			test.AssertEqual(t, os.FileMode(0644), insp.Cert.Mode, "certificate mode")
			test.AssertEqual(t, MaxUserOnlyKeyPerm, insp.Key.Mode, "key mode")

			entries, err := os.ReadDir(dir)
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, 2, len(entries), "files in the directory")
		})
	}
}

func TestSecurity_DeployedNodeCertPools(t *testing.T) {
	poolA := uuid.MustParse("11111111-1111-1111-1111-111111111111")
	poolB := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")

	for name, tc := range map[string]struct {
		files    []string
		noDir    bool
		expPools []uuid.UUID
	}{
		"no directory": {
			noDir: true,
		},
		"empty": {},
		"two pools": {
			files:    []string{poolB.String() + ".crt", poolB.String() + ".key", poolA.String() + ".crt", poolA.String() + ".key"},
			expPools: []uuid.UUID{poolA, poolB},
		},
		"other files": {
			files:    []string{poolA.String() + ".crt", poolB.String() + ".key", "notes.crt", "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE.crt"},
			expPools: []uuid.UUID{poolA},
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			for _, f := range tc.files {
				if err := os.WriteFile(filepath.Join(dir, f), nil, 0600); err != nil {
					t.Fatal(err)
				}
			}
			if tc.noDir {
				dir = filepath.Join(dir, "nonexistent")
			}

			pools, err := DeployedNodeCertPools(dir)
			if err != nil {
				t.Fatal(err)
			}
			if diff := cmp.Diff(tc.expPools, pools); diff != "" {
				t.Fatalf("unexpected pools (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestSecurity_InspectNodeCert(t *testing.T) {
	poolUUID := uuid.MustParse("12345678-1234-1234-1234-123456789abc")
	nodeCN := PoolCertCNPrefixNode + testMachineName
	now := time.Now()
	me, err := user.Current()
	if err != nil {
		t.Fatal(err)
	}

	for name, tc := range map[string]struct {
		setup       func(t *testing.T, dir string)
		expDirErr   error
		expCertErr  error
		expKeyErr   error
		expKeyMode  os.FileMode
		expKeyOwner string
		expSuffix   string
		expBinding  error
		expValidity error
		expErr      error
	}{
		"missing dir": {
			setup: func(t *testing.T, dir string) {
				if err := os.RemoveAll(dir); err != nil {
					t.Fatal(err)
				}
			},
			expDirErr: syscall.ENOENT,
			expErr:    syscall.ENOENT,
		},
		"dir writable by group": {
			setup: func(t *testing.T, dir string) {
				if err := os.Chmod(dir, 0770); err != nil {
					t.Fatal(err)
				}
			},
			expDirErr: errors.New("insecure permissions"),
			expErr:    errors.New("insecure permissions"),
		},
		"not deployed": {
			setup:      func(t *testing.T, dir string) {},
			expCertErr: syscall.ENOENT,
			expErr:     syscall.ENOENT,
		},
		"usable": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(-time.Minute), now.Add(time.Hour))
			},
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   testMachineName,
		},
		"key readable by others": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(-time.Minute), now.Add(time.Hour))
				_, keyPath := NodeCertPaths(dir, poolUUID)
				if err := os.Chmod(keyPath, 0644); err != nil {
					t.Fatal(err)
				}
			},
			expKeyErr:   errors.New("insecure permissions"),
			expKeyMode:  0644,
			expKeyOwner: me.Username,
			expSuffix:   testMachineName,
			expErr:      errors.New("insecure permissions"),
		},
		"wrong key type": {
			setup: func(t *testing.T, dir string) {
				p256, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				certPath, keyPath := NodeCertPaths(dir, poolUUID)
				sectest.WriteCertFiles(t, certPath, keyPath, sectest.NewLeafForKey(t, nodeCN, p256, nil, nil), sectest.KeyPEM(t, p256))
			},
			expCertErr: ErrCertInvalid,
			expSuffix:  testMachineName,
			expErr:     ErrCertInvalid,
		},
		"key missing": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(-time.Minute), now.Add(time.Hour))
				removeNodeKey(t, dir, poolUUID)
			},
			expKeyErr: syscall.ENOENT,
			expSuffix: testMachineName,
			expErr:    syscall.ENOENT,
		},
		"key mismatch": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(-time.Minute), now.Add(time.Hour))
				replaceNodeKey(t, dir, poolUUID, newCertFixture(t).leaf(t, nodeCN).KeyPEM)
			},
			expKeyErr:   ErrCertInvalid,
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   testMachineName,
			expErr:      ErrCertInvalid,
		},
		"wrong machine": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, PoolCertCNPrefixNode+"otherhost", now.Add(-time.Minute), now.Add(time.Hour))
			},
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   "otherhost",
			expBinding:  ErrCertInvalid,
			expErr:      ErrCertInvalid,
		},
		"tenant": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, PoolCertCNPrefixTenant+"team-a", now.Add(-time.Minute), now.Add(time.Hour))
			},
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   "team-a",
		},
		"expired": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(-2*time.Hour), now.Add(-time.Hour))
			},
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   testMachineName,
			expValidity: ErrCertInvalid,
			expErr:      ErrCertInvalid,
		},
		"not yet valid": {
			setup: func(t *testing.T, dir string) {
				deployNodeCert(t, dir, poolUUID, nodeCN, now.Add(time.Hour), now.Add(2*time.Hour))
			},
			expKeyMode:  0400,
			expKeyOwner: me.Username,
			expSuffix:   testMachineName,
			expValidity: ErrCertNotYetValid,
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()
			tc.setup(t, dir)

			insp := InspectNodeCert(dir, poolUUID, testMachineName, now, DefaultCertMaxClockSkew)
			test.CmpErr(t, tc.expDirErr, insp.Dir.Err)
			test.CmpErr(t, tc.expCertErr, insp.Cert.Err)
			test.CmpErr(t, tc.expKeyErr, insp.Key.Err)
			test.AssertEqual(t, tc.expKeyMode, insp.Key.Mode, "key mode")
			test.AssertEqual(t, tc.expKeyOwner, insp.Key.Owner, "key owner")
			test.AssertEqual(t, tc.expSuffix, insp.Suffix, "CN suffix")
			test.CmpErr(t, tc.expBinding, insp.Binding)
			test.CmpErr(t, tc.expValidity, insp.Validity)
			test.CmpErr(t, tc.expErr, insp.Err())
		})
	}
}

func TestSecurity_InspectNodeCertPEM(t *testing.T) {
	f := newCertFixture(t)
	nodeCN := PoolCertCNPrefixNode + testMachineName
	now := time.Now()
	node := f.leaf(t, nodeCN)

	for name, tc := range map[string]struct {
		cert        *IssuedCert
		certPEM     []byte
		keyPEM      []byte
		expCertErr  error
		expKeyErr   error
		expBinding  error
		expValidity error
		expErr      error
	}{
		"usable": {
			cert: node,
		},
		"tenant": {
			cert: f.leaf(t, PoolCertCNPrefixTenant+"team-a"),
		},
		"not a certificate": {
			certPEM:    node.KeyPEM,
			keyPEM:     node.KeyPEM,
			expCertErr: errors.New("not CERTIFICATE"),
			expErr:     errors.New("not CERTIFICATE"),
		},
		"not a key": {
			certPEM:   node.CertPEM,
			keyPEM:    node.CertPEM,
			expKeyErr: errors.New("not a Private Key"),
			expErr:    errors.New("not a Private Key"),
		},
		"no key": {
			certPEM:   node.CertPEM,
			expKeyErr: errors.New("no PEM data"),
			expErr:    errors.New("no PEM data"),
		},
		"key mismatch": {
			certPEM:   node.CertPEM,
			keyPEM:    f.leaf(t, nodeCN).KeyPEM,
			expKeyErr: ErrCertInvalid,
			expErr:    ErrCertInvalid,
		},
		"wrong machine": {
			cert:       f.leaf(t, PoolCertCNPrefixNode+"otherhost"),
			expBinding: ErrCertInvalid,
			expErr:     ErrCertInvalid,
		},
		"expired": {
			cert:        f.issue(t, nodeCN, now.Add(-2*time.Hour), now.Add(-time.Hour)),
			expValidity: ErrCertInvalid,
			expErr:      ErrCertInvalid,
		},
		"not yet valid": {
			cert:        f.issue(t, nodeCN, now.Add(time.Hour), now.Add(2*time.Hour)),
			expValidity: ErrCertNotYetValid,
		},
	} {
		t.Run(name, func(t *testing.T) {
			certPEM, keyPEM := tc.certPEM, tc.keyPEM
			if tc.cert != nil {
				certPEM, keyPEM = tc.cert.CertPEM, tc.cert.KeyPEM
			}

			insp := InspectNodeCertPEM(certPEM, keyPEM, testMachineName, now, 0)
			test.CmpErr(t, tc.expCertErr, insp.Cert.Err)
			test.CmpErr(t, tc.expKeyErr, insp.Key.Err)
			test.CmpErr(t, tc.expBinding, insp.Binding)
			test.CmpErr(t, tc.expValidity, insp.Validity)
			test.CmpErr(t, tc.expErr, insp.Err())
		})
	}
}
