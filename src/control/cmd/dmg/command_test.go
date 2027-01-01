//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025 Google LLC
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path"
	"regexp"
	"strings"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"gopkg.in/yaml.v2"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/hardware"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/system"
)

type dmgTestErr string

func (dte dmgTestErr) Error() string {
	return string(dte)
}

const (
	errMissingFlag = dmgTestErr("required flag")
)

type cmdTest struct {
	name          string
	cmd           string
	expectedCalls string
	expectedErr   error
}

type testConn struct {
	t      *testing.T
	called []string
}

func newTestConn(t *testing.T) *testConn {
	return &testConn{
		t: t,
	}
}

func (tc *testConn) appendInvocation(name string) {
	tc.called = append(tc.called, name)
}

func testExpectedError(t *testing.T, expected, actual error) {
	t.Helper()

	errRe := regexp.MustCompile(expected.Error())
	if !errRe.MatchString(actual.Error()) {
		t.Fatalf("error string %q doesn't match expected error %q", actual, expected)
	}
}

func runCmd(t *testing.T, cmd string, log *logging.LeveledLogger, ctlClient control.Invoker) error {
	t.Helper()

	tmpCfg := control.DefaultConfig()
	tmpCfg.TransportConfig.AllowInsecure = true
	tmpCfgDir := t.TempDir()
	tmpCfgFile := path.Join(tmpCfgDir, "control_config.yaml")
	tmpCfgYaml, err := yaml.Marshal(tmpCfg)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(tmpCfgFile, tmpCfgYaml, 0600); err != nil {
		t.Fatal(err)
	}

	var opts cliOptions
	args := append([]string{"--config-path", tmpCfgFile}, strings.Split(cmd, " ")...)
	return parseOpts(args, &opts, ctlClient, log)
}

func captureStdout(t *testing.T, fn func()) string {
	t.Helper()

	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	done := make(chan struct{})
	go func() {
		_, _ = io.Copy(&out, r)
		close(done)
	}()
	stdout := os.Stdout
	os.Stdout = w
	defer func() { os.Stdout = stdout }()

	fn()
	w.Close()
	<-done
	return out.String()
}

// printRequest generates a stable string representation of the
// supplied UnaryRequest. It only includes exported fields in
// the output.
func printRequest(t *testing.T, req control.UnaryRequest) string {
	buf, err := json.Marshal(req)
	if err != nil {
		t.Fatalf("unable to print %+v: %s", req, err)
	}
	return fmt.Sprintf("%T-%s", req, string(buf))
}

// bridgeConnInvoker is a temporary bridge between old-style client.Connection
// requests and new-style control API requests. It is intended to ease transition
// to the new control API without requiring a complete rewrite of all tests.
type bridgeConnInvoker struct {
	control.MockInvoker
	t        *testing.T
	conn     *testConn
	caBundle []byte // what PoolGetCA reports
}

