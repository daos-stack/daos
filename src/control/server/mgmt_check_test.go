//
// (C) Copyright 2023 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"
	"net"
	"sort"
	"testing"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	uuid "github.com/google/uuid"
	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"

	"github.com/daos-stack/daos/src/control/build"
	chkpb "github.com/daos-stack/daos/src/control/common/proto/chk"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	sharedpb "github.com/daos-stack/daos/src/control/common/proto/shared"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/system"
	"github.com/daos-stack/daos/src/control/system/checker"
	"github.com/daos-stack/daos/src/control/system/raft"
)

var defaultPolicies = mergeTestPolicies(testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_DEFAULT),
	[]*mgmtpb.CheckInconsistPolicy{{
		InconsistCas: chkpb.CheckInconsistClass_CIC_DTX_ORPHAN,
		InconsistAct: chkpb.CheckInconsistAction_CIA_INTERACT,
	}})

func testPoliciesWithAction(action chkpb.CheckInconsistAction) []*mgmtpb.CheckInconsistPolicy {
	policies := make([]*mgmtpb.CheckInconsistPolicy, 0, len(chkpb.CheckInconsistClass_name))

	for cls := range chkpb.CheckInconsistClass_name {
		checkCls := chkpb.CheckInconsistClass(cls)
		if checkCls == chkpb.CheckInconsistClass_CIC_NONE || checkCls == chkpb.CheckInconsistClass_CIC_UNKNOWN {
			continue
		}
		policies = append(policies, &mgmtpb.CheckInconsistPolicy{
			InconsistCas: checkCls,
			InconsistAct: action,
		})
	}

	sort.Slice(policies, func(i, j int) bool { return policies[i].InconsistCas < policies[j].InconsistCas })
	return policies
}

func testSvcWithMemberState(t *testing.T, log logging.Logger, state system.MemberState, testPoolUUIDs []string) *mgmtSvc {
	t.Helper()

	t.Logf("creating a test MS with member state %s", state)

	svc := newTestMgmtSvc(t, log)
	addTestPools(t, svc.sysdb, testPoolUUIDs...)

	updateTestMemberState(t, svc, state)
	return svc
}

func updateTestMemberState(t *testing.T, svc *mgmtSvc, state system.MemberState) {
	members, err := svc.sysdb.AllMembers()
	if err != nil {
		t.Fatal(err)
	}
	for _, m := range members {
		m.State = state
		if err := svc.sysdb.UpdateMember(m); err != nil {
			t.Fatal(err)
		}
	}
}

func testSvcCheckerEnabled(t *testing.T, log logging.Logger, state system.MemberState, testPoolUUIDs []string) *mgmtSvc {
	t.Helper()

	svc := testSvcWithMemberState(t, log, state, testPoolUUIDs)
	if err := svc.enableChecker(); err != nil {
		t.Fatal(err)
	}
	return svc
}

func testPoolUUIDs(numTestPools int) []string {
	uuids := []string{}
	for i := 0; i < numTestPools; i++ {
		uuids = append(uuids, test.MockPoolUUID(int32(i+1)).String())
	}
	return uuids
}

func mergeTestPolicies(current, merge []*mgmtpb.CheckInconsistPolicy) []*mgmtpb.CheckInconsistPolicy {
	polMap := make(policyMap)
	for _, cur := range current {
		polMap[cur.InconsistCas] = cur
	}
	for _, toMerge := range merge {
		polMap[toMerge.InconsistCas] = toMerge
	}
	return polMap.ToSlice()
}

