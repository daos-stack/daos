//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"bytes"
	"crypto"
	"crypto/x509"
	"encoding/pem"
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/pkg/errors"
	"gopkg.in/yaml.v2"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/fault"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func InsecureTC() *TransportConfig {
	return &TransportConfig{
		AllowInsecure: true,
	}
}

func BadTC() *TransportConfig {
	return &TransportConfig{
		AllowInsecure: false,
		CertificateConfig: CertificateConfig{
			CARootPath:      "testdata/certs/daosCA.crt",
			CertificatePath: "testdata/certs/bad.crt",
			PrivateKeyPath:  "testdata/certs/bad.key",
		},
	}
}

func ServerTC() *TransportConfig {
	return &TransportConfig{
		AllowInsecure: false,
		CertificateConfig: CertificateConfig{
			CARootPath:      "testdata/certs/daosCA.crt",
			CertificatePath: "testdata/certs/server.crt",
			PrivateKeyPath:  "testdata/certs/server.key",
			maxKeyPerms:     MaxUserOnlyKeyPerm,
		},
	}
}

func AgentTC() *TransportConfig {
	return &TransportConfig{
		AllowInsecure: false,
		CertificateConfig: CertificateConfig{
			CARootPath:      "testdata/certs/daosCA.crt",
			CertificatePath: "testdata/certs/agent.crt",
			PrivateKeyPath:  "testdata/certs/agent.key",
			maxKeyPerms:     MaxUserOnlyKeyPerm,
		},
	}
}

func SetupTCFilePerms(t *testing.T, conf *TransportConfig) {
	if err := os.Chmod(conf.CARootPath, MaxCertPerm); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(conf.CertificatePath, MaxCertPerm); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(conf.PrivateKeyPath, MaxUserOnlyKeyPerm); err != nil {
		t.Fatal(err)
	}
}

func getCert(t *testing.T, path string) *x509.Certificate {
	buf, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}

	block, _ := pem.Decode(buf)
	if block == nil {
		t.Fatal("failed to parse test certificate PEM")
	}

	cert, err := x509.ParseCertificate(block.Bytes)
	if err != nil {
		t.Fatal(err)
	}

	return cert
}

func setValidVerifyTime(t *testing.T, cfg *TransportConfig) {
	if cfg.AllowInsecure {
		return
	}
	cert := getCert(t, cfg.CertificatePath)
	cfg.CertificateConfig.verifyTime = cert.NotBefore
}

func setExpiredVerifyTime(t *testing.T, cfg *TransportConfig) {
	if cfg.AllowInsecure {
		return
	}
	cert := getCert(t, cfg.CertificatePath)
	cfg.CertificateConfig.verifyTime = cert.NotAfter.Add(time.Second)
}