func (bci *bridgeConnInvoker) InvokeUnaryRPC(ctx context.Context, uReq control.UnaryRequest) (*control.UnaryResponse, error) {
	// Use the testConn to fill out the calls slice for compatibility
	// with old-style Connection tests.
	bci.conn.appendInvocation(printRequest(bci.t, uReq))

	// Synthesize a response as necessary. The dmg command tests
	// that interact with the MS will need a valid-ish MS response
	// in order to avoid failing response validation.
	resp := &control.UnaryResponse{}
	switch req := uReq.(type) {
	case *control.PoolCreateReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolCreateResp{
			TierBytes: []uint64{0},
			TgtRanks:  []uint32{0},
		})
	case *control.PoolDestroyReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolDestroyResp{})
	case *control.PoolEvictReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolEvictResp{})
	case *control.PoolSetPropReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolSetPropResp{})
	case *control.PoolGetPropReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolGetPropResp{
			Properties: []*mgmtpb.PoolProperty{
				{
					Number: 1,
					Value: &mgmtpb.PoolProperty_Strval{
						Strval: "foo",
					},
				},
			},
		})
	case *control.SystemStopReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemStopResp{})
	case *control.SystemStartReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemStartResp{})
	case *control.SystemEraseReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemEraseResp{})
	case *control.SystemInitializeReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemInitializeResp{})
	case *control.SystemExtendReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemExtendResp{})
	case *control.SystemExcludeReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemExcludeResp{})
	case *control.SystemDrainReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemDrainResp{})
	case *control.SystemQueryReq:
		if req.FailOnUnavailable {
			resp = control.MockMSResponse("", system.ErrRaftUnavail, nil)
			break
		}
		// Include excluded members for the ranks exercised by storage
		// format --replace --rank tests so checkReplaceRank() finds them.
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemQueryResp{
			Members: []*mgmtpb.SystemMember{
				{Rank: 0, State: "excluded"},
				{Rank: 5, State: "excluded"},
			},
		})
	case *control.SystemCleanupReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemCleanupResp{})
	case *control.LeaderQueryReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.LeaderQueryResp{})
	case *control.ListPoolsReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.ListPoolsResp{})
	case *control.ContSetOwnerReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.PoolQueryReq:
		// Include a DONE rebuild status so that --wait cases terminate on
		// the first poll without needing per-test mock customization.
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolQueryResp{
			Rebuild: &mgmtpb.PoolRebuildStatus{
				State: mgmtpb.PoolRebuildStatus_DONE,
			},
		})
	case *control.PoolQueryTargetReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolQueryTargetResp{})
	case *control.PoolUpgradeReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.PoolGetACLReq, *control.PoolOverwriteACLReq,
		*control.PoolUpdateACLReq, *control.PoolDeleteACLReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.ACLResp{})
	case *control.PoolGetCAReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolGetCAResp{PoolUuid: test.MockUUID(), CaBundle: bci.caBundle})
	case *control.PoolAddCAReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolAddCAResp{PoolUuid: test.MockUUID()})
	case *control.PoolRemoveCAReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolRemoveCAResp{PoolUuid: test.MockUUID()})
	case *control.PoolGetCertWatermarksReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolGetCertWatermarksResp{PoolUuid: test.MockUUID()})
	case *control.PoolRevokeClientReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolRevokeClientResp{
			PoolUuid:         test.MockUUID(),
			WatermarkRfc3339: time.Now().UTC().Format(time.RFC3339),
		})
	case *control.PoolRanksReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolRanksResp{})
	case *control.PoolDiscardReq:
		pbResp := &mgmtpb.PoolDiscardResp{}
		for _, rank := range ranklist.RankSetFromRanks(req.Ranks).Ranks() {
			pbResp.Results = append(pbResp.Results, &mgmtpb.PoolDiscardResp_RankResult{
				Rank:    uint32(rank),
				Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED,
			})
		}
		resp = control.MockMSResponse("", nil, pbResp)
	case *control.PoolDiscardQueryReq:
		pbResp := &mgmtpb.PoolDiscardQueryResp{}
		for _, rank := range ranklist.RankSetFromRanks(req.Ranks).Ranks() {
			pbResp.States = append(pbResp.States, &mgmtpb.PoolDiscardQueryResp_RankState{
				Rank: uint32(rank),
			})
		}
		resp = control.MockMSResponse("", nil, pbResp)
	case *control.PoolExtendReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.PoolExtendResp{})
	case *control.PoolRebuildManageReq:
		if req.OpCode == control.PoolRebuildOpCodeStart {
			resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
		} else if req.OpCode == control.PoolRebuildOpCodeStop {
			resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
		}
	case *control.SystemRebuildManageReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemRebuildManageResp{})
	case *control.SystemSelfHealEvalReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckEnableReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckDisableReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckStartReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckStopReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckQueryReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.CheckQueryResp{})
	case *control.SystemCheckGetPolicyReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.CheckGetPolicyResp{})
	case *control.SystemCheckSetPolicyReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemCheckRepairReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemSetAttrReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemGetAttrReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemGetAttrResp{})
	case *control.SystemSetPropReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.DaosResp{})
	case *control.SystemGetPropReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.SystemGetPropResp{})
	case *control.GetAttachInfoReq:
		resp = control.MockMSResponse("", nil, &mgmtpb.GetAttachInfoResp{})
	case *control.NetworkScanReq:
		resp = &control.UnaryResponse{
			Responses: []*control.HostResponse{
				{
					Addr: "host1",
					Message: &ctlpb.NetworkScanResp{
						Interfaces: []*ctlpb.FabricInterface{
							{
								Provider:    "test-provider",
								Device:      "test-device",
								Netdevclass: uint32(hardware.Infiniband),
							},
						},
						Numacount:    1,
						Corespernuma: 2,
					},
				},
			},
		}
	case *control.StorageScanReq:
		resp = &control.UnaryResponse{
			Responses: []*control.HostResponse{
				{
					Addr: "host1",
					Message: &ctlpb.StorageScanResp{
						Scm: &ctlpb.ScanScmResp{
							Namespaces: []*ctlpb.ScmNamespace{
								{},
							},
						},
						Nvme: &ctlpb.ScanNvmeResp{
							Ctrlrs: []*ctlpb.NvmeController{
								{PciAddr: "0000:80:0.0"},
							},
						},
						SysMemInfo: &ctlpb.SysMemInfo{
							HugepageSizeKb: 2048,
						},
					},
				},
			},
		}
	}

	return resp, nil
}

func runCmdTest(t *testing.T, cmd, expectedCalls string, expectedErr error) {
	t.Helper()
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	ctlClient := control.DefaultMockInvoker(log)
	conn := newTestConn(t)
	bridge := &bridgeConnInvoker{
		MockInvoker: *ctlClient,
		t:           t,
		conn:        conn,
	}
	err := runCmd(t, cmd, log, bridge)
	if err != expectedErr {
		if expectedErr == nil {
			t.Fatalf("expected nil error, got %+v", err)
		}

		if err == nil {
			t.Fatalf("expected err '%v', got nil", expectedErr)
		}

		testExpectedError(t, expectedErr, err)
		return
	}
	if diff := cmp.Diff(expectedCalls, strings.Join(conn.called, " ")); diff != "" {
		t.Fatalf("unexpected function calls (-want, +got):\n%s\n", diff)
	}
}

func runCmdTests(t *testing.T, cmdTests []cmdTest) {
	t.Helper()

	for _, st := range cmdTests {
		t.Run(st.name, func(t *testing.T) {
			runCmdTest(t, st.cmd, st.expectedCalls, st.expectedErr)
		})
	}
}

func TestBadCommand(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	var opts cliOptions
	err := parseOpts([]string{"foo"}, &opts, nil, log)
	testExpectedError(t, fmt.Errorf("Unknown command `foo'"), err)
}

func TestNoCommand(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	var opts cliOptions
	err := parseOpts([]string{}, &opts, nil, log)
	testExpectedError(t, fmt.Errorf("Please specify one command"), err)
}