func TestServer_mgmtSvc_SystemCheckStart(t *testing.T) {
	specificPolicies := []*mgmtpb.CheckInconsistPolicy{
		{
			InconsistCas: chkpb.CheckInconsistClass_CIC_DTX_ORPHAN,
			InconsistAct: chkpb.CheckInconsistAction_CIA_COMMIT,
		},
		{
			InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
			InconsistAct: chkpb.CheckInconsistAction_CIA_IGNORE,
		},
		{
			InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
			InconsistAct: chkpb.CheckInconsistAction_CIA_INTERACT,
		},
	}
	testPolicies := testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_INTERACT)

	uuids := testPoolUUIDs(3)
	testFindings := func(act chkpb.CheckInconsistAction) []*checker.Finding {
		findings := []*checker.Finding{}
		for i, uuid := range uuids {
			f := &checker.Finding{CheckReport: chkpb.CheckReport{
				Seq:      uint64(i + 1),
				PoolUuid: uuid,
				Action:   act,
			}}
			findings = append(findings, f)
		}
		return findings
	}

	defaultTestFindings := func() []*checker.Finding {
		return testFindings(chkpb.CheckInconsistAction_CIA_TRUST_MS)
	}

	actionTestFindings := func(act chkpb.CheckInconsistAction, idx ...int) []*checker.Finding {
		findings := defaultTestFindings()
		for _, i := range idx {
			t.Logf("findings[%d].Action: %s -> %s", i, findings[i].Action, act)
			findings[i].Action = act
		}
		t.Logf("findings: %+v", findings)
		return findings
	}

	interactTestFindings := func(idx ...int) []*checker.Finding {
		return actionTestFindings(chkpb.CheckInconsistAction_CIA_INTERACT, idx...)
	}

	staleTestFindings := func(idx ...int) []*checker.Finding {
		return actionTestFindings(chkpb.CheckInconsistAction_CIA_STALE, idx...)
	}

	createMSWithFindings := func(t *testing.T, log logging.Logger, findings []*checker.Finding) *mgmtSvc {
		svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
		if err := svc.setCheckerPolicyMap(testPolicies); err != nil {
			t.Fatal(err)
		}
		for _, f := range findings {
			if err := svc.sysdb.AddCheckerFinding(f); err != nil {
				t.Fatal(err)
			}
		}
		return svc
	}

	for name, tc := range map[string]struct {
		createMS    func(*testing.T, logging.Logger) *mgmtSvc
		mic         *control.MockInvokerConfig
		req         *mgmtpb.CheckStartReq
		expResp     *mgmtpb.CheckStartResp
		expErr      error
		expFindings []*checker.Finding
		expPolicies []*mgmtpb.CheckInconsistPolicy
	}{
		"checker is not enabled": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, log, system.MemberStateStopped, uuids)
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad member states": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateJoined, uuids)
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expErr: errors.New("expected states"),
		},
		"corrupted policy map": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				if err := system.SetMgmtProperty(svc.sysdb, checkerPoliciesKey, "garbage"); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expErr: errors.New("unmarshal checker policies"),
		},
		"gRPC fails": {
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("mock gRPC"),
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expErr:      errors.New("mock gRPC"),
			expFindings: defaultTestFindings(),
			expPolicies: testPolicies,
		},
		"request failed": {
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{StartResp: &mgmtpb.CheckStartResp{Status: int32(daos.MiscError)}},
				}),
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.CheckStartResp{Status: int32(daos.MiscError)},
			expFindings: defaultTestFindings(),
			expPolicies: testPolicies,
		},
		"no reset": {
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.CheckStartResp{},
			expFindings: defaultTestFindings(),
			expPolicies: testPolicies,
		},
		"reset": {
			req: &mgmtpb.CheckStartReq{
				Sys:   "daos_server",
				Flags: uint32(chkpb.CheckFlag_CF_RESET),
			},
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{StartResp: &mgmtpb.CheckStartResp{
						Status: 1,
					}},
				}),
			},
			expResp:     &mgmtpb.CheckStartResp{},
			expFindings: []*checker.Finding{},
			expPolicies: testPolicies,
		},
		"reset specific pools": {
			req: &mgmtpb.CheckStartReq{
				Sys:   "daos_server",
				Flags: uint32(chkpb.CheckFlag_CF_RESET),
				Uuids: []string{uuids[0], uuids[2]},
			},
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{StartResp: &mgmtpb.CheckStartResp{
						Status: 1,
					}},
				}),
			},
			expResp: &mgmtpb.CheckStartResp{},
			expFindings: []*checker.Finding{
				defaultTestFindings()[1],
			},
			expPolicies: testPolicies,
		},
		"no policy map": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.CheckStartResp{},
			expPolicies: defaultPolicies,
		},
		"req policies": {
			req: &mgmtpb.CheckStartReq{
				Sys:      "daos_server",
				Policies: specificPolicies,
			},
			expResp:     &mgmtpb.CheckStartResp{},
			expPolicies: mergeTestPolicies(testPolicies, specificPolicies),
		},
		"interactive findings removed for all pools": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return createMSWithFindings(t, log, interactTestFindings(0, 2))
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.CheckStartResp{}, // non-reset
			expPolicies: testPolicies,
			expFindings: []*checker.Finding{
				defaultTestFindings()[1], // non-interactive is left alone
			},
		},
		"interactive findings stale for unspecified pool": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return createMSWithFindings(t, log, interactTestFindings(0, 2))
			},
			req: &mgmtpb.CheckStartReq{
				Sys:   "daos_server",
				Uuids: []string{uuids[0]},
			},
			expResp:     &mgmtpb.CheckStartResp{}, // non-reset
			expPolicies: testPolicies,
			expFindings: []*checker.Finding{
				defaultTestFindings()[1], // non-interactive is left alone
				// interactive for unspecified pool is marked stale and re-annotated
				checker.AnnotateFinding(testFindings(chkpb.CheckInconsistAction_CIA_STALE)[2]),
			},
		},
		"stale findings removed for all pools": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return createMSWithFindings(t, log, staleTestFindings(0, 2))
			},
			req: &mgmtpb.CheckStartReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.CheckStartResp{}, // non-reset
			expPolicies: testPolicies,
			expFindings: []*checker.Finding{
				defaultTestFindings()[1], // non-stale is left alone
			},
		},
		"stale finding ignored for unspecified pool": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return createMSWithFindings(t, log, staleTestFindings(0, 2))
			},
			req: &mgmtpb.CheckStartReq{
				Sys:   "daos_server",
				Uuids: []string{uuids[0]},
			},
			expResp:     &mgmtpb.CheckStartResp{}, // non-reset
			expPolicies: testPolicies,
			expFindings: []*checker.Finding{
				defaultTestFindings()[1],                              // non-stale is left alone
				testFindings(chkpb.CheckInconsistAction_CIA_STALE)[2], // stale for unspecified pool remains
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					return createMSWithFindings(t, log, defaultTestFindings())
				}
			}
			svc := tc.createMS(t, log)

			if tc.mic == nil {
				tc.mic = &control.MockInvokerConfig{
					UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
						Resp: &mgmtpb.CheckLeaderResp_StartResp{StartResp: &mgmtpb.CheckStartResp{}},
					}),
				}
			}
			svc.rpcClient = control.NewMockInvoker(log, tc.mic)

			resp, err := svc.SystemCheckStart(test.Context(t), tc.req)

			test.CmpErr(t, tc.expErr, err)

			if diff := cmp.Diff(tc.expResp, resp, cmpopts.IgnoreUnexported(mgmtpb.CheckStartResp{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}

			if tc.expFindings != nil {
				findings, err := svc.sysdb.GetCheckerFindings()
				sort.Slice(findings, func(i, j int) bool {
					return findings[i].Seq < findings[j].Seq
				})
				test.CmpErr(t, nil, err)
				if diff := cmp.Diff(tc.expFindings, findings, cmpopts.IgnoreUnexported(chkpb.CheckReport{})); diff != "" {
					t.Fatalf("want-, got+:\n%s", diff)
				}
			}

			if tc.expPolicies == nil {
				return
			}

			// last used policies should be set
			lastPM, err := svc.getLastPoliciesUsed()
			if err != nil {
				t.Fatal(err)
			}
			lastPol := lastPM.ToSlice()
			if diff := cmp.Diff(tc.expPolicies, lastPol, cmpopts.IgnoreUnexported(mgmtpb.CheckInconsistPolicy{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckStop(t *testing.T) {
	for name, tc := range map[string]struct {
		createMS func(*testing.T, logging.Logger) *mgmtSvc
		mic      *control.MockInvokerConfig
		req      *mgmtpb.CheckStopReq
		expResp  *mgmtpb.CheckStopResp
		expErr   error
	}{
		"checker is not enabled": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, log, system.MemberStateStopped, testPoolUUIDs(3))
			},
			req: &mgmtpb.CheckStopReq{
				Sys: "daos_server",
			},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad member states": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateJoined, testPoolUUIDs(3))
			},
			req: &mgmtpb.CheckStopReq{
				Sys: "daos_server",
			},
			expErr: errors.New("expected states"),
		},
		"gRPC fails": {
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("mock gRPC"),
			},
			req: &mgmtpb.CheckStopReq{
				Sys: "daos_server",
			},
			expErr: errors.New("mock gRPC"),
		},
		"response returned": {
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StopResp{StopResp: &mgmtpb.CheckStopResp{Status: int32(daos.MiscError)}},
				}),
			},
			req: &mgmtpb.CheckStopReq{
				Sys: "daos_server",
			},
			expResp: &mgmtpb.CheckStopResp{Status: int32(daos.MiscError)},
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					return createMSMultiInCheckerMode(t, log, 3)
				}
			}
			svc := tc.createMS(t, log)

			if tc.mic == nil {
				tc.mic = &control.MockInvokerConfig{
					UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
						Resp: &mgmtpb.CheckLeaderResp_StopResp{StopResp: &mgmtpb.CheckStopResp{}},
					}),
				}
			}
			svc.rpcClient = control.NewMockInvoker(log, tc.mic)

			resp, err := svc.SystemCheckStop(test.Context(t), tc.req)

			test.CmpErr(t, tc.expErr, err)

			if diff := cmp.Diff(tc.expResp, resp, cmpopts.IgnoreUnexported(mgmtpb.CheckStopResp{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckGetPolicy(t *testing.T) {
	uuids := testPoolUUIDs(4)

	for name, tc := range map[string]struct {
		createMS func(*testing.T, logging.Logger) *mgmtSvc
		req      *mgmtpb.CheckGetPolicyReq
		expResp  *mgmtpb.CheckGetPolicyResp
		expErr   error
	}{
		"not MS replica": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, log)
				svc.sysdb = raft.MockDatabaseWithCfg(t, log, &raft.DatabaseConfig{
					SystemName: build.DefaultSystemName,
					Replicas:   []*net.TCPAddr{{IP: net.IP{111, 222, 1, 1}}},
				})
				return svc
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expErr: errors.New("replica"),
		},
		"checker is not enabled": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, log, system.MemberStateCheckerStarted, uuids)
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad member states": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateJoined, uuids)
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expErr: errors.New("expected states"),
		},
		"corrupted policy map": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				if err := system.SetMgmtProperty(svc.sysdb, checkerPoliciesKey, "garbage"); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expErr: errors.New("unmarshal checker policies"),
		},
		"default policies": {
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: defaultPolicies,
			},
		},
		"requested classes": {
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
				Classes: []chkpb.CheckInconsistClass{
					chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
					chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
				},
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: []*mgmtpb.CheckInconsistPolicy{
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
						InconsistAct: chkpb.CheckInconsistAction_CIA_DEFAULT,
					},
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
						InconsistAct: chkpb.CheckInconsistAction_CIA_DEFAULT,
					},
				},
			},
		},
		"non-default policies": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				if err := svc.setCheckerPolicyMap(testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_INTERACT)); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_INTERACT),
			},
		},
		"latest policy": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				latestPolicies := testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_TRUST_MS)
				if err := svc.setLastPoliciesUsed(latestPolicies); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys:      "daos_server",
				LastUsed: true,
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_TRUST_MS),
			},
		},
		"no latest policy saved": {
			req: &mgmtpb.CheckGetPolicyReq{
				Sys:      "daos_server",
				LastUsed: true,
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: defaultPolicies,
			},
		},
		"latest policy with requested classes": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				latestPolicies := testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_TRUST_MS)
				if err := svc.setLastPoliciesUsed(latestPolicies); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: &mgmtpb.CheckGetPolicyReq{
				Sys: "daos_server",
				Classes: []chkpb.CheckInconsistClass{
					chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
					chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
				},
				LastUsed: true,
			},
			expResp: &mgmtpb.CheckGetPolicyResp{
				Policies: []*mgmtpb.CheckInconsistPolicy{
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
						InconsistAct: chkpb.CheckInconsistAction_CIA_TRUST_MS,
					},
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
						InconsistAct: chkpb.CheckInconsistAction_CIA_TRUST_MS,
					},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					return testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				}
			}
			svc := tc.createMS(t, log)

			resp, err := svc.SystemCheckGetPolicy(test.Context(t), tc.req)

			test.CmpErr(t, tc.expErr, err)

			if diff := cmp.Diff(tc.expResp, resp, cmpopts.IgnoreUnexported(mgmtpb.CheckGetPolicyResp{}, mgmtpb.CheckInconsistPolicy{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckSetPolicy(t *testing.T) {
	uuids := testPoolUUIDs(4)
	interactReq := &mgmtpb.CheckSetPolicyReq{
		Sys:      "daos_server",
		Policies: testPoliciesWithAction(chkpb.CheckInconsistAction_CIA_INTERACT),
	}

	for name, tc := range map[string]struct {
		createMS    func(*testing.T, logging.Logger) *mgmtSvc
		mic         *control.MockInvokerConfig
		req         *mgmtpb.CheckSetPolicyReq
		expResp     *mgmtpb.DaosResp
		expErr      error
		expPolicies []*mgmtpb.CheckInconsistPolicy
	}{
		"not MS replica": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, log)
				svc.sysdb = raft.MockDatabaseWithCfg(t, log, &raft.DatabaseConfig{
					SystemName: build.DefaultSystemName,
					Replicas:   []*net.TCPAddr{{IP: net.IP{111, 222, 1, 1}}},
				})
				return svc
			},
			req:    interactReq,
			expErr: errors.New("replica"),
		},
		"checker is not enabled": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, log, system.MemberStateCheckerStarted, uuids)
			},
			req:    interactReq,
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad member states": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateJoined, uuids)
			},
			req:    interactReq,
			expErr: errors.New("expected states"),
		},
		"corrupted policy map": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				if err := system.SetMgmtProperty(svc.sysdb, checkerPoliciesKey, "garbage"); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req:    interactReq,
			expErr: errors.New("unmarshal checker policies"),
		},
		"no policies in request": {
			req: &mgmtpb.CheckSetPolicyReq{
				Sys: "daos_server",
			},
			expResp:     &mgmtpb.DaosResp{},
			expPolicies: defaultPolicies,
		},
		"reset orphan DTX policy to interactive": {
			req: &mgmtpb.CheckSetPolicyReq{
				Sys: "daos_server",
				Policies: []*mgmtpb.CheckInconsistPolicy{{
					InconsistCas: chkpb.CheckInconsistClass_CIC_DTX_ORPHAN,
					InconsistAct: chkpb.CheckInconsistAction_CIA_DEFAULT,
				}},
			},
			expResp:     &mgmtpb.DaosResp{},
			expPolicies: defaultPolicies,
		},
		"set all policies": {
			req:         interactReq,
			expResp:     &mgmtpb.DaosResp{},
			expPolicies: interactReq.Policies,
		},
		"set single policy": {
			req: &mgmtpb.CheckSetPolicyReq{
				Sys: "daos_server",
				Policies: []*mgmtpb.CheckInconsistPolicy{
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
						InconsistAct: chkpb.CheckInconsistAction_CIA_TRUST_MS,
					},
				},
			},
			expResp: &mgmtpb.DaosResp{},
			expPolicies: mergeTestPolicies(defaultPolicies,
				[]*mgmtpb.CheckInconsistPolicy{
					{
						InconsistCas: chkpb.CheckInconsistClass_CIC_CONT_NONEXIST_ON_PS,
						InconsistAct: chkpb.CheckInconsistAction_CIA_TRUST_MS,
					},
				}),
		},
		"gRPC fails": {
			req: interactReq,
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("mock gRPC"),
			},
			expErr: errors.New("mock gRPC"),
		},
		"bad gRPC status": {
			req: interactReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_DaosResp{DaosResp: &mgmtpb.DaosResp{Status: int32(daos.IOError)}},
				}),
			},
			expErr: daos.IOError,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					return testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				}
			}
			svc := tc.createMS(t, log)

			if tc.mic == nil {
				tc.mic = &control.MockInvokerConfig{
					UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
						Resp: &mgmtpb.CheckLeaderResp_DaosResp{DaosResp: &mgmtpb.DaosResp{}},
					}),
				}
			}
			svc.rpcClient = control.NewMockInvoker(log, tc.mic)

			resp, err := svc.SystemCheckSetPolicy(test.Context(t), tc.req)

			test.CmpErr(t, tc.expErr, err)
			if diff := cmp.Diff(tc.expResp, resp, cmpopts.IgnoreUnexported(mgmtpb.DaosResp{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}

			if tc.expPolicies == nil {
				return
			}

			policies, err := svc.getCheckerPolicyMap()
			if err != nil {
				t.Fatal(err)
			}
			if diff := cmp.Diff(tc.expPolicies, policies.ToSlice(), cmpopts.IgnoreUnexported(mgmtpb.CheckInconsistPolicy{})); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckQuery(t *testing.T) {
	uuids := testPoolUUIDs(3)
	testFindingsMS := []*chkpb.CheckReport{}
	testFindingsEngine := []*chkpb.CheckReport{}
	enginePools := []*mgmtpb.CheckQueryPool{}
	for i, uuid := range uuids {
		testFindingsMS = append(testFindingsMS, &chkpb.CheckReport{
			Seq:      uint64(i + 1),
			Class:    chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
			Action:   chkpb.CheckInconsistAction_CIA_TRUST_MS,
			PoolUuid: uuid,
		})

		testFindingsEngine = append(testFindingsEngine, &chkpb.CheckReport{
			Seq:      uint64(i + 1 + len(uuids)),
			Class:    chkpb.CheckInconsistClass_CIC_POOL_NONEXIST_ON_ENGINE,
			Action:   chkpb.CheckInconsistAction_CIA_TRUST_MS,
			PoolUuid: uuid,
		})

		enginePools = append(enginePools, &mgmtpb.CheckQueryPool{
			Uuid:   uuid,
			Status: chkpb.CheckPoolStatus(i),
			Phase:  chkpb.CheckScanPhase(i),
		})
	}

	checkLeaderRank := ranklist.Rank(0)

	defaultLeaderResp := func() *mgmtpb.CheckQueryResp {
		return &mgmtpb.CheckQueryResp{
			InsStatus: chkpb.CheckInstStatus_CIS_RUNNING,
			InsPhase:  chkpb.CheckScanPhase_CSP_AGGREGATION,
			Pools:     enginePools,
			Reports:   testFindingsEngine,
			Leader:    checkLeaderRank.Uint32(),
		}
	}

	for name, tc := range map[string]struct {
		createMS func(*testing.T, logging.Logger) *mgmtSvc
		mic      *control.MockInvokerConfig
		req      *mgmtpb.CheckQueryReq
		expResp  *mgmtpb.CheckQueryResp
		expErr   error
	}{
		"not MS replica": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, log)
				svc.sysdb = raft.MockDatabaseWithCfg(t, log, &raft.DatabaseConfig{
					SystemName: build.DefaultSystemName,
					Replicas:   []*net.TCPAddr{{IP: net.IP{111, 222, 1, 1}}},
				})
				return svc
			},
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expErr: errors.New("replica"),
		},
		"checker is not enabled": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, log, system.MemberStateCheckerStarted, uuids)
			},
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad member states": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, log, system.MemberStateJoined, uuids)
			},
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expErr: errors.New("expected states"),
		},
		"dRPC fails": {
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("mock gRPC"),
			},
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expErr: errors.New("mock gRPC"),
		},
		"success": {
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expResp: &mgmtpb.CheckQueryResp{
				InsStatus: chkpb.CheckInstStatus_CIS_RUNNING,
				InsPhase:  chkpb.CheckScanPhase_CSP_AGGREGATION,
				Pools:     enginePools,
				Reports:   append(testFindingsMS, testFindingsEngine...),
				Leader:    checkLeaderRank.Uint32(),
			},
		},
		"shallow": {
			req: &mgmtpb.CheckQueryReq{
				Sys:     "daos_server",
				Shallow: true,
			},
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expResp: &mgmtpb.CheckQueryResp{
				Reports: testFindingsMS,
				Leader:  checkLeaderRank.Uint32(),
			},
		},
		"request sequence numbers": {
			req: &mgmtpb.CheckQueryReq{
				Sys:  "daos_server",
				Seqs: []uint64{2, 3},
			},
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expResp: &mgmtpb.CheckQueryResp{
				Reports: []*chkpb.CheckReport{
					testFindingsMS[1],
					testFindingsMS[2],
				},
				Leader: checkLeaderRank.Uint32(),
			},
		},
		"request invalid sequence number": {
			req: &mgmtpb.CheckQueryReq{
				Sys:  "daos_server",
				Seqs: []uint64{2, 3, 25},
			},
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expErr: errors.New("not found"),
		},
		"request all uuids": {
			req: &mgmtpb.CheckQueryReq{
				Sys:   "daos_server",
				Uuids: uuids,
			},
			expResp: &mgmtpb.CheckQueryResp{
				InsStatus: chkpb.CheckInstStatus_CIS_RUNNING,
				InsPhase:  chkpb.CheckScanPhase_CSP_AGGREGATION,
				Pools:     enginePools,
				Reports:   append(testFindingsMS, testFindingsEngine...),
				Leader:    checkLeaderRank.Uint32(),
			},
		},
		"filter uuids": {
			req: &mgmtpb.CheckQueryReq{
				Sys:   "daos_server",
				Uuids: []string{uuids[0], uuids[2]},
			},
			expResp: &mgmtpb.CheckQueryResp{
				InsStatus: chkpb.CheckInstStatus_CIS_RUNNING,
				InsPhase:  chkpb.CheckScanPhase_CSP_AGGREGATION,
				Pools:     enginePools,
				Reports: []*chkpb.CheckReport{
					testFindingsMS[0],
					testFindingsMS[2],
					testFindingsEngine[0],
					testFindingsEngine[2],
				},
				Leader: checkLeaderRank.Uint32(),
			},
		},
		"check leader rank not set": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
				for _, f := range testFindingsMS {
					if err := svc.sysdb.AddCheckerFinding(&checker.Finding{CheckReport: *f}); err != nil {
						t.Fatalf("unable to add finding %+v: %s", f, err.Error())
					}
				}
				return svc
			},
			req: &mgmtpb.CheckQueryReq{
				Sys: "daos_server",
			},
			expResp: &mgmtpb.CheckQueryResp{
				Leader:    0, // selects a local MS leader rank
				InsStatus: chkpb.CheckInstStatus_CIS_RUNNING,
				InsPhase:  chkpb.CheckScanPhase_CSP_AGGREGATION,
				Pools:     enginePools,
				Reports:   append(testFindingsMS, testFindingsEngine...),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
					for _, f := range testFindingsMS {
						if err := svc.sysdb.AddCheckerFinding(&checker.Finding{CheckReport: *f}); err != nil {
							t.Fatalf("unable to add finding %+v: %s", f, err.Error())
						}
					}
					if err := svc.setCheckerLeaderRank(checkLeaderRank); err != nil {
						t.Fatalf("unable to set check leader rank: %s", err.Error())
					}
					return svc
				}
			}
			svc := tc.createMS(t, log)

			if tc.mic == nil {
				tc.mic = &control.MockInvokerConfig{
					UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
						Resp: &mgmtpb.CheckLeaderResp_QueryResp{QueryResp: defaultLeaderResp()},
					}),
				}
			}
			svc.rpcClient = control.NewMockInvoker(log, tc.mic)

			resp, err := svc.SystemCheckQuery(test.Context(t), tc.req)

			test.CmpErr(t, tc.expErr, err)
			if diff := cmp.Diff(tc.expResp, resp,
				cmpopts.IgnoreUnexported(
					mgmtpb.CheckQueryResp{},
					mgmtpb.CheckQueryPool{},
					chkpb.CheckReport{}),
			); diff != "" {
				t.Fatalf("want-, got+:\n%s", diff)
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckEngineReport(t *testing.T) {
	uuids := testPoolUUIDs(5)

	lossReport := &chkpb.CheckReport{
		Seq:      14,
		Class:    chkpb.CheckInconsistClass_CIC_ENGINE_LOST,
		Action:   chkpb.CheckInconsistAction_CIA_DISCARD,
		PoolUuid: uuids[0],
	}
	validReport := &chkpb.CheckReport{
		Seq:      13,
		Class:    chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
		Action:   chkpb.CheckInconsistAction_CIA_TRUST_MS,
		PoolUuid: uuids[0],
	}

	for name, tc := range map[string]struct {
		createMS      func(*testing.T, logging.Logger) *mgmtSvc
		req           *sharedpb.CheckReportReq
		expErr        error
		expResp       *sharedpb.CheckReportResp
		expReportInDB bool
	}{
		"nil request": {
			expErr: daos.InvalidInput,
		},
		"nil report": {
			req:    &sharedpb.CheckReportReq{},
			expErr: daos.InvalidInput,
		},
		"not leader": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := testSvcCheckerEnabled(t, l, system.MemberStateCheckerStarted, uuids)
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req: &sharedpb.CheckReportReq{
				Report: validReport,
			},
			expErr: &system.ErrNotLeader{},
		},
		"not checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return newTestMgmtSvcMulti(t, l, 3, true)
			},
			req: &sharedpb.CheckReportReq{
				Report: validReport,
			},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"engine loss before administrative exclusion": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, l, system.MemberStateStopped, uuids)
			},
			req:           &sharedpb.CheckReportReq{Report: lossReport},
			expReportInDB: true,
			expResp:       &sharedpb.CheckReportResp{},
		},
		"ordinary report with stopped member": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return testSvcCheckerEnabled(t, l, system.MemberStateStopped, uuids)
			},
			req:    &sharedpb.CheckReportReq{Report: validReport},
			expErr: errors.New("expected states"),
		},
		"engine loss outside checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return testSvcWithMemberState(t, l, system.MemberStateStopped, uuids)
			},
			req:    &sharedpb.CheckReportReq{Report: lossReport},
			expErr: checker.FaultCheckerNotEnabled,
		},
		"bad pool UUID": {
			req: &sharedpb.CheckReportReq{
				Report: &chkpb.CheckReport{
					Seq:      13,
					Class:    chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
					Action:   chkpb.CheckInconsistAction_CIA_TRUST_MS,
					PoolUuid: "junk",
				},
			},
			expErr: daos.InvalidInput,
		},
		"success": {
			req: &sharedpb.CheckReportReq{
				Report: validReport,
			},
			expReportInDB: true,
			expResp:       &sharedpb.CheckReportResp{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, log logging.Logger) *mgmtSvc {
					svc := testSvcCheckerEnabled(t, log, system.MemberStateCheckerStarted, uuids)
					return svc
				}
			}
			svc := tc.createMS(t, log)

			resp, err := svc.SystemCheckEngineReport(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckReportResp", tc.expResp, resp, cmpopts.IgnoreUnexported(sharedpb.CheckReportResp{}))

			if tc.req == nil || tc.req.Report == nil {
				return
			}

			seq := tc.req.Report.Seq
			expReportErr := raft.ErrFindingNotFound(seq)
			if tc.expReportInDB {
				expReportErr = nil
			}

			_, reportErr := svc.sysdb.GetCheckerFinding(seq)
			test.CmpErr(t, expReportErr, reportErr)
		})
	}
}