func TestPreLoadCertData(t *testing.T) {
	clientDir := func(dir string) string {
		return filepath.Join(dir, "client")
	}

	for name, tc := range map[string]struct {
		getCfg    func(t *testing.T, dir string) *TransportConfig
		setup     func(t *testing.T) (string, func())
		config    *TransportConfig
		expLoaded bool
		expErr    error
	}{
		"nil": {
			expErr: errors.New("nil"),
		},
		"insecure": {
			getCfg: func(t *testing.T, _ string) *TransportConfig {
				return InsecureTC()
			},
		},
		"cert success": {
			getCfg: func(t *testing.T, _ string) *TransportConfig {
				serverTC := ServerTC()
				setValidVerifyTime(t, serverTC)
				SetupTCFilePerms(t, serverTC)
				return serverTC
			},
			expLoaded: true,
		},
		"bad cert": {
			getCfg: func(t *testing.T, _ string) *TransportConfig {
				badTC := BadTC()
				SetupTCFilePerms(t, badTC)
				return badTC
			},
			expErr: errors.New("insecure permissions"),
		},
		"client dir doesn't exist": {
			setup: test.CreateTestDir,
			getCfg: func(t *testing.T, dir string) *TransportConfig {
				conf := ServerTC()
				setValidVerifyTime(t, conf)
				conf.ClientCertDir = "a thing that does not exist"
				return conf
			},
			expErr: syscall.ENOENT,
		},
		"client dir not a directory": {
			setup: test.CreateTestDir,
			getCfg: func(t *testing.T, dir string) *TransportConfig {
				clientDirTC := ServerTC()
				setValidVerifyTime(t, clientDirTC)

				filePath := clientDir(dir)
				if err := os.WriteFile(filePath, []byte("some stuff"), 0400); err != nil {
					t.Fatal(err)
				}
				clientDirTC.ClientCertDir = filePath
				return clientDirTC
			},
			expErr: syscall.ENOTDIR,
		},
		"can't access client dir": {
			setup: func(t *testing.T) (string, func()) {
				dir, cleanup := test.CreateTestDir(t)
				if err := os.Mkdir(clientDir(dir), 0220); err != nil {
					t.Fatal(err)
				}

				return dir, cleanup
			},
			getCfg: func(t *testing.T, dir string) *TransportConfig {
				clientDirTC := ServerTC()
				setValidVerifyTime(t, clientDirTC)

				clientDirTC.ClientCertDir = clientDir(dir)
				return clientDirTC
			},
			expErr: FaultUnreadableCertFile(""),
		},
		"client dir writable by others": {
			setup: func(t *testing.T) (string, func()) {
				dir, cleanup := test.CreateTestDir(t)
				if err := os.Mkdir(clientDir(dir), 0777); err != nil {
					t.Fatal(err)
				}
				if err := os.Chmod(clientDir(dir), 0777); err != nil {
					t.Fatal(err)
				}

				return dir, cleanup
			},
			getCfg: func(t *testing.T, dir string) *TransportConfig {
				clientDirTC := ServerTC()
				setValidVerifyTime(t, clientDirTC)

				clientDirTC.ClientCertDir = clientDir(dir)
				return clientDirTC
			},
			expErr: errors.New("insecure permissions"),
		},
		"expired cert": {
			getCfg: func(t *testing.T, _ string) *TransportConfig {
				serverTC := ServerTC()
				setExpiredVerifyTime(t, serverTC)
				SetupTCFilePerms(t, serverTC)
				return serverTC
			},
			expLoaded: true,
			expErr:    FaultInvalidCertFile(ServerTC().CertificatePath, nil),
		},
	} {
		t.Run(name, func(t *testing.T) {
			var testDir string
			if tc.setup != nil {
				dir, teardown := tc.setup(t)
				defer teardown()
				testDir = dir
			}

			var cfg *TransportConfig
			if tc.getCfg != nil {
				cfg = tc.getCfg(t, testDir)
			}

			err := cfg.PreLoadCertData()

			// If it's a fault, we don't need to check the exact paths passed in
			if fault.IsFault(tc.expErr) && fault.IsFault(err) {
				expCode := tc.expErr.(*fault.Fault).Code
				if !fault.IsFaultCode(err, expCode) {
					t.Fatalf("expected fault: %s, got: %s", tc.expErr, err)
				}
			} else {
				test.CmpErr(t, tc.expErr, err)
			}

			if cfg == nil {
				return
			}
			test.AssertEqual(t, tc.expLoaded, cfg.tlsKeypair != nil, "")
			test.AssertEqual(t, tc.expLoaded, cfg.caPool != nil, "")
		})
	}
}

func TestReloadCertData(t *testing.T) {
	serverTC := ServerTC()
	agentTC := AgentTC()
	testTC := serverTC

	SetupTCFilePerms(t, serverTC)
	SetupTCFilePerms(t, agentTC)

	setValidVerifyTime(t, testTC)
	err := testTC.PreLoadCertData()
	if err != nil {
		t.Fatal(err)
	}
	beforeCert := testTC.tlsKeypair.Certificate[0]

	testTC.CertificatePath = agentTC.CertificatePath
	testTC.PrivateKeyPath = agentTC.PrivateKeyPath

	setValidVerifyTime(t, testTC)
	err = testTC.ReloadCertData()
	if err != nil {
		t.Fatal(err)
	}

	afterCert := testTC.tlsKeypair.Certificate[0]

	if bytes.Equal(beforeCert, afterCert) {
		t.Fatal("cert before and after reload is the same")
	}
}

func ValidateInsecurePrivateKey(t *testing.T, key crypto.PrivateKey, err error) {
	if err != nil {
		t.Fatalf("Unable to Load PrivateKey from TransportConfig: %s", err)
	}
	if key != nil {
		t.Fatal("Insecure config returned a PrivateKey")
	}
}

func ValidatePrivateKey(t *testing.T, key crypto.PrivateKey, err error) {
	if err != nil {
		t.Fatalf("Unable to Load PrivateKey from TransportConfig: %s", err)
	}
	if key == nil {
		t.Fatal("TransportConfig is missing a PrivateKey")
	}
}

func TestPrivateKey(t *testing.T) {
	insecureTC := InsecureTC()
	TC := ServerTC()

	SetupTCFilePerms(t, TC)

	testCases := []struct {
		testname string
		config   *TransportConfig
		Validate func(t *testing.T, key crypto.PrivateKey, err error)
	}{
		{"InsecurePrivateKey", insecureTC, ValidateInsecurePrivateKey},
		{"GoodPrivateKey", TC, ValidatePrivateKey},
	}

	for _, tc := range testCases {
		t.Run(tc.testname, func(t *testing.T) {
			setValidVerifyTime(t, tc.config)

			key, err := tc.config.PrivateKey()
			tc.Validate(t, key, err)
		})
	}
}

