//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"crypto"
	"crypto/x509"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/google/uuid"
	"github.com/pkg/errors"

	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func TestDmg_validityFlag(t *testing.T) {
	invalid := errors.New("invalid lifetime")

	for name, tc := range map[string]struct {
		in     string
		expDur time.Duration
		expErr error
	}{
		"days": {
			in:     "90d",
			expDur: 90 * 24 * time.Hour,
		},
		"weeks": {
			in:     "26w",
			expDur: 26 * 7 * 24 * time.Hour,
		},
		"years": {
			in:     "2y",
			expDur: 2 * 365 * 24 * time.Hour,
		},
		"no unit": {
			in:     "90",
			expErr: invalid,
		},
		"bad unit": {
			in:     "90h",
			expErr: invalid,
		},
		"zero": {
			in:     "0d",
			expErr: invalid,
		},
		"negative": {
			in:     "-1d",
			expErr: invalid,
		},
		"empty": {
			in:     "",
			expErr: invalid,
		},
		"not a num": {
			in:     "xd",
			expErr: invalid,
		},
	} {
		t.Run(name, func(t *testing.T) {
			var f validityFlag
			err := f.UnmarshalFlag(tc.in)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expDur, f.Duration, "duration")
		})
	}
}

func writeDAOSCADir(t *testing.T, caDir string) (certPath, keyPath string) {
	t.Helper()

	certPath, keyPath = security.DAOSCAPaths(caDir)
	for _, p := range []string{certPath, keyPath} {
		if err := os.MkdirAll(filepath.Dir(p), 0700); err != nil {
			t.Fatal(err)
		}
	}
	caPEM, caKey := sectest.NewCA(t, "Test CA", nil, nil)
	sectest.WriteCertFiles(t, certPath, keyPath, caPEM, sectest.KeyPEM(t, caKey))
	return certPath, keyPath
}

func TestDmg_PoolNodeAuthEnable_StagedKeyPair(t *testing.T) {
	poolUUID := test.MockUUID()
	caResp := &mgmtpb.PoolGetCAResp{PoolUuid: poolUUID}
	addErr := errors.New("evicting existing handles failed")

	for name, tc := range map[string]struct {
		noCAKey   bool
		addCA     *control.UnaryResponse
		afterFail *control.UnaryResponse
		expFinal  bool
		expStaged bool
		expErr    error
	}{
		"installed": {
			addCA:    control.MockMSResponse("h", nil, &mgmtpb.PoolAddCAResp{PoolUuid: poolUUID}),
			expFinal: true,
		},
		"no DAOS CA key": {
			noCAKey: true,
			expErr:  errors.New("loading the DAOS CA from the DAOS CA directory"),
		},
		"install failed, CA absent": {
			addCA:     control.MockMSResponse("h", addErr, nil),
			afterFail: control.MockMSResponse("h", nil, caResp),
			expErr:    addErr,
		},
		"install failed, state unknown": {
			addCA:     control.MockMSResponse("h", addErr, nil),
			afterFail: control.MockMSResponse("h", errors.New("ms unreachable"), nil),
			expStaged: true,
			expErr:    errors.New("install state unknown"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			caCertPath, caKeyPath := writeDAOSCADir(t, dir)
			if tc.noCAKey {
				if err := os.Remove(caKeyPath); err != nil {
					t.Fatal(err)
				}
			}
			responses := []*control.UnaryResponse{
				control.MockMSResponse("h", nil, caResp),
				control.MockMSResponse("h", nil, caResp),
				tc.addCA,
			}
			if tc.afterFail != nil {
				responses = append(responses, tc.afterFail)
			}
			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{UnaryResponseSet: responses})

			cmd := new(poolNodeAuthEnableCmd)
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cfg := control.DefaultConfig()
			cfg.TransportConfig.CARootPath = caCertPath
			cfg.CADir = dir
			cmd.setConfig(cfg)
			if err := cmd.Args.Pool.UnmarshalFlag(poolUUID); err != nil {
				t.Fatal(err)
			}

			test.CmpErr(t, tc.expErr, cmd.Execute(nil))

			keys, err := security.PoolCAKeyPaths(security.PoolCADir(dir), uuid.MustParse(poolUUID))
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expFinal, len(keys) == 1, "key in place")
			staged, err := filepath.Glob(filepath.Join(security.PoolCADir(dir), "*"+stagedSuffix))
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expStaged, len(staged) == 2, "staged key pair")
		})
	}
}