func createMSMultiInCheckerMode(t *testing.T, log logging.Logger, nr int) *mgmtSvc {
	svc := newTestMgmtSvc(t, log)
	for i := 0; i < nr; i++ {
		svc.sysdb.AddMember(&system.Member{
			UUID: uuid.New(),
			Rank: ranklist.Rank(i),
			Addr: system.MockControlAddr(t, uint32(i)),
		})
	}
	updateTestMemberState(t, svc, system.MemberStateCheckerStarted)
	if err := svc.enableChecker(); err != nil {
		t.Fatal(err)
	}
	return svc
}

func TestServer_mgmtSvc_SystemCheckRepair(t *testing.T) {
	const testNumRanks = 5
	const testSeq = 0x1234

	validReq := &mgmtpb.CheckActReq{
		Sys: build.DefaultSystemName,
		Seq: testSeq,
		Act: chkpb.CheckInconsistAction_CIA_DISCARD,
	}

	testFinding := &checker.Finding{
		CheckReport: chkpb.CheckReport{
			Seq:    testSeq,
			Rank:   testNumRanks - 1,
			Action: chkpb.CheckInconsistAction_CIA_INTERACT,
			ActChoices: []chkpb.CheckInconsistAction{
				chkpb.CheckInconsistAction_CIA_TRUST_MS,
				chkpb.CheckInconsistAction_CIA_READD,
				chkpb.CheckInconsistAction_CIA_DISCARD,
			},
		},
	}

	for name, tc := range map[string]struct {
		createMS     func(*testing.T, logging.Logger) *mgmtSvc
		startFinding *checker.Finding
		grpcErr      error
		grpcResp     proto.Message
		req          *mgmtpb.CheckActReq
		expErr       error
		expResp      *mgmtpb.CheckActResp
		expFinding   *checker.Finding
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"not leader": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, testNumRanks)
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req:    validReq,
			expErr: &system.ErrNotLeader{},
		},
		"not checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvcMulti(t, l, testNumRanks, true)
				return svc
			},
			req:    validReq,
			expErr: checker.FaultCheckerNotEnabled,
		},
		"invalid seq num": {
			req: &mgmtpb.CheckActReq{
				Sys: validReq.Sys,
				Seq: validReq.Seq - 1,
				Act: validReq.Act,
			},
			expErr: errors.New("not found"),
		},
		"invalid action": {
			req: &mgmtpb.CheckActReq{
				Sys: validReq.Sys,
				Seq: validReq.Seq,
				Act: chkpb.CheckInconsistAction_CIA_INTERACT,
			},
			expErr: errors.New("invalid action"),
		},
		"finding has invalid rank": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return createMSMultiInCheckerMode(t, l, testNumRanks)
			},
			startFinding: &checker.Finding{
				CheckReport: chkpb.CheckReport{
					Seq:        testFinding.Seq,
					ActChoices: testFinding.ActChoices,
					Rank:       1234,
				},
			},
			req:    validReq,
			expErr: errors.New("unable to find member"),
		},
		"gRPC to engine fails": {
			grpcErr: errors.New("MockInvoker error"),
			req:     validReq,
			expErr:  errors.New("MockInvoker error"),
		},
		"status error": {
			req: validReq,
			grpcResp: &ctlpb.CheckEngineActResp{
				Rank: testFinding.Rank,
				Resp: &mgmtpb.CheckActResp{
					Status: daos.MiscError.Int32(),
				},
			},
			expResp: &mgmtpb.CheckActResp{
				Status: daos.MiscError.Int32(),
			},
		},
		"success": {
			req: validReq,
			grpcResp: &ctlpb.CheckEngineActResp{
				Rank: testFinding.Rank,
				Resp: &mgmtpb.CheckActResp{},
			},
			expResp: &mgmtpb.CheckActResp{},
			expFinding: &checker.Finding{
				CheckReport: chkpb.CheckReport{
					Seq:    testFinding.Seq,
					Rank:   testFinding.Rank,
					Action: validReq.Act, // action should be updated and choices cleared
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, l logging.Logger) *mgmtSvc {
					return createMSMultiInCheckerMode(t, l, testNumRanks)
				}
			}
			svc := tc.createMS(t, log)

			if tc.startFinding == nil {
				tc.startFinding = testFinding
			}
			if err := svc.sysdb.AddCheckerFinding(tc.startFinding); err != nil {
				t.Fatal(err)
			}

			svc.rpcClient = control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryError: tc.grpcErr,
				UnaryResponse: &control.UnaryResponse{
					Responses: []*control.HostResponse{
						{
							Message: tc.grpcResp,
						},
					},
				},
			})

			resp, err := svc.SystemCheckRepair(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckActResp", tc.expResp, resp, cmpopts.IgnoreUnexported(mgmtpb.CheckActResp{}))

			// Check state of finding in DB
			if tc.expFinding == nil {
				tc.expFinding = tc.startFinding
			}

			f, err := svc.sysdb.GetCheckerFinding(tc.expFinding.Seq)
			if err != nil {
				t.Fatal(err)
			}

			test.CmpAny(t, "updated finding", tc.expFinding, f, cmpopts.IgnoreUnexported(chkpb.CheckReport{}))
		})
	}
}

