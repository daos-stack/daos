//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"
	"github.com/pkg/errors"

	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
	sectest "github.com/daos-stack/daos/src/control/security/test"
	"github.com/daos-stack/daos/src/control/system"
)

var checkTestPoolUUID = uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")

func testCheckCmd(t *testing.T, certDir string) *nodeCertCheckCmd {
	t.Helper()

	cmd := &nodeCertCheckCmd{}
	cmd.agent.running = true
	cmd.cfg = &Config{
		SystemName:       "daos_server",
		RuntimeDir:       "/var/run/daos_agent",
		TransportConfig:  security.DefaultAgentTransportConfig(),
		CredentialConfig: &security.CredentialConfig{NodeCertDir: certDir},
	}
	log, _ := logging.NewTestLogger(t.Name())
	cmd.SetLog(log)
	cmd.Args.Pool = checkTestPoolUUID.String()
	return cmd
}

func nodeAuthEnabled(t *testing.T, caBundle []byte) *control.PoolNodeAuthState {
	t.Helper()

	if caBundle == nil {
		caBundle, _ = sectest.NewCA(t, "Some Pool CA", nil, nil)
	}
	cas, err := security.ParseCABundle(caBundle)
	if err != nil {
		t.Fatal(err)
	}
	return &control.PoolNodeAuthState{
		PoolUUID:   checkTestPoolUUID,
		CABundle:   caBundle,
		CAs:        cas,
		Watermarks: security.CertWatermarks{},
	}
}

func nodeAuthDisabled() *control.PoolNodeAuthState {
	return &control.PoolNodeAuthState{PoolUUID: checkTestPoolUUID}
}

func checkValue(t *testing.T, r *poolReport, name string) string {
	t.Helper()

	for _, chk := range r.Checks {
		if chk.Name == name {
			return chk.Value
		}
	}
	t.Fatalf("no check named %q in %+v", name, r.Checks)
	return ""
}