func TestDmg_PoolNodeAuthGenerateCA_SigningHost(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	poolUUID := uuid.MustParse(test.MockUUID())
	writeDAOSCADir(t, dir)
	cfgPath := filepath.Join(dir, "daos_control.yml")
	if err := os.WriteFile(cfgPath, []byte("ca_dir: "+dir+"\n"), 0600); err != nil {
		t.Fatal(err)
	}

	var opts cliOptions
	args := []string{"--config-path", cfgPath, "pool", "node-auth", "generate-ca", poolUUID.String()}
	if err := parseOpts(args, &opts, control.DefaultMockInvoker(log), log); err != nil {
		t.Fatal(err)
	}

	keys, err := security.PoolCAKeyPaths(security.PoolCADir(dir), poolUUID)
	if err != nil {
		t.Fatal(err)
	}
	test.AssertEqual(t, 1, len(keys), "CA keys")
}

func TestDmg_PoolNodeAuthAddCA_KeyPairs(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	poolUUID := uuid.MustParse(test.MockUUID())
	caCertPath, caKeyPath := writeDAOSCADir(t, dir)
	rootCert, rootKey, err := security.LoadCertAndKey(caCertPath, caKeyPath)
	if err != nil {
		t.Fatal(err)
	}
	firstCA, err := security.GeneratePoolCA(poolUUID, rootCert, rootKey, 0)
	if err != nil {
		t.Fatal(err)
	}
	poolCADir := security.PoolCADir(dir)
	firstCertPath, firstKeyPath := security.PoolCAPaths(poolCADir, poolUUID, security.CertFingerprint(firstCA.Cert))
	if err := writePoolCA(firstCertPath, firstKeyPath, firstCA); err != nil {
		t.Fatal(err)
	}

	caResp := &mgmtpb.PoolGetCAResp{PoolUuid: poolUUID.String(), CaBundle: firstCA.CertPEM}
	mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
		UnaryResponseSet: []*control.UnaryResponse{
			control.MockMSResponse("h", nil, caResp),
			control.MockMSResponse("h", nil, caResp),
			control.MockMSResponse("h", nil, &mgmtpb.PoolAddCAResp{PoolUuid: poolUUID.String()}),
		},
	})

	cmd := new(poolNodeAuthAddCACmd)
	cmd.setInvoker(mi)
	cmd.SetLog(log)
	cfg := control.DefaultConfig()
	cfg.TransportConfig.CARootPath = caCertPath
	cfg.CADir = dir
	cmd.setConfig(cfg)
	if err := cmd.Args.Pool.UnmarshalFlag(poolUUID.String()); err != nil {
		t.Fatal(err)
	}

	if err := cmd.Execute(nil); err != nil {
		t.Fatal(err)
	}

	keys, err := security.PoolCAKeyPaths(poolCADir, poolUUID)
	if err != nil {
		t.Fatal(err)
	}
	test.AssertEqual(t, 2, len(keys), "CA keys")
	cert, key, err := security.LoadCertAndKey(firstCertPath, firstKeyPath)
	if err != nil {
		t.Fatal(err)
	}
	test.AssertTrue(t, cert.Equal(firstCA.Cert), "first CA's certificate")
	if err := security.VerifyCertKey(key, cert); err != nil {
		t.Fatal(err)
	}
}

func TestDmg_PoolNodeAuthRemoveCA_Key(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())
	removed := control.MockMSResponse("h", nil, &mgmtpb.PoolRemoveCAResp{PoolUuid: poolUUID.String(), CertsRemoved: 1})

	for name, tc := range map[string]struct {
		keyElsewhere bool
		resp         *control.UnaryResponse
		expKey       bool
		expErr       error
	}{
		"key on this host": {
			resp: removed,
		},
		"key kept elsewhere": {
			keyElsewhere: true,
			resp:         removed,
		},
		"removal fails": {
			resp:   control.MockMSResponse("h", errors.New("removing the last CA"), nil),
			expKey: true,
			expErr: errors.New("removing the last CA"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			caPEM, caKey := sectest.NewCA(t, "Pool CA", nil, nil)
			fingerprint := security.CertFingerprint(sectest.ParseCert(t, caPEM))
			cfg := control.DefaultConfig()
			cfg.CADir = dir
			certPath, keyPath := security.PoolCAPaths(security.PoolCADir(dir), poolUUID, fingerprint)
			if !tc.keyElsewhere {
				if err := os.MkdirAll(filepath.Dir(keyPath), 0700); err != nil {
					t.Fatal(err)
				}
				sectest.WriteCertFiles(t, certPath, keyPath, caPEM, sectest.KeyPEM(t, caKey))
			}

			cmd := &poolNodeAuthRemoveCACmd{Fingerprint: fingerprint}
			cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponseSet: []*control.UnaryResponse{tc.resp},
			}))
			cmd.SetLog(log)
			cmd.setConfig(cfg)
			if err := cmd.Args.Pool.UnmarshalFlag(poolUUID.String()); err != nil {
				t.Fatal(err)
			}

			test.CmpErr(t, tc.expErr, cmd.Execute(nil))

			_, keyErr := os.Stat(keyPath)
			test.AssertEqual(t, tc.expKey, keyErr == nil, "key")
			_, certErr := os.Stat(certPath)
			test.AssertEqual(t, !tc.keyElsewhere, certErr == nil, "certificate")
		})
	}
}