func addPS(t *testing.T, ctx context.Context, ms *mgmtSvc, ps *system.PoolService) *mgmtSvc {
	lock, lockCtx := getPoolLockCtx(t, ctx, ms.sysdb, ps.PoolUUID)
	if err := ms.sysdb.AddPoolService(lockCtx, ps); err != nil {
		t.Fatal(err)
	}
	lock.Release()
	return ms
}

func TestServer_mgmtSvc_SystemCheckRegPool(t *testing.T) {
	testNumRanks := 5
	testPoolUUID := uuid.New()
	testPS := &system.PoolService{
		PoolUUID:  testPoolUUID,
		PoolLabel: "test_label",
		State:     system.PoolServiceStateReady,
		Replicas:  ranklist.RanksFromUint32([]uint32{3, 5, 6}),
	}
	validReq := &sharedpb.CheckRegPoolReq{
		Seq:     0x1234,
		Uuid:    testPoolUUID.String(),
		Label:   "new_label",
		Svcreps: []uint32{3, 5, 7},
	}

	for name, tc := range map[string]struct {
		createMS  func(*testing.T, logging.Logger) *mgmtSvc
		updateCtx func(*testing.T, context.Context, *mgmtSvc) (context.Context, func())
		req       *sharedpb.CheckRegPoolReq
		expErr    error
		expResp   *sharedpb.CheckRegPoolResp
		expPS     *system.PoolService
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"not leader": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, testNumRanks)
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req:    validReq,
			expErr: &system.ErrNotLeader{},
		},
		"not checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvcMulti(t, l, testNumRanks, true)
				return svc
			},
			req:    validReq,
			expErr: checker.FaultCheckerNotEnabled,
		},
		"no pool UUID": {
			req: &sharedpb.CheckRegPoolReq{
				Seq:     validReq.Seq,
				Label:   validReq.Label,
				Svcreps: validReq.Svcreps,
			},
			expErr: daos.InvalidInput,
		},
		"invalid pool UUID": {
			req: &sharedpb.CheckRegPoolReq{
				Seq:     validReq.Seq,
				Uuid:    "'Twas brillig and the slithy toves",
				Label:   validReq.Label,
				Svcreps: validReq.Svcreps,
			},
			expErr: daos.InvalidInput,
		},
		"invalid pool label": {
			req: &sharedpb.CheckRegPoolReq{
				Seq:     validReq.Seq,
				Uuid:    validReq.Uuid,
				Label:   "???????????",
				Svcreps: validReq.Svcreps,
			},
			expErr: daos.InvalidInput,
		},
		"nil svc reps": {
			req: &sharedpb.CheckRegPoolReq{
				Seq:   validReq.Seq,
				Uuid:  validReq.Uuid,
				Label: validReq.Label,
			},
			expErr: daos.InvalidInput,
		},
		"empty svc reps": {
			req: &sharedpb.CheckRegPoolReq{
				Seq:     validReq.Seq,
				Uuid:    validReq.Uuid,
				Label:   validReq.Label,
				Svcreps: []uint32{},
			},
			expErr: daos.InvalidInput,
		},
		"get pool lock fails": {
			req: validReq,
			updateCtx: func(t *testing.T, ctx context.Context, ms *mgmtSvc) (context.Context, func()) {
				// Holding the lock for another pool UUID in the context will force a failure
				lock, badCtx := getPoolLockCtx(t, ctx, ms.sysdb, uuid.New())
				return badCtx, lock.Release
			},
			expErr: errors.New("failed to take pool lock"),
		},
		"register existing pool svc": {
			req:     validReq,
			expResp: &sharedpb.CheckRegPoolResp{},
			expPS: &system.PoolService{
				PoolUUID:  testPS.PoolUUID,
				PoolLabel: validReq.Label,
				State:     system.PoolServiceStateReady,
				Replicas:  ranklist.RanksFromUint32(validReq.Svcreps),
			},
		},
		"existing pool wants existing label": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				ms := createMSMultiInCheckerMode(t, l, testNumRanks)
				psList := []*system.PoolService{
					testPS,
					{
						PoolUUID:  uuid.New(),
						PoolLabel: validReq.Label,
					},
				}

				for _, ps := range psList {
					ms = addPS(t, context.Background(), ms, ps)
				}
				return ms
			},
			req:    validReq,
			expErr: daos.Exists,
			expPS:  testPS, // unchanged
		},
		"register new pool svc": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return createMSMultiInCheckerMode(t, l, testNumRanks)
			},
			req:     validReq,
			expResp: &sharedpb.CheckRegPoolResp{},
			expPS: &system.PoolService{
				PoolUUID:  testPS.PoolUUID,
				PoolLabel: validReq.Label,
				State:     system.PoolServiceStateReady,
				Replicas:  ranklist.RanksFromUint32(validReq.Svcreps),
			},
		},
		"new pool wants existing label": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				ms := createMSMultiInCheckerMode(t, l, testNumRanks)
				ps := &system.PoolService{
					PoolUUID:  uuid.New(),
					PoolLabel: validReq.Label,
				}

				return addPS(t, context.Background(), ms, ps)
			},
			req:    validReq,
			expErr: daos.Exists,
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, l logging.Logger) *mgmtSvc {
					ms := createMSMultiInCheckerMode(t, l, testNumRanks)
					return addPS(t, ctx, ms, testPS)
				}
			}
			svc := tc.createMS(t, log)

			if tc.updateCtx != nil {
				newCtx, cleanup := tc.updateCtx(t, ctx, svc)
				defer cleanup()
				ctx = newCtx
			}

			resp, err := svc.SystemCheckRegPool(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckRegPoolResp", tc.expResp, resp, cmpopts.IgnoreUnexported(sharedpb.CheckRegPoolResp{}))

			// Check that the requested pool service was updated (or not)
			if tc.expPS != nil {
				finalPS, err := svc.sysdb.FindPoolServiceByUUID(tc.expPS.PoolUUID)
				if err != nil {
					t.Fatal(err)
				}
				test.CmpAny(t, "checking pool service", tc.expPS, finalPS, cmpopts.IgnoreFields(system.PoolService{}, "LastUpdate"))
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckDeregPool(t *testing.T) {
	testNumRanks := 5
	testPoolUUID := uuid.New()
	testPS := &system.PoolService{
		PoolUUID:  testPoolUUID,
		PoolLabel: "test_label",
		State:     system.PoolServiceStateReady,
		Replicas:  ranklist.RanksFromUint32([]uint32{3, 5, 6}),
	}
	validReq := &sharedpb.CheckDeregPoolReq{
		Seq:  0x5678,
		Uuid: testPoolUUID.String(),
	}

	for name, tc := range map[string]struct {
		createMS      func(*testing.T, logging.Logger) *mgmtSvc
		updateCtx     func(*testing.T, context.Context, *mgmtSvc) (context.Context, func())
		req           *sharedpb.CheckDeregPoolReq
		expErr        error
		expResp       *sharedpb.CheckDeregPoolResp
		expPSNotExist bool
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"not leader": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, testNumRanks)
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req:           validReq,
			expErr:        &system.ErrNotLeader{},
			expPSNotExist: true, // wasn't created to begin with
		},
		"not checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvcMulti(t, l, testNumRanks, true)
				return svc
			},
			req:           validReq,
			expErr:        checker.FaultCheckerNotEnabled,
			expPSNotExist: true, // wasn't created to begin with
		},
		"no pool UUID": {
			req: &sharedpb.CheckDeregPoolReq{
				Seq: validReq.Seq,
			},
			expErr: daos.InvalidInput,
		},
		"invalid pool UUID": {
			req: &sharedpb.CheckDeregPoolReq{
				Seq:  validReq.Seq,
				Uuid: "did gyre and gimbel in the wabe",
			},
			expErr: daos.InvalidInput,
		},
		"get pool lock fails": {
			req: validReq,
			updateCtx: func(t *testing.T, ctx context.Context, ms *mgmtSvc) (context.Context, func()) {
				// Holding the lock for another pool UUID in the context will force a failure
				lock, badCtx := getPoolLockCtx(t, ctx, ms.sysdb, uuid.New())
				return badCtx, lock.Release
			},
			expErr: errors.New("failed to take pool lock"),
		},
		"pool svc doesn't exist": {
			req: &sharedpb.CheckDeregPoolReq{
				Seq:  0x1234,
				Uuid: uuid.NewString(), // some random UUID
			},
			expErr:        daos.Nonexistent,
			expPSNotExist: true, // requested pool has no service created
		},
		"success": {
			req:           validReq,
			expResp:       &sharedpb.CheckDeregPoolResp{},
			expPSNotExist: true, // requested pool svc existed and was removed
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, l logging.Logger) *mgmtSvc {
					ms := createMSMultiInCheckerMode(t, l, testNumRanks)
					return addPS(t, ctx, ms, testPS)
				}
			}
			svc := tc.createMS(t, log)

			if tc.updateCtx != nil {
				newCtx, cleanup := tc.updateCtx(t, ctx, svc)
				defer cleanup()
				ctx = newCtx
			}

			resp, err := svc.SystemCheckDeregPool(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckDeregPoolResp", tc.expResp, resp, cmpopts.IgnoreUnexported(sharedpb.CheckDeregPoolResp{}))

			// can stop here for invalid inputs
			if tc.req == nil {
				return
			}
			testUUID, err := uuid.Parse(tc.req.Uuid)
			if err != nil {
				return
			}

			// Check that the requested pool service was removed (or not)
			_, err = svc.sysdb.FindPoolServiceByUUID(testUUID)
			if tc.expPSNotExist {
				if !system.IsPoolNotFound(err) {
					t.Fatalf("expected pool not found error, instead got: %v", err)
				}
			} else if err != nil {
				t.Fatalf("expected no error, instead got: %v", err)
			}
		})
	}
}