func TestAgent_NodeCertCheck(t *testing.T) {
	machine, err := auth.GetMachineName()
	if err != nil {
		t.Fatal(err)
	}
	nodeCN := security.PoolCertCNPrefixNode + machine
	tenantCN := security.PoolCertCNPrefixTenant + "teamA"
	notBefore := time.Now().Add(-time.Minute).Truncate(time.Second)
	notAfter := time.Now().Add(90 * 24 * time.Hour)
	me := currentUsername()
	connRefused := control.FaultConnectionRefused("host1:10001")
	noSuchPool := system.ErrPoolUUIDNotFound(checkTestPoolUUID)

	for name, tc := range map[string]struct {
		cn             string
		notBefore      time.Time
		notAfter       time.Time
		noCert         bool
		missingDir     bool
		setup          func(t *testing.T, cmd *nodeCertCheckCmd, dir string)
		state          func(t *testing.T, poolCA []byte) *control.PoolNodeAuthState
		msErr          error
		expFail        []string
		expWarn        []string
		expNotDeployed bool
		expNothingToDo bool
		expValues      map[string]string
	}{
		"MS unreachable": {
			msErr:          connRefused,
			expFail:        []string{"management service"},
			expNotDeployed: true,
			expValues:      map[string]string{"management service": connRefused.Error()},
		},
		"transport certificate expired": {
			msErr:          security.FaultInvalidCert(errors.New("x509: certificate has expired")),
			expFail:        []string{"management service"},
			expNotDeployed: true,
		},
		"no such pool": {
			msErr:          noSuchPool,
			expFail:        []string{"pool"},
			expNotDeployed: true,
			expValues:      map[string]string{"pool": noSuchPool.Error()},
		},
		"pool service unreachable": {
			msErr:          errors.Wrap(daos.Unreachable, "pool get-CA failed"),
			expFail:        []string{"pool"},
			expNotDeployed: true,
		},
		"node cert": {
			state:     nodeAuthEnabled,
			expValues: map[string]string{"machine name": machine + "  (match)"},
		},
		"tenant cert": {
			cn:    tenantCN,
			state: nodeAuthEnabled,
			expValues: map[string]string{
				"machine name": "n/a (tenant certificate)",
				"chain":        "verifies against the pool's current CA",
				"revocation":   "not revoked",
			},
		},
		"tenant cert not required": {
			cn:        tenantCN,
			expValues: map[string]string{"chain": "not checked (pool has no CA)"},
		},
		"stale pool CA": {
			cn: tenantCN,
			state: func(t *testing.T, _ []byte) *control.PoolNodeAuthState {
				rotated, _ := sectest.NewCA(t, "Rotated-In CA", nil, nil)
				return nodeAuthEnabled(t, rotated)
			},
			expFail: []string{"chain"},
		},
		"revoked": {
			cn: tenantCN,
			state: func(t *testing.T, poolCA []byte) *control.PoolNodeAuthState {
				state := nodeAuthEnabled(t, poolCA)
				state.Watermarks = security.CertWatermarks{tenantCN: notBefore.Add(time.Minute)}
				return state
			},
			expFail: []string{"revocation"},
		},
		"pool CA expires soon": {
			cn: tenantCN,
			state: func(t *testing.T, poolCA []byte) *control.PoolNodeAuthState {
				rootPEM, rootKey := sectest.NewCA(t, "Other DAOS CA", nil, nil)
				expiring, err := security.GeneratePoolCA(checkTestPoolUUID, sectest.ParseCert(t, rootPEM), rootKey, 48*time.Hour)
				if err != nil {
					t.Fatal(err)
				}
				return nodeAuthEnabled(t, append(poolCA, expiring.CertPEM...))
			},
			expWarn: []string{"pool CA"},
		},
		"no DAOS CA": {
			cn: tenantCN,
			setup: func(t *testing.T, cmd *nodeCertCheckCmd, _ string) {
				cmd.cfg.TransportConfig.CARootPath = ""
			},
			state:   nodeAuthEnabled,
			expFail: []string{"chain"},
		},
		"insecure transport": {
			cn: tenantCN,
			setup: func(t *testing.T, cmd *nodeCertCheckCmd, _ string) {
				cmd.cfg.TransportConfig.AllowInsecure = true
			},
			state:     nodeAuthEnabled,
			expFail:   []string{"chain"},
			expValues: map[string]string{"chain": "cannot verify: transport security is disabled (allow_insecure)"},
		},
		"not yet valid": {
			cn:        tenantCN,
			notBefore: time.Now().Add(time.Hour),
			notAfter:  time.Now().Add(2 * time.Hour),
			expWarn:   []string{"validity"},
		},
		"not yet valid, required": {
			cn:        tenantCN,
			notBefore: time.Now().Add(time.Hour),
			notAfter:  time.Now().Add(2 * time.Hour),
			state:     nodeAuthEnabled,
			expWarn:   []string{"validity"},
			expValues: map[string]string{"chain": "not checked (certificate is outside its validity period)"},
		},
		"expired": {
			notBefore: time.Now().Add(-2 * time.Hour),
			notAfter:  time.Now().Add(-time.Hour),
			expFail:   []string{"validity"},
		},
		"expired, required": {
			notBefore: time.Now().Add(-2 * time.Hour),
			notAfter:  time.Now().Add(-time.Hour),
			state:     nodeAuthEnabled,
			expFail:   []string{"validity"},
		},
		"expires soon": {
			notAfter: time.Now().Add(48 * time.Hour),
			expWarn:  []string{"validity"},
		},
		"wrong machine": {
			cn:      security.PoolCertCNPrefixNode + "otherhost",
			expFail: []string{"machine name"},
		},
		"key missing": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				_, keyPath := security.NodeCertPaths(dir, checkTestPoolUUID)
				if err := os.Remove(keyPath); err != nil {
					t.Fatal(err)
				}
			},
			expFail: []string{"key file"},
		},
		"key readable by others": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				_, keyPath := security.NodeCertPaths(dir, checkTestPoolUUID)
				if err := os.Chmod(keyPath, 0644); err != nil {
					t.Fatal(err)
				}
			},
			expFail: []string{"key file"},
		},
		"key unreadable": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				_, keyPath := security.NodeCertPaths(dir, checkTestPoolUUID)
				if err := os.Chmod(keyPath, 0); err != nil {
					t.Fatal(err)
				}
			},
			expFail:   []string{"key file"},
			expValues: map[string]string{"key file": checkTestPoolUUID.String() + ".key (mode 0, owner " + me + "; " + me + " cannot read it)"},
		},
		"cert unreadable": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				certPath, _ := security.NodeCertPaths(dir, checkTestPoolUUID)
				if err := os.Chmod(certPath, 0); err != nil {
					t.Fatal(err)
				}
			},
			expFail:   []string{"cert file"},
			expValues: map[string]string{"cert file": checkTestPoolUUID.String() + ".crt (mode 0, owner " + me + "; " + me + " cannot read it)"},
		},
		"cert dir unreadable": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				if err := os.Chmod(dir, 0); err != nil {
					t.Fatal(err)
				}
				t.Cleanup(func() { os.Chmod(dir, 0700) })
			},
			expFail:        []string{"cert dir"},
			expNotDeployed: true,
		},
		"cert dir writable by group": {
			setup: func(t *testing.T, _ *nodeCertCheckCmd, dir string) {
				if err := os.Chmod(dir, 0770); err != nil {
					t.Fatal(err)
				}
			},
			expFail:        []string{"cert dir"},
			expNotDeployed: true,
		},
		"not deployed": {
			noCert:         true,
			expNotDeployed: true,
			expNothingToDo: true,
		},
		"not deployed, no dir": {
			noCert:         true,
			missingDir:     true,
			expNotDeployed: true,
			expNothingToDo: true,
		},
		"required, not deployed": {
			noCert:         true,
			state:          nodeAuthEnabled,
			expFail:        []string{"cert file"},
			expNotDeployed: true,
		},
		"required, no dir": {
			noCert:         true,
			missingDir:     true,
			state:          nodeAuthEnabled,
			expFail:        []string{"cert dir"},
			expNotDeployed: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			t.Cleanup(cleanup)

			cn := tc.cn
			if cn == "" {
				cn = nodeCN
			}
			nb, na := tc.notBefore, tc.notAfter
			if nb.IsZero() {
				nb = notBefore
			}
			if na.IsZero() {
				na = notAfter
			}
			certDir := dir
			if tc.missingDir {
				certDir = filepath.Join(dir, "nonexistent")
			}
			cmd := testCheckCmd(t, certDir)
			var poolCA []byte
			if !tc.noCert {
				cmd.cfg.TransportConfig, poolCA = deployNodeCert(t, dir, checkTestPoolUUID, cn, nb, na)
			}
			if tc.setup != nil {
				tc.setup(t, cmd, dir)
			}
			state := nodeAuthDisabled()
			if tc.state != nil {
				state = tc.state(t, poolCA)
			}

			r := cmd.runChecks(state, tc.msErr)

			var gotFail, gotWarn []string
			for _, chk := range r.Checks {
				switch {
				case !chk.OK:
					gotFail = append(gotFail, chk.Name)
				case chk.Warn:
					gotWarn = append(gotWarn, chk.Name)
				}
			}
			if diff := cmp.Diff(tc.expFail, gotFail); diff != "" {
				t.Fatalf("unexpected failed checks (-want, +got):\n%s\n", diff)
			}
			if diff := cmp.Diff(tc.expWarn, gotWarn); diff != "" {
				t.Fatalf("unexpected warnings (-want, +got):\n%s\n", diff)
			}
			test.AssertEqual(t, len(tc.expFail) == 0, r.Passed, "passed")
			test.AssertEqual(t, !tc.expNotDeployed, r.Deployed, "deployed")
			test.AssertEqual(t, tc.expNothingToDo, r.nothingToDo, "nothingToDo")
			for name, exp := range tc.expValues {
				test.AssertEqual(t, exp, checkValue(t, r, name), name)
			}
		})
	}
}

