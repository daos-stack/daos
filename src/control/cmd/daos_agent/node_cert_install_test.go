//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
)

func TestAgent_NodeCertInstall_beforeSwitch(t *testing.T) {
	machine, err := auth.GetMachineName()
	if err != nil {
		t.Fatal(err)
	}
	me, err := lookupAgentUser(uint32(os.Getuid()))
	if err != nil {
		t.Fatal(err)
	}
	nodeCN := security.PoolCertCNPrefixNode + machine
	otherPool := uuid.MustParse("11111111-1111-1111-1111-111111111111")
	valid := func(t *testing.T, dir string, poolUUID uuid.UUID) (certPath, keyPath string) {
		deployNodeCert(t, dir, poolUUID, nodeCN, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
		return security.NodeCertPaths(dir, poolUUID)
	}
	move := func(t *testing.T, from, to string) {
		if err := os.Rename(from, to); err != nil {
			t.Fatal(err)
		}
	}
	deployed := func(t *testing.T, _ *nodeCertInstallCmd, _, nodeCertDir string) {
		if err := os.Mkdir(nodeCertDir, 0700); err != nil {
			t.Fatal(err)
		}
		valid(t, nodeCertDir, checkTestPoolUUID)
	}

	for name, tc := range map[string]struct {
		cn         string
		expired    bool
		inPlace    bool
		insecure   bool
		keep       bool
		owner      *agentUser
		setup      func(t *testing.T, cmd *nodeCertInstallCmd, srcDir, nodeCertDir string)
		expKept    bool
		expKeyKept bool
		expErr     error
	}{
		"installed": {},
		"installed for the agent's user": {
			owner: me,
		},
		"keep original": {
			keep:       true,
			expKept:    true,
			expKeyKept: true,
		},
		"insecure transport": {
			insecure:   true,
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("transport security is disabled"),
		},
		"tenant certificate": {
			cn: security.PoolCertCNPrefixTenant + "teamA",
		},
		"renamed files, key given": {
			setup: func(t *testing.T, cmd *nodeCertInstallCmd, srcDir, _ string) {
				certPath, keyPath := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				cmd.Args.Cert, cmd.Args.Key = filepath.Join(srcDir, "client.pem"), filepath.Join(srcDir, "client-key.pem")
				move(t, certPath, cmd.Args.Cert)
				move(t, keyPath, cmd.Args.Key)
			},
		},
		"renamed certificate, no key given": {
			setup: func(t *testing.T, cmd *nodeCertInstallCmd, srcDir, _ string) {
				certPath, _ := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				cmd.Args.Cert = filepath.Join(srcDir, "client.pem")
				move(t, certPath, cmd.Args.Cert)
			},
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("give the key file as well"),
		},
		"already in the node cert directory": {
			inPlace: true,
			setup: func(t *testing.T, _ *nodeCertInstallCmd, srcDir, _ string) {
				_, keyPath := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				if err := os.Chmod(keyPath, 0600); err != nil {
					t.Fatal(err)
				}
			},
			expKept:    true,
			expKeyKept: true,
		},
		"key already in the node cert directory": {
			setup: func(t *testing.T, cmd *nodeCertInstallCmd, srcDir, nodeCertDir string) {
				if err := os.Mkdir(nodeCertDir, 0700); err != nil {
					t.Fatal(err)
				}
				_, keySrc := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				_, cmd.Args.Key = security.NodeCertPaths(nodeCertDir, checkTestPoolUUID)
				move(t, keySrc, cmd.Args.Key)
			},
			expKeyKept: true,
		},
		"replaces a deployed pair": {
			setup: deployed,
		},
		"no key": {
			setup: func(t *testing.T, _ *nodeCertInstallCmd, srcDir, _ string) {
				_, keyPath := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				if err := os.Remove(keyPath); err != nil {
					t.Fatal(err)
				}
			},
			expKept: true,
			expErr:  errors.New("no such file or directory"),
		},
		"certificate for another machine": {
			cn:         security.PoolCertCNPrefixNode + "otherhost",
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("otherhost"),
		},
		"expired": {
			expired:    true,
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("expired"),
		},
		"key of another certificate": {
			setup: func(t *testing.T, _ *nodeCertInstallCmd, srcDir, _ string) {
				otherDir, cleanup := test.CreateTestDir(t)
				t.Cleanup(cleanup)
				_, otherKey := valid(t, otherDir, otherPool)
				_, keyPath := security.NodeCertPaths(srcDir, checkTestPoolUUID)
				if err := os.Remove(keyPath); err != nil {
					t.Fatal(err)
				}
				move(t, otherKey, keyPath)
			},
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("node private key"),
		},
		"refused with a pair deployed": {
			cn:         security.PoolCertCNPrefixNode + "otherhost",
			setup:      deployed,
			expKept:    true,
			expKeyKept: true,
			expErr:     errors.New("cannot be used on this node"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			srcDir, cleanupSrc := test.CreateTestDir(t)
			defer cleanupSrc()
			dstParent, cleanupDst := test.CreateTestDir(t)
			defer cleanupDst()

			cn := tc.cn
			if cn == "" {
				cn = nodeCN
			}
			notBefore, notAfter := time.Now().Add(-time.Minute), time.Now().Add(time.Hour)
			if tc.expired {
				notBefore, notAfter = time.Now().Add(-2*time.Hour), time.Now().Add(-time.Hour)
			}
			deployNodeCert(t, srcDir, checkTestPoolUUID, cn, notBefore, notAfter)

			nodeCertDir := filepath.Join(dstParent, "node_certs")
			if tc.inPlace {
				nodeCertDir = srcDir
			}
			cfg := &Config{
				TransportConfig:  security.DefaultAgentTransportConfig(),
				CredentialConfig: &security.CredentialConfig{NodeCertDir: nodeCertDir},
			}
			cfg.TransportConfig.AllowInsecure = tc.insecure
			cmd := &nodeCertInstallCmd{KeepOriginal: tc.keep}
			cmd.SetLog(log)
			var keySrc string
			cmd.Args.Cert, keySrc = security.NodeCertPaths(srcDir, checkTestPoolUUID)
			if tc.setup != nil {
				tc.setup(t, cmd, srcDir, nodeCertDir)
			}
			if cmd.Args.Key != "" {
				keySrc = cmd.Args.Key
			}
			certPath, _ := security.NodeCertPaths(nodeCertDir, checkTestPoolUUID)
			before, _ := os.ReadFile(certPath)
			given, _ := os.ReadFile(cmd.Args.Cert)

			test.CmpErr(t, tc.expErr, cmd.beforeSwitch(cfg, tc.owner))

			_, statErr := os.Stat(cmd.Args.Cert)
			test.AssertEqual(t, tc.expKept, statErr == nil, "original certificate kept")
			_, statErr = os.Stat(keySrc)
			test.AssertEqual(t, tc.expKeyKept, statErr == nil, "original key kept")
			after, err := os.ReadFile(certPath)
			if tc.expErr != nil {
				test.AssertEqual(t, string(before), string(after), "deployed certificate")
				return
			}
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, string(given), string(after), "installed certificate")
			test.AssertEqual(t, checkTestPoolUUID, cmd.poolUUID, "pool")

			insp := security.InspectNodeCert(nodeCertDir, checkTestPoolUUID, machine, time.Now(), 0)
			if err := insp.Err(); err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, os.FileMode(0400), insp.Key.Mode, "key mode")

			entries, err := os.ReadDir(nodeCertDir)
			if err != nil {
				t.Fatal(err)
			}
			for _, entry := range entries {
				if strings.HasPrefix(entry.Name(), ".") {
					t.Fatalf("%s left behind", entry.Name())
				}
			}
		})
	}
}

func TestAgent_NodeCertInstall_Execute(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	cmd := &nodeCertInstallCmd{poolUUID: checkTestPoolUUID}
	cmd.cfg = testCheckCmd(t, dir).cfg
	cmd.SetLog(log)
	cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
		UnaryError: control.FaultConnectionRefused("host1:10001"),
	}))
	var out bytes.Buffer
	cmd.EnableJSONOutput(&out, nil)

	test.CmpErr(t, errors.New("the certificate is installed, but: node certificate check failed"), cmd.Execute(nil))
}