func TestServer_mgmtSvc_getCheckerLeaderRank(t *testing.T) {
	for name, tc := range map[string]struct {
		startValue string
		expResult  ranklist.Rank
		expErr     error
	}{
		"unset": {
			expResult: ranklist.NilRank,
			expErr:    system.ErrSystemAttrNotFound("mgmt." + checkerLeaderKey),
		},
		"invalid": {
			startValue: "1234junk",
			expResult:  ranklist.NilRank,
			expErr:     errors.New("invalid rank"),
		},
		"valid": {
			startValue: "42",
			expResult:  ranklist.Rank(42),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.Context(t)

			svc := testSvcWithMemberState(t, logging.FromContext(ctx), system.MemberStateCheckerStarted, []string{})

			if err := system.SetMgmtProperty(svc.sysdb, checkerLeaderKey, tc.startValue); err != nil {
				t.Fatal(err)
			}

			result, err := svc.getCheckerLeaderRank()

			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expResult, result, "")
		})
	}
}

func TestServer_mgmtSvc_setCheckerLeaderRank(t *testing.T) {
	for name, tc := range map[string]struct {
		notLeader  bool
		startValue string
		input      ranklist.Rank
		expErr     error
		expSaved   string
	}{
		"not leader": {
			notLeader: true,
			input:     ranklist.Rank(13),
			expErr:    &system.ErrNotLeader{},
		},
		"nil rank": {
			startValue: "123",
			input:      ranklist.NilRank,
			expErr:     errors.New("nil rank"),
			expSaved:   "123",
		},
		"valid initialize": {
			input:    ranklist.Rank(42),
			expSaved: "42",
		},
		"valid overwrite": {
			startValue: "123",
			input:      ranklist.Rank(42),
			expSaved:   "42",
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.Context(t)

			svc := testSvcWithMemberState(t, logging.FromContext(ctx), system.MemberStateCheckerStarted, []string{})
			if tc.startValue != "" {
				if err := system.SetMgmtProperty(svc.sysdb, checkerLeaderKey, tc.startValue); err != nil {
					t.Fatal(err)
				}
			}
			if tc.notLeader {
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}
			}

			err := svc.setCheckerLeaderRank(tc.input)

			test.CmpErr(t, tc.expErr, err)

			saved, propErr := system.GetMgmtProperty(svc.sysdb, checkerLeaderKey)
			if tc.expSaved == "" {
				test.CmpErr(t, system.ErrSystemAttrNotFound("mgmt."+checkerLeaderKey), propErr)
			} else {
				test.CmpErr(t, nil, propErr)
				test.AssertEqual(t, tc.expSaved, saved, "")
			}
		})
	}
}