func TestAgent_NodeCertCheck_Execute(t *testing.T) {
	failed := errors.New("node certificate check failed")

	for name, tc := range map[string]struct {
		noAgent   bool
		noPool    bool
		deploy    bool
		expPools  int
		expFailed string
		expErr    error
	}{
		"MS unreachable": {
			expPools:  1,
			expFailed: "management service",
			expErr:    failed,
		},
		"no pool, nothing deployed": {
			noPool: true,
		},
		"no pool, nothing deployed, no agent": {
			noAgent: true,
			noPool:  true,
			expErr:  failed,
		},
		"no pool, cert deployed": {
			noPool:    true,
			deploy:    true,
			expPools:  1,
			expFailed: "management service",
			expErr:    failed,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			cmd := testCheckCmd(t, dir)
			cmd.agent.running = !tc.noAgent
			if tc.noPool {
				cmd.Args.Pool = ""
			}
			if tc.deploy {
				cn := security.PoolCertCNPrefixTenant + "teamA"
				deployNodeCert(t, dir, checkTestPoolUUID, cn, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
			}
			cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryError: control.FaultConnectionRefused("host1:10001"),
			}))
			var out bytes.Buffer
			cmd.EnableJSONOutput(&out, nil)

			test.CmpErr(t, tc.expErr, cmd.Execute(nil))

			var got struct {
				Response checkReport `json:"response"`
			}
			if err := json.Unmarshal(out.Bytes(), &got); err != nil {
				t.Fatalf("%s: %s", err, out.String())
			}
			test.AssertEqual(t, !tc.noAgent, got.Response.Agent.OK, "agent")
			test.AssertEqual(t, tc.expPools, len(got.Response.Pools), "pools reported")
			for _, pool := range got.Response.Pools {
				test.AssertEqual(t, checkTestPoolUUID.String(), pool.Pool, "pool")
				test.AssertFalse(t, pool.Passed, "passed")
				test.AssertEqual(t, tc.expFailed, pool.Checks[0].Name, "failed check")
			}
		})
	}
}