func TestDmg_poolCAFlags_load(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())

	for name, tc := range map[string]struct {
		keys      []string
		installed []string
		offline   bool
		keyFlag   string
		certFlag  string
		expCA     string
		expErr    error
	}{
		"not enabled": {
			keys:   []string{"first"},
			expErr: errors.New("not enabled"),
		},
		"only CA": {
			keys:      []string{"first"},
			installed: []string{"first"},
			expCA:     "first",
		},
		"CA added": {
			keys:      []string{"first", "second"},
			installed: []string{"first", "second"},
			expCA:     "second",
		},
		"added CA removed again": {
			keys:      []string{"first", "second"},
			installed: []string{"first"},
			expCA:     "first",
		},
		"first CA removed": {
			keys:      []string{"first", "second"},
			installed: []string{"second"},
			expCA:     "second",
		},
		"added CA's key kept elsewhere": {
			keys:      []string{"first"},
			installed: []string{"first", "second"},
			expErr:    errors.New("newest CA"),
		},
		"only CA's key kept elsewhere": {
			keys:      []string{"first"},
			installed: []string{"second"},
			expErr:    errors.New("newest CA"),
		},
		"key given": {
			keys:      []string{"first", "second"},
			installed: []string{"first", "second"},
			keyFlag:   "first",
			expCA:     "first",
		},
		"certificate given without its key": {
			keys:      []string{"first"},
			installed: []string{"first"},
			certFlag:  "first",
			expErr:    errors.New("--pool-ca-cert needs --pool-ca-key"),
		},
		"offline, no key": {
			offline: true,
			expErr:  errors.New("no CA key for pool"),
		},
		"offline, one key": {
			keys:    []string{"first"},
			offline: true,
			expCA:   "first",
		},
		"offline, two keys": {
			keys:    []string{"first", "second"},
			offline: true,
			expErr:  errors.New("2 CA keys for pool"),
		},
		"offline, key given": {
			keys:    []string{"first", "second"},
			offline: true,
			keyFlag: "second",
			expCA:   "second",
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			caCertPath, caKeyPath := sectest.WriteCAFiles(t, dir)
			rootCert, rootKey, err := security.LoadCertAndKey(caCertPath, caKeyPath)
			if err != nil {
				t.Fatal(err)
			}
			cfg := control.DefaultConfig()
			cfg.CADir = dir
			poolCADir := security.PoolCADir(dir)

			cas := make(map[string]*security.IssuedCert)
			for _, ca := range []string{"first", "second"} {
				if cas[ca], err = security.GeneratePoolCA(poolUUID, rootCert, rootKey, 0); err != nil {
					t.Fatal(err)
				}
			}
			for _, ca := range tc.keys {
				certPath, keyPath := security.PoolCAPaths(poolCADir, poolUUID, security.CertFingerprint(cas[ca].Cert))
				if err := writePoolCA(certPath, keyPath, cas[ca]); err != nil {
					t.Fatal(err)
				}
			}

			var flags poolCAFlags
			if tc.keyFlag != "" {
				_, flags.CAKey = security.PoolCAPaths(poolCADir, poolUUID, security.CertFingerprint(cas[tc.keyFlag].Cert))
			}
			if tc.certFlag != "" {
				flags.CACert, _ = security.PoolCAPaths(poolCADir, poolUUID, security.CertFingerprint(cas[tc.certFlag].Cert))
			}
			find := onlyPoolCA(poolUUID)
			if !tc.offline {
				state := &control.PoolNodeAuthState{PoolUUID: poolUUID}
				for _, ca := range tc.installed {
					state.CAs = append(state.CAs, security.CABundleEntry{
						Cert:        cas[ca].Cert,
						Fingerprint: security.CertFingerprint(cas[ca].Cert),
					})
				}
				find = installedPoolCA(state)
			}

			cert, key, err := flags.load(cfg, find)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}
			test.AssertTrue(t, cert.Equal(cas[tc.expCA].Cert), "signing CA")
			if err := security.VerifyCertKey(key, cert); err != nil {
				t.Fatal(err)
			}
		})
	}
}