func TestServer_mgmtSvc_clearCheckerLeader(t *testing.T) {
	for name, tc := range map[string]struct {
		notLeader  bool
		startValue string
		expErr     error
		expSaved   string
	}{
		"not leader": {
			notLeader:  true,
			startValue: "42",
			expErr:     &system.ErrNotLeader{},
			expSaved:   "42", // not cleared
		},
		"empty": {},
		"existing value": {
			startValue: "123",
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.Context(t)

			svc := testSvcWithMemberState(t, logging.FromContext(ctx), system.MemberStateCheckerStarted, []string{})
			if tc.startValue != "" {
				if err := system.SetMgmtProperty(svc.sysdb, checkerLeaderKey, tc.startValue); err != nil {
					t.Fatal(err)
				}
			}
			if tc.notLeader {
				if err := svc.sysdb.ResignLeadership(errors.New("test")); err != nil {
					t.Fatal(err)
				}
			}

			err := svc.clearCheckerLeader()

			test.CmpErr(t, tc.expErr, err)

			saved, propErr := system.GetMgmtProperty(svc.sysdb, checkerLeaderKey)
			if tc.expSaved == "" {
				test.CmpErr(t, system.ErrSystemAttrNotFound("mgmt."+checkerLeaderKey), propErr)
			} else {
				test.CmpErr(t, nil, propErr)
				test.AssertEqual(t, tc.expSaved, saved, "")
			}
		})
	}
}

func TestServer_mgmtSvc_selectLocalCheckLeader(t *testing.T) {
	for name, tc := range map[string]struct {
		createMS func(t *testing.T, l logging.Logger) *mgmtSvc
		expRank  ranklist.Rank
		expErr   error
	}{
		"can't get rank": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, l)
				for _, e := range svc.harness.instances {
					ei := e.(*EngineInstance)
					ei._superblock = nil
				}
				return svc
			},
			expRank: ranklist.NilRank,
			expErr:  errors.New("no ranks are usable"),
		},
		"rank missing from db": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return newTestMgmtSvc(t, l)
			},
			expRank: ranklist.NilRank,
			expErr:  errors.New("no ranks are usable"),
		},
		"bad member state": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, l)
				if err := svc.sysdb.AddMember(mockMember(t, 0, 1, "adminexcluded")); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			expRank: ranklist.NilRank,
			expErr:  errors.New("no ranks are usable"),
		},
		"first rank success": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				numEngines := 2
				svc := newTestMgmtSvcMulti(t, l, numEngines, true)
				for i := 0; i < numEngines; i++ {
					if err := svc.sysdb.AddMember(mockMember(t, int32(i), int32(i), "checkerstarted")); err != nil {
						t.Fatal(err)
					}
				}
				return svc
			},
		},
		"second rank success": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				numEngines := 2
				svc := newTestMgmtSvcMulti(t, l, numEngines, true)
				for i := 0; i < numEngines; i++ {
					state := "checkerstarted"
					if i == 0 {
						state = "adminexcluded"
					}
					if err := svc.sysdb.AddMember(mockMember(t, int32(i), int32(i), state)); err != nil {
						t.Fatal(err)
					}
				}
				return svc
			},
			expRank: ranklist.Rank(1),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			svc := tc.createMS(t, log)

			rank, err := svc.selectLocalCheckLeader()

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "rank", tc.expRank, rank)
		})
	}
}

func TestServer_mgmtSvc_CheckLeaderDrpc(t *testing.T) {
	startMsg := &mgmtpb.CheckStartReq{
		Sys:   "my_daos_sys",
		Ranks: []uint32{0, 3, 5},
	}
	validReq := &mgmtpb.CheckLeaderReq{
		DrpcMethod: uint32(daos.MethodCheckerStart),
		Req:        &mgmtpb.CheckLeaderReq_StartReq{StartReq: startMsg},
	}
	testNumRanks := 5
	testCheckLeaderRank := ranklist.Rank(0)

	for name, tc := range map[string]struct {
		createMS  func(*testing.T, logging.Logger) *mgmtSvc
		setupDrpc func(*testing.T, *mgmtSvc)
		req       *mgmtpb.CheckLeaderReq
		expResp   *mgmtpb.CheckLeaderResp
		expErr    error
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"not MS replica": {
			createMS: func(t *testing.T, log logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvc(t, log)
				svc.sysdb = raft.MockDatabaseWithCfg(t, log, &raft.DatabaseConfig{
					SystemName: build.DefaultSystemName,
					Replicas:   []*net.TCPAddr{{IP: net.IP{111, 222, 1, 1}}},
				})
				return svc
			},
			req:    validReq,
			expErr: errors.New("replica"),
		},
		"not checker mode": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := newTestMgmtSvcMulti(t, l, testNumRanks, true)
				return svc
			},
			req:    validReq,
			expErr: checker.FaultCheckerNotEnabled,
		},
		"unforwardable dRPC method": {
			req: &mgmtpb.CheckLeaderReq{
				DrpcMethod: uint32(daos.MethodGetAttachInfo), // not a check leader method
			},
			expErr: errors.New("cannot be forwarded"),
		},
		"invalid check leader prop": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := testSvcWithMemberState(t, l, system.MemberStateCheckerStarted, []string{})
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
				if err := system.SetMgmtProperty(svc.sysdb, checkerLeaderKey, "foobar"); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req:    validReq,
			expErr: errors.New("invalid rank"),
		},
		"dRPC fails": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				setupMockDrpcClient(ms, nil, errors.New("mock dRPC"))
			},
			req:    validReq,
			expErr: errors.New("mock dRPC"),
		},
		"bad dRPC resp": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				setupMockDrpcClientBytes(ms, []byte("garbage"), nil)
			},
			req:    validReq,
			expErr: errors.New("unmarshal"),
		},
		"CheckStart returns resp": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				setupMockDrpcClient(ms, &mgmtpb.CheckStartResp{Status: daos.MiscError.Int32()}, nil)
			},
			req: &mgmtpb.CheckLeaderReq{
				DrpcMethod: uint32(daos.MethodCheckerStart),
				Req:        &mgmtpb.CheckLeaderReq_StartReq{StartReq: startMsg},
			},
			expResp: &mgmtpb.CheckLeaderResp{
				DrpcStatus: uint32(drpc.Status_SUCCESS),
				Resp:       &mgmtpb.CheckLeaderResp_StartResp{StartResp: &mgmtpb.CheckStartResp{Status: daos.MiscError.Int32()}},
			},
		},
		"CheckStop returns resp": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				setupMockDrpcClient(ms, &mgmtpb.CheckStopResp{Status: daos.MiscError.Int32()}, nil)
			},
			req: &mgmtpb.CheckLeaderReq{
				DrpcMethod: uint32(daos.MethodCheckerStop),
				Req:        &mgmtpb.CheckLeaderReq_StopReq{StopReq: &mgmtpb.CheckStopReq{Sys: "daos_sys"}},
			},
			expResp: &mgmtpb.CheckLeaderResp{
				DrpcStatus: uint32(drpc.Status_SUCCESS),
				Resp:       &mgmtpb.CheckLeaderResp_StopResp{StopResp: &mgmtpb.CheckStopResp{Status: daos.MiscError.Int32()}},
			},
		},
		"CheckSetPolicy returns resp": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				setupMockDrpcClient(ms, &mgmtpb.DaosResp{Status: daos.MiscError.Int32()}, nil)
			},
			req: &mgmtpb.CheckLeaderReq{
				DrpcMethod: uint32(daos.MethodCheckerSetPolicy),
				Req:        &mgmtpb.CheckLeaderReq_SetPolicyReq{SetPolicyReq: &mgmtpb.CheckSetPolicyReq{Sys: "daos_sys"}},
			},
			expResp: &mgmtpb.CheckLeaderResp{
				DrpcStatus: uint32(drpc.Status_SUCCESS),
				Resp:       &mgmtpb.CheckLeaderResp_DaosResp{DaosResp: &mgmtpb.DaosResp{Status: daos.MiscError.Int32()}},
			},
		},
		"CheckQuery returns resp": {
			setupDrpc: func(t *testing.T, ms *mgmtSvc) {
				// For simplicity's sake, we mock it returning an error. Just need to show we get the payload.
				setupMockDrpcClient(ms, &mgmtpb.CheckQueryResp{ReqStatus: daos.MiscError.Int32()}, nil)
			},
			req: &mgmtpb.CheckLeaderReq{
				DrpcMethod: uint32(daos.MethodCheckerQuery),
				Req:        &mgmtpb.CheckLeaderReq_QueryReq{QueryReq: &mgmtpb.CheckQueryReq{Sys: "daos_sys"}},
			},
			expResp: &mgmtpb.CheckLeaderResp{
				DrpcStatus: uint32(drpc.Status_SUCCESS),
				Resp:       &mgmtpb.CheckLeaderResp_QueryResp{QueryResp: &mgmtpb.CheckQueryResp{ReqStatus: daos.MiscError.Int32()}},
			},
		},
		"check leader not local": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := testSvcWithMemberState(t, l, system.MemberStateCheckerStarted, []string{})
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
				if err := svc.setCheckerLeaderRank(ranklist.Rank(15)); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req:    validReq,
			expErr: errors.New("not managed by this DAOS node"),
		},
		"check leader unset": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := testSvcWithMemberState(t, l, system.MemberStateCheckerStarted, []string{})
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req:    validReq,
			expErr: system.ErrSystemAttrNotFound("mgmt." + checkerLeaderKey),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, l logging.Logger) *mgmtSvc {
					svc := testSvcWithMemberState(t, logging.FromContext(ctx), system.MemberStateCheckerStarted, []string{})
					if err := svc.enableChecker(); err != nil {
						t.Fatal(err)
					}
					if err := svc.setCheckerLeaderRank(testCheckLeaderRank); err != nil {
						t.Fatal(err)
					}
					return svc
				}
			}
			svc := tc.createMS(t, log)

			if tc.setupDrpc == nil {
				tc.setupDrpc = func(t *testing.T, ms *mgmtSvc) {
					setupMockDrpcClient(ms, nil, errors.New("shouldn't call dRPC"))
				}
			}
			tc.setupDrpc(t, svc)

			resp, err := svc.CheckLeaderDrpc(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckLeaderResp", tc.expResp, resp, cmpopts.IgnoreUnexported(
				mgmtpb.CheckLeaderResp{},
				mgmtpb.CheckStartResp{},
				mgmtpb.CheckStopResp{},
				mgmtpb.DaosResp{},
				mgmtpb.CheckQueryResp{},
			))
		})
	}
}