func TestAgent_NodeCertCheck_Report(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	machine, err := auth.GetMachineName()
	if err != nil {
		t.Fatal(err)
	}
	pool := checkTestPoolUUID.String()
	notBefore, notAfter := time.Now().Add(-time.Minute), time.Now().Add(90*24*time.Hour)

	cmd := testCheckCmd(t, dir)
	var poolCA []byte
	cmd.cfg.TransportConfig, poolCA = deployNodeCert(t, dir, checkTestPoolUUID,
		security.PoolCertCNPrefixNode+machine, notBefore, notAfter)
	cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
		UnaryResponseSet: []*control.UnaryResponse{
			control.MockMSResponse("host1", nil, &mgmtpb.PoolGetCAResp{PoolUuid: pool, CaBundle: poolCA}),
			control.MockMSResponse("host1", nil, &mgmtpb.PoolGetCertWatermarksResp{
				PoolUuid:   pool,
				Watermarks: sectest.WatermarksJSON(t, security.CertWatermarks{}),
			}),
		},
	}))

	var out bytes.Buffer
	if err := cmd.check(&out, []string{pool}, false); err != nil {
		t.Fatal(err)
	}

	exp := fmt.Sprintf(`  agent:               running
  management service:  reachable
  pool:                %[1]s (requires node certificates)
  cert dir:            %[2]s (exists)
  cert file:           %[1]s.crt  found, parses OK
  key file:            %[1]s.key  found, mode 0400, owner %[3]s, matches cert
  CN:                  node:%[4]s
  machine name:        %[4]s  (match)
  validity:            %[5]s .. %[6]s (OK)
  chain:               verifies against the pool's current CA
  revocation:          not revoked
`, pool, dir, currentUsername(), machine,
		notBefore.UTC().Format("2006-01-02"), notAfter.UTC().Format("2006-01-02"))
	if diff := cmp.Diff(exp, out.String()); diff != "" {
		t.Fatalf("unexpected report (-want, +got):\n%s\n", diff)
	}
}

type recordingAgentUserCmd struct {
	owner string
	agent agentState
}

func (cmd *recordingAgentUserCmd) setAgentState(agent agentState) {
	cmd.agent = agent
}

func (cmd *recordingAgentUserCmd) beforeSwitch(_ *Config, owner *agentUser) error {
	cmd.owner = "invoker"
	if owner != nil {
		cmd.owner = strconv.Itoa(owner.uid)
	}
	return nil
}