func TestDmg_PoolNodeAuthIssue_stagedNodeCerts(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())
	caPEM, caKey := sectest.NewCA(t, "Pool CA", nil, nil)
	caCert := sectest.ParseCert(t, caPEM)
	otherPEM, otherKey := sectest.NewCA(t, "Other Pool CA", nil, nil)
	cn := security.PoolCertCNPrefixNode + "client01"
	leaf := func(parent *x509.Certificate, parentKey crypto.Signer) []byte {
		certPEM, _ := sectest.NewLeaf(t, cn, parent, parentKey, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
		return certPEM
	}

	for name, tc := range map[string]struct {
		certPEM    []byte
		watermarks security.CertWatermarks
		expStaged  []string
	}{
		"nothing staged": {},
		"from the signing CA": {
			certPEM:   leaf(caCert, caKey),
			expStaged: []string{"client01"},
		},
		"from the signing CA, revoked": {
			certPEM:    leaf(caCert, caKey),
			watermarks: security.CertWatermarks{cn: time.Now()},
		},
		"from another CA": {
			certPEM: leaf(sectest.ParseCert(t, otherPEM), otherKey),
		},
		"unreadable": {
			certPEM:   []byte("not a certificate"),
			expStaged: []string{"client01"},
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			if tc.certPEM != nil {
				certPath, keyPath := security.NodeCertPaths(filepath.Join(dir, "client01"), poolUUID)
				if err := os.MkdirAll(filepath.Dir(certPath), 0700); err != nil {
					t.Fatal(err)
				}
				sectest.WriteCertFiles(t, certPath, keyPath, tc.certPEM, nil)
			}
			cmd := &poolNodeAuthIssueCmd{Output: dir}

			staged := cmd.stagedNodeCerts([]string{"client01", "client02"}, poolUUID, tc.watermarks, caCert)
			if diff := cmp.Diff(tc.expStaged, staged); diff != "" {
				t.Fatalf("unexpected staged certificates (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestDmg_PoolNodeAuthGenerateCert_NodeHostlist(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	caPEM, caKey := sectest.NewCA(t, "Pool CA", nil, nil)
	caCertPath, caKeyPath := security.PoolCAPaths(dir, poolUUID, security.CertFingerprint(sectest.ParseCert(t, caPEM)))
	sectest.WriteCertFiles(t, caCertPath, caKeyPath, caPEM, sectest.KeyPEM(t, caKey))

	for name, tc := range map[string]struct {
		args    string
		expDirs []string
		expErr  error
	}{
		"single": {
			args:    "--node client01",
			expDirs: []string{"client01"},
		},
		"range": {
			args:    "--node client[01-03]",
			expDirs: []string{"client01", "client02", "client03"},
		},
		"mixed flags": {
			args:    "--node client[01-02] --node login --node gpu[7,9]",
			expDirs: []string{"client01", "client02", "gpu7", "gpu9", "login"},
		},
		"overlapping flags": {
			args:    "--node client[01-02] --node client01",
			expDirs: []string{"client01", "client02"},
		},
		"invalid name": {
			args:   "--node client[01-02]/x",
			expErr: errors.New("disallowed character"),
		},
		"dotted name": {
			args:   "--node client[1-2].example.com",
			expErr: errors.New("short host name"),
		},
		"unterminated range": {
			args:   "--node client[01-03",
			expErr: errors.New("client[01-03"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			out, cleanup := test.CreateTestDir(t)
			defer cleanup()

			cmd := strings.Join([]string{"pool", "node-auth", "generate-cert", poolUUID.String(),
				"--pool-ca-key", caKeyPath, "--output", out, tc.args}, " ")
			test.CmpErr(t, tc.expErr, runCmd(t, cmd, log, control.NewMockInvoker(log, nil)))
			if tc.expErr != nil {
				return
			}

			entries, err := os.ReadDir(out)
			if err != nil {
				t.Fatal(err)
			}
			var gotDirs []string
			for _, e := range entries {
				gotDirs = append(gotDirs, e.Name())
			}
			if diff := cmp.Diff(tc.expDirs, gotDirs); diff != "" {
				t.Fatalf("unexpected staged names (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func stageNodeCert(t *testing.T, dir, name string, poolUUID uuid.UUID, ca *x509.Certificate, caKey crypto.Signer, notAfter time.Time) {
	t.Helper()

	certPEM, keyPEM := sectest.NewLeaf(t, security.PoolCertCNPrefixNode+name, ca, caKey, time.Now().Add(-time.Hour), notAfter)
	certPath, keyPath := security.NodeCertPaths(filepath.Join(dir, name), poolUUID)
	if err := os.MkdirAll(filepath.Dir(certPath), 0700); err != nil {
		t.Fatal(err)
	}
	sectest.WriteCertFiles(t, certPath, keyPath, certPEM, keyPEM)
}

func runPoolNodeAuthStatus(t *testing.T, log *logging.LeveledLogger, poolUUID uuid.UUID, caBundle []byte, args string) error {
	t.Helper()

	mi := &bridgeConnInvoker{
		MockInvoker: *control.DefaultMockInvoker(log),
		t:           t,
		conn:        newTestConn(t),
		caBundle:    caBundle,
	}
	return runCmd(t, "pool node-auth status "+poolUUID.String()+" "+args, log, mi)
}

func TestDmg_PoolNodeAuthStatus_Issued(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())
	caPEM, caKey := sectest.NewCA(t, "Pool CA", nil, nil)
	ca := sectest.ParseCert(t, caPEM)
	now := time.Now()
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	staged := filepath.Join(dir, "staged")
	stageNodeCert(t, staged, "client01", poolUUID, ca, caKey, now.Add(300*24*time.Hour))
	stageNodeCert(t, staged, "client02", poolUUID, ca, caKey, now.Add(10*24*time.Hour))
	notAfterSoon := now.Add(10 * 24 * time.Hour).UTC().Truncate(time.Second).Format(time.RFC3339)
	empty := filepath.Join(dir, "empty")
	noCert := filepath.Join(dir, "no_cert")
	for _, d := range []string{empty, filepath.Join(noCert, "client09")} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}

	for name, tc := range map[string]struct {
		caBundle  []byte
		args      string
		expOut    []string
		expAbsent []string
		expErr    error
	}{
		"issued": {
			args: "--issued --output " + staged,
			expOut: []string{
				"Issued certificates: 2",
				"node:client01  ",
				"node:client02  " + notAfterSoon,
				"WARNING: node:client02 expires in 9 day(s)",
			},
			expAbsent: []string{"node:client01 expire"},
		},
		"enabled, nothing staged": {
			caBundle: caPEM,
			args:     "--issued --output " + empty,
			expOut:   []string{"Node authentication: enabled", "Issued certificates: 0"},
		},
		"enabled, nothing issued on this host": {
			caBundle: caPEM,
			args:     "--issued",
			expOut:   []string{"Node authentication: enabled", "Issued certificates: 0"},
		},
		"without --issued": {
			args:      "--output " + staged,
			expAbsent: []string{"Issued certificates"},
		},
		"missing directory": {
			args:   "--issued --output " + filepath.Join(dir, "missing"),
			expErr: errors.New("reading staged certificate directory"),
		},
		"subdirectory without cert": {
			args:   "--issued --output " + noCert,
			expErr: errors.New("loading staged certificate for client09"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			err := runPoolNodeAuthStatus(t, log, poolUUID, tc.caBundle, tc.args)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			test.AssertStringContains(t, buf.String(), tc.expOut...)
			for _, exp := range tc.expAbsent {
				test.AssertFalse(t, strings.Contains(buf.String(), exp), "unexpected "+exp)
			}
		})
	}
}

func TestDmg_PoolNodeAuthStatus_IssuedJSON(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	poolUUID := uuid.MustParse(test.MockUUID())
	caPEM, caKey := sectest.NewCA(t, "Pool CA", nil, nil)
	ca := sectest.ParseCert(t, caPEM)
	notAfter := time.Now().Add(10 * 24 * time.Hour)
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()
	stageNodeCert(t, dir, "client01", poolUUID, ca, caKey, notAfter)

	var err error
	out := captureStdout(t, func() {
		err = runPoolNodeAuthStatus(t, log, poolUUID, nil, "--json --issued --output "+dir)
	})
	if err != nil {
		t.Fatal(err)
	}

	var resp struct {
		Response struct {
			Issued []issuedCertInfo `json:"issued"`
		} `json:"response"`
	}
	if err := json.Unmarshal([]byte(out), &resp); err != nil {
		t.Fatalf("%s: %s", err, out)
	}
	expIssued := []issuedCertInfo{{
		CN:       security.PoolCertCNPrefixNode + "client01",
		NotAfter: notAfter.UTC().Truncate(time.Second).Format(time.RFC3339),
		Warning:  "node:client01 expires in 9 day(s), on " + notAfter.UTC().Format("2006-01-02"),
	}}
	if diff := cmp.Diff(expIssued, resp.Response.Issued, cmpopts.EquateEmpty()); diff != "" {
		t.Fatalf("unexpected issued certs (-want, +got):\n%s\n", diff)
	}
}