func TestServer_mgmtSvc_forwardCheckLeaderDrpc(t *testing.T) {
	startReq := &mgmtpb.CheckStartReq{
		Sys:   "daos_sys",
		Ranks: []uint32{0, 3},
	}
	stopReq := &mgmtpb.CheckStopReq{
		Sys: "daos_sys",
	}
	queryReq := &mgmtpb.CheckQueryReq{
		Sys: "daos_sys",
	}
	setPolicyReq := &mgmtpb.CheckSetPolicyReq{
		Sys: "daos_sys",
	}

	testCheckLeaderRank := ranklist.Rank(0)

	for name, tc := range map[string]struct {
		createMS              func(*testing.T, logging.Logger) *mgmtSvc
		mic                   *control.MockInvokerConfig
		req                   proto.Message
		expResp               *mgmtpb.CheckLeaderResp
		expErr                error
		expCheckLeader        *ranklist.Rank
		expCheckLeaderReqAddr string
	}{
		"unforwardable request": {
			req:            &mgmtpb.GetAttachInfoReq{},
			expErr:         errors.New("cannot be forwarded"),
			expCheckLeader: &testCheckLeaderRank,
		},
		"check leader invalid": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, 1)
				if err := svc.setCheckerLeaderString("garbage"); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expErr: errors.Errorf("parsing rank from prop %q", checkerLeaderKey),
		},
		"check leader rank doesn't exist": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, 1)
				if err := svc.setCheckerLeaderRank(ranklist.Rank(1234)); err != nil {
					t.Fatal(err)
				}

				return svc
			},
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expErr:         errors.New("unable to find member with rank 1234"),
			expCheckLeader: ranklist.NewRankPtr(1234),
		},
		"check leader unset (MS leader)": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				return createMSMultiInCheckerMode(t, l, 1)
			},
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{
						StartResp: &mgmtpb.CheckStartResp{
							Status: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_StartResp{
					StartResp: &mgmtpb.CheckStartResp{
						Status: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
		"check leader unset (MS replica)": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, 2)
				if err := svc.sysdb.ResignLeadership(nil); err != nil {
					t.Fatal(err)
				}
				return svc
			},
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("shouldn't call gRPC"),
			},
			expErr: &system.ErrNotLeader{},
		},
		"check leader down": {
			createMS: func(t *testing.T, l logging.Logger) *mgmtSvc {
				svc := createMSMultiInCheckerMode(t, l, 3)
				leaderRank := ranklist.Rank(2)
				if err := svc.setCheckerLeaderRank(leaderRank); err != nil {
					t.Fatal(err)
				}
				members, err := svc.membership.Members(ranklist.MustCreateRankSet(leaderRank.String()))
				if err != nil {
					t.Fatal(err)
				}
				if len(members) != 1 {
					t.Fatalf("expected 1 member, got %d: %+v", len(members), members)
				}
				members[0].State = system.MemberStateAdminExcluded
				if err := svc.sysdb.UpdateMember(members[0]); err != nil {
					t.Fatal(err)
				}
				t.Logf("set member %d state to %s", members[0].Rank, members[0].State)
				return svc
			},
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{
						StartResp: &mgmtpb.CheckStartResp{
							Status: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_StartResp{
					StartResp: &mgmtpb.CheckStartResp{
						Status: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        ranklist.NewRankPtr(0),
			expCheckLeaderReqAddr: system.MockControlAddr(t, 0).String(),
		},
		"gRPC fails": {
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryError: errors.New("MockInvoker error"),
			},
			expErr:         errors.New("MockInvoker error"),
			expCheckLeader: &testCheckLeaderRank,
		},
		"gRPC succeeds after retry": {
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryResponseSet: []*control.UnaryResponse{
					control.MockMSResponse("", errors.New("temporary mock gRPC"), nil),
					control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
						Resp: &mgmtpb.CheckLeaderResp_StartResp{
							StartResp: &mgmtpb.CheckStartResp{},
						},
					}),
				},
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_StartResp{
					StartResp: &mgmtpb.CheckStartResp{},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
		"CheckStartReq returns": {
			req: startReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StartResp{
						StartResp: &mgmtpb.CheckStartResp{
							Status: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_StartResp{
					StartResp: &mgmtpb.CheckStartResp{
						Status: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
		"CheckStopReq returns": {
			req: stopReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_StopResp{
						StopResp: &mgmtpb.CheckStopResp{
							Status: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_StopResp{
					StopResp: &mgmtpb.CheckStopResp{
						Status: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
		"CheckQueryReq returns": {
			req: queryReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_QueryResp{
						QueryResp: &mgmtpb.CheckQueryResp{
							ReqStatus: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_QueryResp{
					QueryResp: &mgmtpb.CheckQueryResp{
						ReqStatus: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
		"CheckSetPolicyReq returns": {
			req: setPolicyReq,
			mic: &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("", nil, &mgmtpb.CheckLeaderResp{
					Resp: &mgmtpb.CheckLeaderResp_DaosResp{
						DaosResp: &mgmtpb.DaosResp{
							Status: int32(daos.MiscError),
						},
					},
				}),
			},
			expResp: &mgmtpb.CheckLeaderResp{
				Resp: &mgmtpb.CheckLeaderResp_DaosResp{
					DaosResp: &mgmtpb.DaosResp{
						Status: int32(daos.MiscError),
					},
				},
			},
			expCheckLeader:        &testCheckLeaderRank,
			expCheckLeaderReqAddr: system.MockControlAddr(t, testCheckLeaderRank.Uint32()).String(),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			if tc.createMS == nil {
				tc.createMS = func(t *testing.T, l logging.Logger) *mgmtSvc {
					svc := createMSMultiInCheckerMode(t, l, 2)
					if err := svc.setCheckerLeaderRank(testCheckLeaderRank); err != nil {
						t.Fatal(err)
					}
					return svc
				}
			}
			svc := tc.createMS(t, log)

			mi := control.NewMockInvoker(log, tc.mic)
			svc.rpcClient = mi

			resp, err := svc.forwardCheckLeaderDrpc(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "CheckLeaderResp", tc.expResp, resp, cmpopts.IgnoreUnexported(
				mgmtpb.CheckLeaderResp{},
				mgmtpb.CheckStartResp{},
				mgmtpb.CheckStopResp{},
				mgmtpb.DaosResp{},
				mgmtpb.CheckQueryResp{},
			))

			finalCheckLeader, err := svc.getCheckerLeaderRank()
			if tc.expCheckLeader == nil {
				if err == nil {
					t.Fatalf("expected error, got rank %d", finalCheckLeader)
				}
			} else {
				if err != nil {
					t.Fatalf("expected rank %d, got error: %v", *tc.expCheckLeader, err)
				}
				test.AssertEqual(t, *tc.expCheckLeader, finalCheckLeader, "")
			}

			if tc.expCheckLeaderReqAddr != "" {
				if len(mi.SentReqs) == 0 {
					t.Fatalf("no requests sent by MockInvoker")
				}
				lastReq, ok := mi.SentReqs[len(mi.SentReqs)-1].(*control.CheckLeaderReq)
				if !ok {
					t.Fatalf("last request sent by MockInvoker is not CheckLeaderReq: %T", mi.SentReqs[len(mi.SentReqs)-1])
				}
				test.CmpAny(t, "host address for request", []string{tc.expCheckLeaderReqAddr}, lastReq.HostList)
			}
		})
	}
}

func TestServer_mgmtSvc_checkerIsEnabled(t *testing.T) {
	for name, tc := range map[string]struct {
		nonReplica bool
		setup      func(*testing.T, *mgmtSvc)
		expEnabled bool
		expErr     error
	}{
		"never written": {},
		"enabled": {
			setup: func(t *testing.T, svc *mgmtSvc) {
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
			},
			expEnabled: true,
		},
		"disabled": {
			setup: func(t *testing.T, svc *mgmtSvc) {
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
				if err := svc.disableChecker(); err != nil {
					t.Fatal(err)
				}
			},
		},
		"non-replica": {
			nonReplica: true,
			expErr:     errors.New("not a " + build.ManagementServiceName + " replica"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			svc := newTestMgmtSvc(t, log)
			if tc.nonReplica {
				svc = newTestMgmtSvcNonReplica(t, log)
			}
			if tc.setup != nil {
				tc.setup(t, svc)
			}

			enabled, err := svc.checkerIsEnabled()
			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expEnabled, enabled, "checker enabled state")
		})
	}
}

func TestServer_mgmtSvc_SystemCheckEnable(t *testing.T) {
	hr := func(a int32, rrs ...*sharedpb.RankResult) *control.HostResponse {
		return &control.HostResponse{
			Addr:    test.MockHostAddr(a).String(),
			Message: &mgmtpb.SystemStartResp{Results: rrs},
		}
	}

	for name, tc := range map[string]struct {
		enabled        bool
		members        system.Members
		mResps         [][]*control.HostResponse
		expResp        *mgmtpb.DaosResp
		expErr         error
		expInvokeCount int
		expEnabled     bool
	}{
		"already enabled": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "checkerstarted"),
				mockMember(t, 1, 1, "checkerstarted"),
			},
			expResp:    &mgmtpb.DaosResp{Status: int32(daos.Already)},
			expEnabled: true,
		},
		"enabled, ranks stopped": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "stopped"),
				mockMember(t, 1, 1, "stopped"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("start", 0), mockRankSuccess("start", 1)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expEnabled:     true,
		},
		"enabled, rank errored": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "checkerstarted"),
				mockMember(t, 1, 1, "errored"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("start", 0), mockRankSuccess("start", 1)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expEnabled:     true,
		},
		"rank start fails": {
			members: system.Members{
				mockMember(t, 0, 1, "stopped"),
				mockMember(t, 1, 1, "stopped"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("start", 0), mockRankFail("start", 1)),
			}},
			expErr:     checker.FaultRanksNotStarted("1"),
			expEnabled: true,
		},
		"bad member states": {
			members: system.Members{
				mockMember(t, 0, 1, "joined"),
				mockMember(t, 1, 1, "stopped"),
			},
			expErr: errors.New("expected states"),
		},
		"success": {
			members: system.Members{
				mockMember(t, 0, 1, "stopped"),
				mockMember(t, 1, 1, "stopped"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("start", 0), mockRankSuccess("start", 1)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expEnabled:     true,
		},
		"stopped members start in checker mode": {
			members: system.Members{
				mockMember(t, 0, 1, "stopped"),
				mockMember(t, 1, 1, "stopped"),
				mockMember(t, 2, 2, "adminexcluded"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("start", 0, 1), mockRankSuccess("start", 1, 1)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expEnabled:     true,
		},
		"nothing to start": {
			members:    system.Members{mockMember(t, 0, 1, "adminexcluded")},
			expErr:     errors.New("no ranks to start"),
			expEnabled: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.mResps == nil {
				tc.mResps = [][]*control.HostResponse{{}}
			}
			svc := mgmtSystemTestSetup(t, log, tc.members, tc.mResps...)
			if tc.enabled {
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
			}

			req := &mgmtpb.CheckEnableReq{Sys: build.DefaultSystemName}
			gotResp, gotErr := svc.SystemCheckEnable(test.Context(t), req)
			test.CmpErr(t, tc.expErr, gotErr)

			enabled, err := svc.checkerIsEnabled()
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expEnabled, enabled, "checker enabled state")
			if tc.expErr != nil {
				return
			}

			test.CmpAny(t, "response", tc.expResp, gotResp, cmpopts.IgnoreUnexported(mgmtpb.DaosResp{}))

			mi := svc.rpcClient.(*control.MockInvoker)
			test.AssertEqual(t, tc.expInvokeCount, mi.GetInvokeCount(), "rpc client invoke count")
			if tc.expInvokeCount > 0 {
				startReqSent := mi.SentReqs[0].(*control.RanksReq)
				test.AssertEqual(t, true, startReqSent.CheckMode, "start request check mode")
			}
		})
	}
}

func TestServer_mgmtSvc_SystemCheckDisable(t *testing.T) {
	hr := func(a int32, rrs ...*sharedpb.RankResult) *control.HostResponse {
		return &control.HostResponse{
			Addr:    test.MockHostAddr(a).String(),
			Message: &mgmtpb.SystemStopResp{Results: rrs},
		}
	}

	for name, tc := range map[string]struct {
		enabled        bool
		members        system.Members
		mResps         [][]*control.HostResponse
		expResp        *mgmtpb.DaosResp
		expErr         error
		expInvokeCount int
		expFanoutRanks string
		expEnabled     bool
	}{
		"already disabled": {
			members: system.Members{
				mockMember(t, 0, 1, "stopped"),
				mockMember(t, 1, 1, "stopped"),
			},
			expResp: &mgmtpb.DaosResp{Status: int32(daos.Already)},
		},
		"rank stop fails": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "checkerstarted"),
				mockMember(t, 1, 1, "checkerstarted"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("stop", 0), mockRankFail("stop", 1)),
			}},
			expErr:     checker.FaultRanksNotStopped("1"),
			expEnabled: true,
		},
		"success": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "checkerstarted"),
				mockMember(t, 1, 1, "checkerstarted"),
				mockMember(t, 2, 1, "starting"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("stop", 0), mockRankSuccess("stop", 1),
					mockRankSuccess("stop", 2)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expFanoutRanks: "0-2",
		},
		"disabled, ranks running": {
			members: system.Members{
				mockMember(t, 0, 1, "checkerstarted"),
				mockMember(t, 1, 1, "checkerstarted"),
			},
			mResps: [][]*control.HostResponse{{
				hr(1, mockRankSuccess("stop", 0), mockRankSuccess("stop", 1)),
			}},
			expResp:        &mgmtpb.DaosResp{},
			expInvokeCount: 1,
			expFanoutRanks: "0-1",
		},
		"all admin-excluded": {
			enabled: true,
			members: system.Members{
				mockMember(t, 0, 1, "adminexcluded"),
				mockMember(t, 1, 1, "adminexcluded"),
			},
			expResp: &mgmtpb.DaosResp{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.mResps == nil {
				tc.mResps = [][]*control.HostResponse{{}}
			}
			svc := mgmtSystemTestSetup(t, log, tc.members, tc.mResps...)
			if tc.enabled {
				if err := svc.enableChecker(); err != nil {
					t.Fatal(err)
				}
			}

			req := &mgmtpb.CheckDisableReq{Sys: build.DefaultSystemName}
			gotResp, gotErr := svc.SystemCheckDisable(test.Context(t), req)
			test.CmpErr(t, tc.expErr, gotErr)

			enabled, err := svc.checkerIsEnabled()
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expEnabled, enabled, "checker enabled state")
			if tc.expErr != nil {
				return
			}

			test.CmpAny(t, "response", tc.expResp, gotResp, cmpopts.IgnoreUnexported(mgmtpb.DaosResp{}))

			mi := svc.rpcClient.(*control.MockInvoker)
			test.AssertEqual(t, tc.expInvokeCount, mi.GetInvokeCount(), "rpc client invoke count")
			if tc.expInvokeCount > 0 {
				stopReqSent := mi.SentReqs[0].(*control.RanksReq)
				test.AssertEqual(t, control.DefaultSystemStopForce, stopReqSent.Force, "stop request force flag")
				test.AssertEqual(t, tc.expFanoutRanks, stopReqSent.Ranks, "stop request ranks")
			}
		})
	}
}