func TestAgent_NodeCert_runAsAgentUser(t *testing.T) {
	me := os.Getuid()
	meStr := strconv.Itoa(me)
	agentAs := func(uid int) agentState {
		return agentState{running: true, uid: uint32(uid)}
	}
	sockErr := errors.New("permission denied")

	for name, tc := range map[string]struct {
		insecure  bool
		noKey     bool
		rootKey   bool
		euid      int
		agent     agentState
		becomeErr error
		expOwner  string
		expSwitch string
		expErr    error
	}{
		"insecure": {
			insecure: true,
			noKey:    true,
			expOwner: "invoker",
		},
		"no agent key": {
			noKey:  true,
			expErr: errors.New("was not found"),
		},
		"key owner, no agent running": {
			euid:     me,
			expOwner: "invoker",
		},
		"key owner, agent runs as the key owner": {
			euid:     me,
			agent:    agentAs(me),
			expOwner: "invoker",
		},
		"key owner, agent runs as root": {
			euid:   me,
			agent:  agentAs(0),
			expErr: errors.New("node-cert commands must be run as root"),
		},
		"another user": {
			euid:   me + 1,
			agent:  agentAs(me + 1),
			expErr: errors.New("node-cert commands must be run as root or " + username(uint32(me))),
		},
		"root, no agent running": {
			expOwner:  meStr,
			expSwitch: meStr,
		},
		"root, agent runs as the key owner": {
			agent:     agentAs(me),
			expOwner:  meStr,
			expSwitch: meStr,
		},
		"root, agent runs as root": {
			agent:    agentAs(0),
			expOwner: meStr,
		},
		"root, agent runs as another user": {
			agent:     agentAs(me + 1),
			expOwner:  meStr,
			expSwitch: meStr,
		},
		"root's key, run by root": {
			rootKey:  true,
			expOwner: "invoker",
		},
		"root's key, run by another user": {
			rootKey: true,
			euid:    me,
			expErr:  errors.New("node-cert commands must be run as root"),
		},
		"root, agent socket cannot be asked": {
			agent:     agentState{err: sockErr},
			expOwner:  meStr,
			expSwitch: meStr,
		},
		"root, switch fails": {
			becomeErr: errors.New("operation not permitted"),
			expOwner:  meStr,
			expSwitch: meStr,
			expErr:    errors.New("switching to user"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			transport := security.DefaultAgentTransportConfig()
			transport.AllowInsecure = tc.insecure
			transport.PrivateKeyPath = filepath.Join(dir, "agent.key")
			if !tc.noKey {
				if err := os.WriteFile(transport.PrivateKeyPath, nil, 0400); err != nil {
					t.Fatal(err)
				}
			}

			var gotSwitch string
			invoker := &recordingAgentUserCmd{}
			err := runAsAgentUser(log, &Config{TransportConfig: transport}, agentIdentity{
				euid: tc.euid,
				agentUID: func(logging.Logger, string) (uint32, bool, error) {
					return tc.agent.uid, tc.agent.running, tc.agent.err
				},
				keyOwner: func(tc2 *security.TransportConfig) (uint32, error) {
					if tc.rootKey {
						return 0, nil
					}
					return tc2.PrivateKeyOwner()
				},
				become: func(u *agentUser) error {
					gotSwitch = strconv.Itoa(u.uid)
					return tc.becomeErr
				},
			}, invoker)
			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expOwner, invoker.owner, "files installed for")
			test.AssertEqual(t, tc.expSwitch, gotSwitch, "switched to")
			test.AssertEqual(t, tc.agent, invoker.agent, "agent state")
		})
	}
}

func TestAgent_NodeCert_agentUID(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()

	sockPath := filepath.Join(dir, agentSockName)
	_, running, err := agentUID(log, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	test.AssertFalse(t, running, "no socket")

	lis, err := net.Listen("unixpacket", sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer lis.Close()
	uid, running, err := agentUID(log, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	test.AssertTrue(t, running, "listening")
	test.AssertEqual(t, uint32(os.Getuid()), uid, "agent's user")

	if err := os.Chmod(dir, 0); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(dir, 0700)
	_, _, err = agentUID(log, sockPath)
	test.CmpErr(t, errors.New("permission denied"), err)
}