func ValidateInsecurePublicKey(t *testing.T, key crypto.PublicKey, err error) {
	if err != nil {
		t.Fatalf("Unable to Load PublicKey from TransportConfig: %s", err)
	}
	if key != nil {
		t.Fatal("Insecure config returned a PublicKey")
	}
}

func ValidatePublicKey(t *testing.T, key crypto.PublicKey, err error) {
	if err != nil {
		t.Fatalf("Unable to Load PublicKey from TransportConfig: %s", err)
	}
	if key == nil {
		t.Fatal("TransportConfig is missing a PublicKey")
	}
}

func TestPublicKey(t *testing.T) {
	insecureTC := InsecureTC()
	TC := ServerTC()

	SetupTCFilePerms(t, TC)

	testCases := []struct {
		testname string
		config   *TransportConfig
		Validate func(t *testing.T, key crypto.PublicKey, err error)
	}{
		{"InsecurePublicKey", insecureTC, ValidateInsecurePublicKey},
		{"GoodPublicKey", TC, ValidatePublicKey},
	}

	for _, tc := range testCases {
		t.Run(tc.testname, func(t *testing.T) {
			setValidVerifyTime(t, tc.config)

			key, err := tc.config.PublicKey()
			tc.Validate(t, key, err)
		})
	}
}

func TestSecurity_TransportConfig_CAPool(t *testing.T) {
	rootPEM, rootKey := sectest.NewCA(t, "DAOS Test Root", nil, nil)
	otherPEM, _ := sectest.NewCA(t, "Other Root", nil, nil)
	bothRoots := certPool(sectest.ParseCert(t, rootPEM))
	bothRoots.AddCert(sectest.ParseCert(t, otherPEM))

	for name, tc := range map[string]struct {
		caPEM   []byte
		expPool *x509.CertPool
	}{
		"insecure": {},
		"one CA": {
			caPEM:   rootPEM,
			expPool: certPool(sectest.ParseCert(t, rootPEM)),
		},
		"trailing blank line": {
			caPEM:   append(bytes.Clone(rootPEM), '\n'),
			expPool: certPool(sectest.ParseCert(t, rootPEM)),
		},
		"two CAs": {
			caPEM:   append(bytes.Clone(rootPEM), otherPEM...),
			expPool: bothRoots,
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			cfg := InsecureTC()
			if tc.caPEM != nil {
				cfg = DefaultAgentTransportConfig()
				cfg.CARootPath, cfg.CertificatePath, cfg.PrivateKeyPath =
					sectest.WriteTransportCerts(t, dir, tc.caPEM, rootKey)
			}

			pool, err := cfg.CAPool()
			if err != nil {
				t.Fatal(err)
			}
			if !pool.Equal(tc.expPool) {
				t.Fatalf("unexpected CA pool for %s", name)
			}
		})
	}
}

func TestSecurity_TransportConfig_Validate(t *testing.T) {
	for name, tc := range map[string]struct {
		cfg    *TransportConfig
		expErr error
	}{
		"nil":       {expErr: errors.New("nil TransportConfig")},
		"default":   {cfg: DefaultServerTransportConfig()},
		"zero skew": {cfg: &TransportConfig{}},
		"one second skew": {
			cfg: &TransportConfig{
				CertificateConfig: CertificateConfig{CertMaxClockSkew: time.Second},
			},
		},
		"negative skew": {
			cfg: &TransportConfig{
				CertificateConfig: CertificateConfig{CertMaxClockSkew: -time.Second},
			},
			expErr: errors.New("must not be negative"),
		},
		"sub-second skew": {
			cfg: &TransportConfig{
				CertificateConfig: CertificateConfig{CertMaxClockSkew: 300},
			},
			expErr: errors.New("below 1s"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			test.CmpErr(t, tc.expErr, tc.cfg.Validate())
		})
	}
}

func TestSecurity_TransportConfig_PrivateKeyOwner(t *testing.T) {
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	keyPath := filepath.Join(dir, "test.key")
	if err := os.WriteFile(keyPath, nil, 0400); err != nil {
		t.Fatal(err)
	}
	missing := filepath.Join(dir, "missing.key")

	for name, tc := range map[string]struct {
		path   string
		expErr error
	}{
		"missing": {
			path:   missing,
			expErr: FaultMissingCertFile(missing),
		},
		"present": {path: keyPath},
	} {
		t.Run(name, func(t *testing.T) {
			cfg := &TransportConfig{CertificateConfig: CertificateConfig{PrivateKeyPath: tc.path}}

			owner, err := cfg.PrivateKeyOwner()
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}
			test.AssertEqual(t, uint32(os.Getuid()), owner, "owner")
		})
	}
}

func TestSecurity_DefaultTransportConfigs(t *testing.T) {
	for name, tc := range map[string]struct {
		genTransportConfig func() *TransportConfig
		expResult          *TransportConfig
	}{
		"admin": {
			genTransportConfig: DefaultClientTransportConfig,
			expResult: &TransportConfig{
				CertificateConfig: CertificateConfig{
					ServerName:      defaultServer,
					CARootPath:      defaultCACert,
					CertificatePath: defaultAdminCert,
					PrivateKeyPath:  defaultAdminKey,
					maxKeyPerms:     MaxGroupKeyPerm,
				},
			},
		},
		"agent": {
			genTransportConfig: DefaultAgentTransportConfig,
			expResult: &TransportConfig{
				CertificateConfig: CertificateConfig{
					ServerName:      defaultServer,
					CARootPath:      defaultCACert,
					CertificatePath: defaultAgentCert,
					PrivateKeyPath:  defaultAgentKey,
					maxKeyPerms:     MaxUserOnlyKeyPerm,
				},
			},
		},
		"server": {
			genTransportConfig: DefaultServerTransportConfig,
			expResult: &TransportConfig{
				CertificateConfig: CertificateConfig{
					ServerName:      defaultServer,
					CARootPath:      defaultCACert,
					ClientCertDir:   defaultClientCertDir,
					CertificatePath: defaultServerCert,
					PrivateKeyPath:  defaultServerKey,
					maxKeyPerms:     MaxUserOnlyKeyPerm,

					CertMaxClockSkew: DefaultCertMaxClockSkew,
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			result := tc.genTransportConfig()

			if diff := cmp.Diff(tc.expResult, result, cmpopts.IgnoreUnexported(TransportConfig{}),
				cmp.AllowUnexported(CertificateConfig{})); diff != "" {
				t.Fatalf("(want-, got+)\n %s", diff)
			}
		})
	}
}

func TestSecurity_ClientUserMap(t *testing.T) {
	for name, tc := range map[string]struct {
		cfgYaml string
		expMap  ClientUserMap
		expErr  error
	}{
		"empty": {},
		"defaultKey": {
			cfgYaml: fmt.Sprintf(`
%d:
  user: whoops
`, defaultMapKey),
			expErr: errors.New("reserved"),
		},
		"invalid uid (negative)": {
			cfgYaml: `
-1:
  user: whoops
`,
			expErr: errors.New("invalid uid"),
		},
		"invalid uid (words)": {
			cfgYaml: `
blah:
  user: whoops
`,
			expErr: errors.New("invalid uid"),
		},
		"invalid mapped user": {
			cfgYaml: `
1234:
user: whoops
`,
			expErr: errors.New("unmarshal error"),
		},
		"good": {
			cfgYaml: `
default:
  user: banana
  group: rama
  groups: [ding, dong]
1234:
  user: abc
  group: def
  groups: [yabba, dabba, doo]
5678:
  user: ghi
  group: jkl
  groups: [mno, pqr, stu]
`,
			expMap: ClientUserMap{
				defaultMapKey: {
					User:   "banana",
					Group:  "rama",
					Groups: []string{"ding", "dong"},
				},
				1234: {
					User:   "abc",
					Group:  "def",
					Groups: []string{"yabba", "dabba", "doo"},
				},
				5678: {
					User:   "ghi",
					Group:  "jkl",
					Groups: []string{"mno", "pqr", "stu"},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			var result ClientUserMap
			err := yaml.Unmarshal([]byte(tc.cfgYaml), &result)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}
			if diff := cmp.Diff(tc.expMap, result); diff != "" {
				t.Fatalf("unexpected ClientUserMap (-want, +got)\n %s", diff)
			}

			for uid, exp := range tc.expMap {
				gotUser := result.Lookup(uid)
				if diff := cmp.Diff(exp.User, gotUser.User); diff != "" {
					t.Fatalf("unexpected User (-want, +got)\n %s", diff)
				}
			}

			if expDefUser, found := tc.expMap[defaultMapKey]; found {
				gotDefUser := result.Lookup(1234567)
				if diff := cmp.Diff(expDefUser, gotDefUser); diff != "" {
					t.Fatalf("unexpected DefaultUser (-want, +got)\n %s", diff)
				}
			}
		})
	}
}
