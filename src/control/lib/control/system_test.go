//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"context"
	"net"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/pkg/errors"
	"google.golang.org/grpc"

	"github.com/daos-stack/daos/src/control/build"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	sharedpb "github.com/daos-stack/daos/src/control/common/proto/shared"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/fault"
	"github.com/daos-stack/daos/src/control/fault/code"
	"github.com/daos-stack/daos/src/control/lib/hostlist"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/system"
)

func TestControl_IsMSConnectionFailure(t *testing.T) {
	for name, tc := range map[string]struct {
		err       error
		expResult bool
	}{
		"nil": {},
		"MS connection error": {
			err:       errMSConnectionFailure,
			expResult: true,
		},
		"wrapped MS connection error": {
			err:       errors.Wrap(errMSConnectionFailure, "something bad happened"),
			expResult: true,
		},
		"other error": {
			err: errors.New("something went wrong"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			test.AssertEqual(t, tc.expResult, IsMSConnectionFailure(tc.err), "")
		})
	}
}

func TestControl_StartEngines(t *testing.T) {
	for name, tc := range map[string]struct {
		uErr    error
		uResps  []*HostResponse
		uDelays []time.Duration
		timeout time.Duration
		expResp *StartEnginesResp
		expErr  error
	}{
		"one host does not answer in time": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &ctlpb.StartEnginesResp{
						Results: []*ctlpb.EngineResult{
							{Index: 0, State: system.MemberStateReady.String(), Uuid: test.MockUUID(0)},
						},
					},
				},
				{
					Addr:    "host2",
					Message: &ctlpb.StartEnginesResp{},
				},
			},
			uDelays: []time.Duration{0, time.Hour},
			timeout: 100 * time.Millisecond,
			expResp: &StartEnginesResp{
				Results: []*EngineResult{
					{Addr: "host1", Index: 0, State: system.MemberStateReady.String(), UUID: test.MockUUID(0)},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host2", "context deadline exceeded"}),
			},
		},
		"local failure": {
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			uResps: []*HostResponse{
				{
					Addr:  "host1",
					Error: errors.New("remote failed"),
				},
			},
			expResp: &StartEnginesResp{
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host1", "remote failed"}),
			},
		},
		"mixed results": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &ctlpb.StartEnginesResp{
						Results: []*ctlpb.EngineResult{
							{Index: 0, State: system.MemberStateReady.String(), Uuid: test.MockUUID(0)},
							{Index: 1, State: system.MemberStateReady.String(), Uuid: test.MockUUID(1)},
						},
					},
				},
				{
					Addr: "host2",
					Message: &ctlpb.StartEnginesResp{
						Results: []*ctlpb.EngineResult{
							{Index: 0, State: system.MemberStateStopped.String()},
						},
					},
				},
				{
					Addr:  "host3",
					Error: errors.New("connection refused"),
				},
			},
			expResp: &StartEnginesResp{
				Results: []*EngineResult{
					{Addr: "host1", Index: 0, State: system.MemberStateReady.String(), UUID: test.MockUUID(0)},
					{Addr: "host1", Index: 1, State: system.MemberStateReady.String(), UUID: test.MockUUID(1)},
					{Addr: "host2", Index: 0, State: system.MemberStateStopped.String()},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host3", "connection refused"}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:          tc.uErr,
				UnaryResponse:       &UnaryResponse{Responses: tc.uResps},
				UnaryResponseDelays: [][]time.Duration{tc.uDelays},
			})

			ctx := test.Context(t)
			if tc.timeout != 0 {
				var cancel context.CancelFunc
				ctx, cancel = context.WithTimeout(ctx, tc.timeout)
				defer cancel()
			}

			gotResp, gotErr := StartEngines(ctx, mi, &StartEnginesReq{})
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_StartRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		uErr    error
		uResps  []*HostResponse
		expResp *RanksResp
		expErr  error
	}{
		"local failure": {
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			uResps: []*HostResponse{
				{
					Addr:  "host1",
					Error: errors.New("remote failed"),
				},
			},
			expResp: &RanksResp{
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host1", "remote failed"}),
			},
		},
		"no results": {
			uResps: []*HostResponse{
				{
					Addr:    "host1",
					Message: &mgmtpb.SystemStartResp{},
				},
			},
			expResp: &RanksResp{},
		},
		"mixed results": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &mgmtpb.SystemStartResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 0, Action: "start",
								State: system.MemberStateReady.String(),
							},
							{
								Rank: 1, Action: "start",
								State: system.MemberStateReady.String(),
							},
						},
					},
				},
				{
					Addr: "host2",
					Message: &mgmtpb.SystemStartResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 2, Action: "start",
								State: system.MemberStateReady.String(),
							},
							{
								Rank: 3, Action: "start",
								Errored: true, Msg: "uh oh",
								State: system.MemberStateStopped.String(),
							},
						},
					},
				},
				{
					Addr:  "host3",
					Error: errors.New("connection refused"),
				},
			},
			expResp: &RanksResp{
				RankResults: system.MemberResults{
					{Rank: 0, Action: "start", State: system.MemberStateReady},
					{Rank: 1, Action: "start", State: system.MemberStateReady},
					{Rank: 2, Action: "start", State: system.MemberStateReady},
					{Rank: 3, Action: "start", Errored: true, Msg: "uh oh", State: system.MemberStateStopped},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host3", "connection refused"}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: &UnaryResponse{Responses: tc.uResps},
			})

			gotResp, gotErr := StartRanks(test.Context(t), mi, &RanksReq{Ranks: "0-3"})
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected results (-want, +got)\n%s\n", diff)
			}
		})
	}
}

func TestControl_PrepShutdownRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		uErr    error
		uResps  []*HostResponse
		expResp *RanksResp
		expErr  error
	}{
		"local failure": {
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			uResps: []*HostResponse{
				{
					Addr:  "host1",
					Error: errors.New("remote failed"),
				},
			},
			expResp: &RanksResp{
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host1", "remote failed"}),
			},
		},
		"no results": {
			uResps: []*HostResponse{
				{
					Addr:    "host1",
					Message: &mgmtpb.SystemStartResp{},
				},
			},
			expResp: &RanksResp{},
		},
		"mixed results": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &mgmtpb.SystemStopResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 0, Action: "prep shutdown",
								State: system.MemberStateStopping.String(),
							},
							{
								Rank: 1, Action: "prep shutdown",
								State: system.MemberStateStopping.String(),
							},
						},
					},
				},
				{
					Addr: "host2",
					Message: &mgmtpb.SystemStopResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 2, Action: "prep shutdown",
								State: system.MemberStateStopping.String(),
							},
							{
								Rank: 3, Action: "prep shutdown",
								Errored: true, Msg: "uh oh",
								State: system.MemberStateStopped.String(),
							},
						},
					},
				},
				{
					Addr:  "host3",
					Error: errors.New("connection refused"),
				},
			},
			expResp: &RanksResp{
				RankResults: system.MemberResults{
					{Rank: 0, Action: "prep shutdown", State: system.MemberStateStopping},
					{Rank: 1, Action: "prep shutdown", State: system.MemberStateStopping},
					{Rank: 2, Action: "prep shutdown", State: system.MemberStateStopping},
					{Rank: 3, Action: "prep shutdown", Errored: true, Msg: "uh oh", State: system.MemberStateStopped},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host3", "connection refused"}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: &UnaryResponse{Responses: tc.uResps},
			})

			gotResp, gotErr := PrepShutdownRanks(test.Context(t), mi, &RanksReq{Ranks: "0-3"})
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected results (-want, +got)\n%s\n", diff)
			}
		})
	}
}

func TestControl_StopRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		uErr    error
		uResps  []*HostResponse
		uDelays []time.Duration
		timeout time.Duration
		expResp *RanksResp
		expErr  error
	}{
		"one host does not answer in time": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &mgmtpb.SystemStopResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 0, Action: "stop",
								State: system.MemberStateStopped.String(),
							},
							{
								Rank: 1, Action: "stop",
								State: system.MemberStateStopped.String(),
							},
						},
					},
				},
				{
					Addr:    "host2",
					Message: &mgmtpb.SystemStopResp{},
				},
			},
			uDelays: []time.Duration{0, time.Hour},
			timeout: 100 * time.Millisecond,
			expResp: &RanksResp{
				RankResults: system.MemberResults{
					{Rank: 0, Action: "stop", State: system.MemberStateStopped},
					{Rank: 1, Action: "stop", State: system.MemberStateStopped},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host2", "context deadline exceeded"}),
			},
		},
		"local failure": {
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			uResps: []*HostResponse{
				{
					Addr:  "host1",
					Error: errors.New("remote failed"),
				},
			},
			expResp: &RanksResp{
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host1", "remote failed"}),
			},
		},
		"no results": {
			uResps: []*HostResponse{
				{
					Addr:    "host1",
					Message: &mgmtpb.SystemStartResp{},
				},
			},
			expResp: &RanksResp{},
		},
		"mixed results": {
			uResps: []*HostResponse{
				{
					Addr: "host1",
					Message: &mgmtpb.SystemStopResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 0, Action: "stop",
								State: system.MemberStateStopped.String(),
							},
							{
								Rank: 1, Action: "stop",
								State: system.MemberStateStopped.String(),
							},
						},
					},
				},
				{
					Addr: "host2",
					Message: &mgmtpb.SystemStopResp{
						Results: []*sharedpb.RankResult{
							{
								Rank: 2, Action: "stop",
								State: system.MemberStateStopped.String(),
							},
							{
								Rank: 3, Action: "stop",
								Errored: true, Msg: "uh oh",
								State: system.MemberStateErrored.String(),
							},
						},
					},
				},
				{
					Addr:  "host3",
					Error: errors.New("connection refused"),
				},
			},
			expResp: &RanksResp{
				RankResults: system.MemberResults{
					{Rank: 0, Action: "stop", State: system.MemberStateStopped},
					{Rank: 1, Action: "stop", State: system.MemberStateStopped},
					{Rank: 2, Action: "stop", State: system.MemberStateStopped},
					{Rank: 3, Action: "stop", Errored: true, Msg: "uh oh", State: system.MemberStateErrored},
				},
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host3", "connection refused"}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:          tc.uErr,
				UnaryResponse:       &UnaryResponse{Responses: tc.uResps},
				UnaryResponseDelays: [][]time.Duration{tc.uDelays},
			})

			ctx := test.Context(t)
			if tc.timeout != 0 {
				var cancel context.CancelFunc
				ctx, cancel = context.WithTimeout(ctx, tc.timeout)
				defer cancel()
			}
			req := &RanksReq{Ranks: "0-3", Force: true}
			req.SetHostList([]string{"host1", "host2"})

			gotResp, gotErr := StopRanks(ctx, mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected results (-want, +got)\n%s\n", diff)
			}
		})
	}
}

func TestControl_getResetRankErrors(t *testing.T) {
	for name, tc := range map[string]struct {
		results     system.MemberResults
		expRankErrs map[string][]string
		expHosts    []string
		expErrMsg   string
	}{
		"no results": {
			results:     system.MemberResults{},
			expRankErrs: make(map[string][]string),
			expHosts:    make([]string, 0),
		},
		"successful result": {
			results: system.MemberResults{
				{Addr: "10.0.0.1:10001", Rank: ranklist.Rank(0)},
			},
			expRankErrs: make(map[string][]string),
			expHosts:    []string{"10.0.0.1:10001"},
		},
		"successful result missing address": {
			results: system.MemberResults{
				{Addr: "", Rank: ranklist.Rank(0)},
			},
			expErrMsg: "host address missing for rank 0 result",
		},
		"failed result": {
			results: system.MemberResults{
				{
					Addr: "10.0.0.1:10001", Rank: ranklist.Rank(0),
					Errored: true, Msg: "didn't start",
				},
			},
			expRankErrs: map[string][]string{"didn't start": {"10.0.0.1:10001"}},
			expHosts:    []string{},
		},
		"failed result missing error message": {
			results: system.MemberResults{
				{
					Addr: "10.0.0.1:10001", Rank: ranklist.Rank(0),
					Errored: true, Msg: "",
				},
			},
			expRankErrs: map[string][]string{
				"error message missing for rank result": {"10.0.0.1:10001"},
			},
			expHosts: []string{},
		},
		"mixed results": {
			results: system.MemberResults{
				{Addr: "10.0.0.1:10001", Rank: ranklist.Rank(0)},
				{Addr: "10.0.0.1:10001", Rank: ranklist.Rank(1)},
				{
					Addr: "10.0.0.2:10001", Rank: ranklist.Rank(2),
					Errored: true, Msg: "didn't start",
				},
				{
					Addr: "10.0.0.2:10001", Rank: ranklist.Rank(3),
					Errored: true, Msg: "didn't start",
				},
				{
					Addr: "10.0.0.3:10001", Rank: ranklist.Rank(4),
					Errored: true, Msg: "something bad",
				},
				{
					Addr: "10.0.0.3:10001", Rank: ranklist.Rank(5),
					Errored: true, Msg: "didn't start",
				},
				{
					Addr: "10.0.0.4:10001", Rank: ranklist.Rank(6),
					Errored: true, Msg: "something bad",
				},
				{Addr: "10.0.0.4:10001", Rank: ranklist.Rank(7)},
			},
			expRankErrs: map[string][]string{
				"didn't start": {
					"10.0.0.2:10001", "10.0.0.2:10001", "10.0.0.3:10001",
				},
				"something bad": {"10.0.0.3:10001", "10.0.0.4:10001"},
			},
			expHosts: []string{"10.0.0.1:10001", "10.0.0.4:10001"},
		},
	} {
		t.Run(name, func(t *testing.T) {
			rankErrs, hosts, err := getResetRankErrors(tc.results)
			test.ExpectError(t, err, tc.expErrMsg, name)
			if tc.expErrMsg != "" {
				return
			}

			test.AssertEqual(t, tc.expRankErrs, rankErrs, name)
			test.AssertStringsEqual(t, tc.expHosts, hosts, "host list")
		})
	}
}

func TestControl_SystemQueryReq_getStateMask(t *testing.T) {
	for name, tc := range map[string]struct {
		req     *SystemQueryReq
		expMask system.MemberState
		expErr  error
	}{
		"not-ok": {
			req: &SystemQueryReq{
				NotOK: true,
			},
			expMask: system.AllMemberFilter &^ system.MemberStateJoined,
		},
		"with-states": {
			req: &SystemQueryReq{
				WantedStates: system.MemberStateJoined | system.MemberStateExcluded,
			},
			expMask: system.MemberStateJoined | system.MemberStateExcluded,
		},
		"with-states; bad state": {
			req: &SystemQueryReq{
				WantedStates: -1,
			},
			expErr: errors.New("invalid member states bitmask -1"),
		},
		"vanilla": {
			req:     &SystemQueryReq{},
			expMask: system.AllMemberFilter,
		},
	} {
		t.Run(name, func(t *testing.T) {
			gotMask, gotErr := tc.req.getStateMask()
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expMask, gotMask, name)
		})
	}
}

func TestControl_sysResponse_getErrors(t *testing.T) {
	for name, tc := range map[string]struct {
		absentHosts string
		absentRanks string
		expErr      error
	}{
		"no errors": {},
		"absent hosts": {
			absentHosts: "foo-[1-23]",
			expErr:      errors.New("non-existent hosts foo-[1-23]"),
		},
		"absent ranks": {
			absentRanks: "1-23",
			expErr:      errors.New("non-existent ranks 1-23"),
		},
		"both absent hosts and ranks": {
			absentHosts: "foo-[1-23]",
			absentRanks: "1-23",
			expErr:      errors.New("non-existent hosts foo-[1-23], non-existent ranks 1-23"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			resp := new(sysResponse)
			ahs := hostlist.MustCreateSet(tc.absentHosts)
			resp.AbsentHosts.Replace(ahs)
			ars := ranklist.MustCreateRankSet(tc.absentRanks)
			resp.AbsentRanks.Replace(ars)

			test.CmpErr(t, tc.expErr, resp.getErrors(nil))
		})
	}
}

func TestControl_SystemQuery(t *testing.T) {
	testHS := hostlist.MustCreateSet("foo-[1-23]")
	testReqHS := new(SystemQueryReq)
	testReqHS.Hosts.Replace(testHS)
	testRespHS := new(SystemQueryResp)
	testRespHS.AbsentHosts.Replace(testHS)

	testRS := ranklist.MustCreateRankSet("1-23")
	testReqRS := new(SystemQueryReq)
	testReqRS.Ranks.Replace(testRS)
	testRespRS := new(SystemQueryResp)
	testRespRS.AbsentRanks.Replace(testRS)

	fdStrs := []string{"/one/two", "/three", "/four/five/six", ""}
	fds := make([]*system.FaultDomain, len(fdStrs))
	for i := range fdStrs {
		fds[i] = system.MustCreateFaultDomainFromString(fdStrs[i])
	}

	for name, tc := range map[string]struct {
		req        *SystemQueryReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemQueryResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemQueryReq request"),
		},
		"local failure": {
			req:    new(SystemQueryReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemQueryReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"request absent host set": {
			req: testReqHS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemQueryResp{
				Absenthosts: "foo-[1-23]",
			}),
			expResp:    testRespHS,
			expRespErr: errors.New("non-existent hosts foo-[1-23]"),
		},
		"request absent rank set": {
			req: testReqRS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemQueryResp{
				Absentranks: "1-23",
			}),
			expResp:    testRespRS,
			expRespErr: errors.New("non-existent ranks 1-23"),
		},
		"multiple members": {
			req: new(SystemQueryReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemQueryResp{
				Members: []*mgmtpb.SystemMember{
					{
						Rank:        1,
						Uuid:        test.MockUUID(1),
						State:       system.MemberStateReady.String(),
						Addr:        "10.0.0.1:10001",
						FaultDomain: fdStrs[1],
					},
					{
						Rank:        2,
						Uuid:        test.MockUUID(2),
						State:       system.MemberStateReady.String(),
						Addr:        "10.0.0.1:10001",
						FaultDomain: fdStrs[2],
					},
					{
						Rank:        0,
						Uuid:        test.MockUUID(0),
						State:       system.MemberStateStopped.String(),
						Addr:        "10.0.0.2:10001",
						FaultDomain: fdStrs[0],
					},
					{
						Rank:        3,
						Uuid:        test.MockUUID(3),
						State:       system.MemberStateStopped.String(),
						Addr:        "10.0.0.2:10001",
						FaultDomain: fdStrs[3],
					},
				},
			}),
			expResp: &SystemQueryResp{
				Members: system.Members{
					system.MockMemberFullSpec(t, 1, test.MockUUID(1), "",
						test.MockHostAddr(1), system.MemberStateReady).
						WithFaultDomain(fds[1]),
					system.MockMemberFullSpec(t, 2, test.MockUUID(2), "",
						test.MockHostAddr(1), system.MemberStateReady).
						WithFaultDomain(fds[2]),
					system.MockMemberFullSpec(t, 0, test.MockUUID(0), "",
						test.MockHostAddr(2), system.MemberStateStopped).
						WithFaultDomain(fds[0]),
					system.MockMemberFullSpec(t, 3, test.MockUUID(3), "",
						test.MockHostAddr(2), system.MemberStateStopped).
						WithFaultDomain(fds[3]),
				},
			},
		},
		"multiple members; with errors": {
			req: new(SystemQueryReq),
			uResp: MockMSResponse("host1", nil, &mgmtpb.SystemQueryResp{
				Absenthosts: "foo-[1-23]",
				Absentranks: "1-23",
			}),
			expResp: func() *SystemQueryResp {
				resp := new(SystemQueryResp)
				resp.AbsentHosts.Replace(testHS)
				resp.AbsentRanks.Replace(testRS)
				return resp
			}(),
			expRespErr: errors.New("non-existent hosts foo-[1-23], non-existent ranks 1-23"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemQuery(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemQueryResp{}, system.Member{}),
				cmpopts.IgnoreFields(system.Member{}, "LastUpdate"),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_unboundedRequest_noDefaultTimeout(t *testing.T) {
	for name, req := range map[string]UnaryRequest{
		"system stop":       new(SystemStopReq),
		"system start":      new(SystemStartReq),
		"system initialize": new(SystemInitializeReq),
		"system extend":     new(SystemExtendReq),
		"rank fan-out":      new(RanksReq),
		"start engines":     new(StartEnginesReq),
	} {
		t.Run(name, func(t *testing.T) {
			ctx, cancel := setDeadlineIfUnset(test.Context(t), req)
			defer cancel()

			if deadline, hasDeadline := ctx.Deadline(); hasDeadline {
				t.Fatalf("expected no deadline, got %s", deadline)
			}
		})
	}
}

// timeoutTestSvc answers the requests that have no default timeout.
type timeoutTestSvc struct {
	mgmtpb.UnimplementedMgmtSvcServer
}

func (timeoutTestSvc) SystemStop(context.Context, *mgmtpb.SystemStopReq) (*mgmtpb.SystemStopResp, error) {
	return new(mgmtpb.SystemStopResp), nil
}

func (timeoutTestSvc) SystemStart(context.Context, *mgmtpb.SystemStartReq) (*mgmtpb.SystemStartResp, error) {
	return new(mgmtpb.SystemStartResp), nil
}

func (timeoutTestSvc) SystemInitialize(context.Context, *mgmtpb.SystemInitializeReq) (*mgmtpb.SystemInitializeResp, error) {
	return new(mgmtpb.SystemInitializeResp), nil
}

func (timeoutTestSvc) SystemExtend(context.Context, *mgmtpb.SystemExtendReq) (*mgmtpb.SystemExtendResp, error) {
	return new(mgmtpb.SystemExtendResp), nil
}

func (timeoutTestSvc) SystemQuery(context.Context, *mgmtpb.SystemQueryReq) (*mgmtpb.SystemQueryResp, error) {
	return new(mgmtpb.SystemQueryResp), nil
}

func TestControl_System_Timeout(t *testing.T) {
	// The client sends no request without a version to put in its headers.
	defer func(version string) { build.DaosVersion = version }(build.DaosVersion)
	build.DaosVersion = "1.2.3"

	timeout := 2 * minUnboundedTimeout

	for name, tc := range map[string]struct {
		invoke      func(context.Context, UnaryInvoker) error
		expDeadline time.Duration
	}{
		"stop": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				_, err := SystemStop(ctx, client, new(SystemStopReq))
				return err
			},
		},
		"stop with timeout": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				req := new(SystemStopReq)
				req.SetTimeout(timeout)
				_, err := SystemStop(ctx, client, req)
				return err
			},
			expDeadline: timeout,
		},
		"start with timeout": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				req := new(SystemStartReq)
				req.SetTimeout(timeout)
				_, err := SystemStart(ctx, client, req)
				return err
			},
			expDeadline: timeout,
		},
		"initialize with timeout": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				_, err := SystemInitialize(ctx, client, mockInitializeReq(timeout))
				return err
			},
			expDeadline: timeout,
		},
		"extend with timeout": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				req := new(SystemExtendReq)
				req.SetTimeout(timeout)
				req.Hosts.Replace(hostlist.MustCreateSet("10.0.0.[1-2]"))
				_, err := SystemExtend(ctx, client, req)
				return err
			},
			expDeadline: timeout,
		},
		"request with a default timeout": {
			invoke: func(ctx context.Context, client UnaryInvoker) error {
				_, err := SystemQuery(ctx, client, new(SystemQueryReq))
				return err
			},
			expDeadline: defaultRequestTimeout,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			// The handler sees the caller's deadline as the time left.
			gotLeft := make(chan time.Duration, 1)
			srv := grpc.NewServer(grpc.UnaryInterceptor(
				func(ctx context.Context, req interface{}, _ *grpc.UnaryServerInfo, handler grpc.UnaryHandler) (interface{}, error) {
					var left time.Duration
					if deadline, ok := ctx.Deadline(); ok {
						left = time.Until(deadline)
					}
					gotLeft <- left
					return handler(ctx, req)
				}))
			mgmtpb.RegisterMgmtSvcServer(srv, timeoutTestSvc{})

			lis, err := net.Listen("tcp", "localhost:0")
			if err != nil {
				t.Fatal(err)
			}
			defer lis.Close()

			go srv.Serve(lis)
			defer srv.Stop()

			clientCfg := DefaultConfig()
			clientCfg.TransportConfig.AllowInsecure = true
			clientCfg.HostList = []string{lis.Addr().String()}
			client := NewClient(
				WithConfig(clientCfg),
				WithClientLogger(log),
				WithClientComponent(build.ComponentAdmin),
			)

			if err := tc.invoke(test.Context(t), client); err != nil {
				t.Fatal(err)
			}

			left := <-gotLeft
			if tc.expDeadline == 0 {
				test.AssertEqual(t, time.Duration(0), left, "time left with no deadline")
				return
			}
			if left <= tc.expDeadline-minUnboundedTimeout || left > tc.expDeadline {
				t.Fatalf("expected a deadline of about %s, got %s left", tc.expDeadline, left)
			}
		})
	}
}

func mockInitializeReq(timeout time.Duration) *SystemInitializeReq {
	req := &SystemInitializeReq{}
	req.SetTimeout(timeout)
	req.Hosts.Replace(hostlist.MustCreateSet("10.0.0.[1-2]"))
	return req
}

func TestControl_SystemInitialize(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemInitializeReq
		uErr       error
		uResp      *UnaryResponse
		uResps     []*UnaryResponse
		expErr     error
		expResp    *SystemStartHostsResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemInitializeReq request"),
		},
		"no hosts": {
			req:    &SystemInitializeReq{},
			expErr: errors.New("no hosts specified"),
		},
		"negative timeout": {
			req:    mockInitializeReq(-time.Minute),
			expErr: errors.New("timeout must not be negative"),
		},
		"no timeout": {
			req: mockInitializeReq(0),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemInitializeResp{
				Results: []*sharedpb.RankResult{
					{Rank: 0, Addr: "10.0.0.1:10001", State: system.MemberStateJoined.String()},
				},
			}),
			expResp: &SystemStartHostsResp{
				Results: system.MemberResults{
					withAddr(system.NewMemberResult(0, nil, system.MemberStateJoined), "10.0.0.1:10001"),
				},
			},
		},
		"local failure": {
			req:    mockInitializeReq(time.Minute),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    mockInitializeReq(time.Minute),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"retries while the replica database starts": {
			req: mockInitializeReq(time.Minute),
			uResps: []*UnaryResponse{
				MockMSResponse("10.0.0.1:10001", system.ErrUninitialized, nil),
				MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemInitializeResp{
					Results: []*sharedpb.RankResult{
						{Rank: 0, Addr: "10.0.0.1:10001", State: system.MemberStateJoined.String()},
					},
				}),
			},
			expResp: &SystemStartHostsResp{
				Results: system.MemberResults{
					withAddr(system.NewMemberResult(0, nil, system.MemberStateJoined), "10.0.0.1:10001"),
				},
			},
		},
		"members joined": {
			req: mockInitializeReq(time.Minute),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemInitializeResp{
				Results: []*sharedpb.RankResult{
					{Rank: 0, Addr: "10.0.0.1:10001", State: system.MemberStateJoined.String()},
					{Rank: 1, Addr: "10.0.0.1:10001", State: system.MemberStateJoined.String()},
					{
						Rank: uint32(ranklist.NilRank), Addr: "10.0.0.2:10001",
						Errored: true, Msg: "0 of 2 engines joined",
						State: system.MemberStateErrored.String(),
					},
				},
			}),
			expResp: &SystemStartHostsResp{
				Results: system.MemberResults{
					withAddr(system.NewMemberResult(0, nil, system.MemberStateJoined), "10.0.0.1:10001"),
					withAddr(system.NewMemberResult(1, nil, system.MemberStateJoined), "10.0.0.1:10001"),
					withAddr(system.NewMemberResult(ranklist.NilRank, errors.New("0 of 2 engines joined"),
						system.MemberStateErrored), "10.0.0.2:10001"),
				},
			},
			expRespErr: errors.New("failed host 10.0.0.2:10001"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:       tc.uErr,
				UnaryResponse:    tc.uResp,
				UnaryResponseSet: tc.uResps,
			})

			gotResp, gotErr := SystemInitialize(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemStartHostsResp{}, system.MemberResult{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func withAddr(mr *system.MemberResult, addr string) *system.MemberResult {
	mr.Addr = addr
	return mr
}

func TestControl_SystemStart(t *testing.T) {
	testHS := hostlist.MustCreateSet("foo-[1-23]")
	testReqHS := new(SystemStartReq)
	testReqHS.Hosts.Replace(testHS)
	testRespHS := new(SystemStartResp)
	testRespHS.AbsentHosts.Replace(testHS)

	testRS := ranklist.MustCreateRankSet("1-23")
	testReqRS := new(SystemStartReq)
	testReqRS.Ranks.Replace(testRS)
	testRespRS := new(SystemStartResp)
	testRespRS.AbsentRanks.Replace(testRS)

	for name, tc := range map[string]struct {
		req        *SystemStartReq
		uErr       error
		uResp      *UnaryResponse
		uResps     []*UnaryResponse
		expErr     error
		expResp    *SystemStartResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemStartReq request"),
		},
		"negative timeout": {
			req: func() *SystemStartReq {
				req := new(SystemStartReq)
				req.SetTimeout(-time.Second)
				return req
			}(),
			expErr: errors.New("timeout must not be negative"),
		},
		"local failure": {
			req:    new(SystemStartReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemStartReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"retries while the replica database starts": {
			req: new(SystemStartReq),
			uResps: []*UnaryResponse{
				MockMSResponse("10.0.0.1:10001", system.ErrUninitialized, nil),
				MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemStartResp{
					Results: []*sharedpb.RankResult{
						{Rank: 0, State: system.MemberStateReady.String()},
					},
				}),
			},
			expResp: &SystemStartResp{
				Results: system.MemberResults{
					system.NewMemberResult(0, nil, system.MemberStateReady),
				},
			},
		},
		"request absent host set": {
			req: testReqHS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemStartResp{
				Absenthosts: "foo-[1-23]",
			}),
			expResp:    testRespHS,
			expRespErr: errors.New("non-existent hosts foo-[1-23]"),
		},
		"request absent rank set": {
			req: testReqRS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemStartResp{
				Absentranks: "1-23",
			}),
			expResp:    testRespRS,
			expRespErr: errors.New("non-existent ranks 1-23"),
		},
		"multiple members": {
			req: new(SystemStartReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemStartResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:  1,
						State: system.MemberStateReady.String(),
					},
					{
						Rank:  2,
						State: system.MemberStateReady.String(),
					},
					{
						Rank:  0,
						State: system.MemberStateReady.String(),
					},
					{
						Rank:  3,
						State: system.MemberStateReady.String(),
					},
				},
			}),
			expResp: &SystemStartResp{
				Results: system.MemberResults{
					system.NewMemberResult(1, nil, system.MemberStateReady),
					system.NewMemberResult(2, nil, system.MemberStateReady),
					system.NewMemberResult(0, nil, system.MemberStateReady),
					system.NewMemberResult(3, nil, system.MemberStateReady),
				},
			},
		},
		"multiple members; with errors": {
			req: new(SystemStartReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemStartResp{
				Absenthosts: "foo-[1-23]",
				Absentranks: "1-23",
				Results: []*sharedpb.RankResult{
					{
						Rank:  24,
						State: system.MemberStateReady.String(),
					},
					{
						Rank: 25, Errored: true, Msg: "fail",
						State: system.MemberStateErrored.String(),
					},
					{
						Rank: 0, Errored: true, Msg: "failed",
						State: system.MemberStateErrored.String(),
					},
					{
						Rank:  26,
						State: system.MemberStateReady.String(),
					},
				},
			}),
			expResp: &SystemStartResp{
				Results: system.MemberResults{
					system.NewMemberResult(24, nil, system.MemberStateReady),
					system.NewMemberResult(25, errors.New("fail"),
						system.MemberStateReady),
					system.NewMemberResult(0, errors.New("failed"),
						system.MemberStateReady),
					system.NewMemberResult(26, nil, system.MemberStateReady),
				},
			},
			expRespErr: errors.New("non-existent hosts foo-[1-23], " +
				"non-existent ranks 1-23, check results for failed ranks 0,2"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:       tc.uErr,
				UnaryResponse:    tc.uResp,
				UnaryResponseSet: tc.uResps,
			})

			gotResp, gotErr := SystemStart(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemStartResp{}, system.MemberResult{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemStop(t *testing.T) {
	testHS := hostlist.MustCreateSet("foo-[1-23]")
	testReqHS := new(SystemStopReq)
	testReqHS.Hosts.Replace(testHS)
	testRespHS := new(SystemStopResp)
	testRespHS.AbsentHosts.Replace(testHS)

	testRS := ranklist.MustCreateRankSet("1-23")
	testReqRS := new(SystemStopReq)
	testReqRS.Ranks.Replace(testRS)
	testRespRS := new(SystemStopResp)
	testRespRS.AbsentRanks.Replace(testRS)

	withFull := func(stopReq *SystemStopReq) *SystemStopReq {
		nr := *stopReq
		nr.Full = true
		return &nr
	}

	for name, tc := range map[string]struct {
		req        *SystemStopReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemStopResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemStopReq request"),
		},
		"local failure": {
			req:    new(SystemStopReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemStopReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"request absent host set": {
			req: testReqHS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemStopResp{
				Absenthosts: "foo-[1-23]",
			}),
			expResp:    testRespHS,
			expRespErr: errors.New("non-existent hosts foo-[1-23]"),
		},
		"request absent rank set": {
			req: testReqRS,
			uResp: MockMSResponse("0.0.0.0", nil, &mgmtpb.SystemStopResp{
				Absentranks: "1-23",
			}),
			expResp:    testRespRS,
			expRespErr: errors.New("non-existent ranks 1-23"),
		},
		"request force and full options": {
			req: &SystemStopReq{
				Force: true,
				Full:  true,
			},
			expErr: errors.New("may not be mixed"),
		},
		"negative timeout": {
			req: func() *SystemStopReq {
				req := new(SystemStopReq)
				req.SetTimeout(-time.Second)
				return req
			}(),
			expErr: errors.New("timeout must not be negative"),
		},
		"request full and host set options": {
			req:    withFull(testReqHS),
			expErr: errors.New("may not be mixed"),
		},
		"request full and rank set options": {
			req:    withFull(testReqRS),
			expErr: errors.New("may not be mixed"),
		},
		"multiple member results": {
			req: new(SystemStopReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemStopResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:  1,
						State: system.MemberStateStopped.String(),
					},
					{
						Rank:  2,
						State: system.MemberStateStopped.String(),
					},
					{
						Rank:  0,
						State: system.MemberStateStopped.String(),
					},
					{
						Rank:  3,
						State: system.MemberStateStopped.String(),
					},
				},
			}),
			expResp: &SystemStopResp{
				Results: system.MemberResults{
					system.NewMemberResult(1, nil, system.MemberStateStopped),
					system.NewMemberResult(2, nil, system.MemberStateStopped),
					system.NewMemberResult(0, nil, system.MemberStateStopped),
					system.NewMemberResult(3, nil, system.MemberStateStopped),
				},
			},
		},
		"multiple member results; with errors": {
			req: new(SystemStopReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemStopResp{
				Absenthosts: "foo-[1-23]",
				Absentranks: "1-23",
				Results: []*sharedpb.RankResult{
					{
						Rank:  25,
						State: system.MemberStateStopped.String(),
					},
					{
						Rank: 26, Errored: true, Msg: "fail",
						State: system.MemberStateErrored.String(),
					},
					{
						Rank: 0, Errored: true, Msg: "failed",
						State: system.MemberStateErrored.String(),
					},
					{
						Rank:  27,
						State: system.MemberStateStopped.String(),
					},
				},
			}),
			expResp: &SystemStopResp{
				Results: system.MemberResults{
					system.NewMemberResult(25, nil, system.MemberStateStopped),
					system.NewMemberResult(26, errors.New("fail"),
						system.MemberStateStopped),
					system.NewMemberResult(0, errors.New("failed"),
						system.MemberStateStopped),
					system.NewMemberResult(27, nil, system.MemberStateStopped),
				},
			},
			expRespErr: errors.New("non-existent hosts foo-[1-23], " +
				"non-existent ranks 1-23, check results for failed ranks 0,2"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemStop(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemStopResp{}, system.MemberResult{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemExclude(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemExcludeReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemExcludeResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemExcludeReq request"),
		},
		"local failure": {
			req:    new(SystemExcludeReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemExcludeReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"dual rank": {
			req: new(SystemExcludeReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemExcludeResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:  1,
						State: system.MemberStateAdminExcluded.String(),
					},
					{
						Rank:  0,
						State: system.MemberStateAdminExcluded.String(),
					},
				},
			}),
			expResp: &SystemExcludeResp{
				Results: system.MemberResults{
					system.NewMemberResult(1, nil, system.MemberStateAdminExcluded),
					system.NewMemberResult(0, nil, system.MemberStateAdminExcluded),
				},
			},
		},
		"dual rank; with errors": {
			req: new(SystemExcludeReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemExcludeResp{
				Results: []*sharedpb.RankResult{
					{
						Rank: 24, Errored: true, Msg: "fail",
						State: system.MemberStateErrored.String(),
					},
					{
						Rank: 0, Errored: true, Msg: "failed",
						State: system.MemberStateErrored.String(),
					},
				},
			}),
			expResp: &SystemExcludeResp{
				Results: system.MemberResults{
					system.NewMemberResult(24, errors.New("fail"),
						system.MemberStateStopped),
					system.NewMemberResult(0, errors.New("failed"),
						system.MemberStateStopped),
				},
			},
			expRespErr: errors.New("failed ranks 0,24"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemExclude(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{cmpopts.IgnoreUnexported(SystemExcludeResp{},
				system.MemberResult{})}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemDrain(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemDrainReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemDrainResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemDrainReq request"),
		},
		"local failure": {
			req:    new(SystemDrainReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemDrainReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"dual pools; single rank": {
			req: new(SystemDrainReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemDrainResp{
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      test.MockUUID(1),
						Results: []*sharedpb.RankResult{{Rank: 1}},
					},
					{
						Id:      test.MockUUID(2),
						Results: []*sharedpb.RankResult{{Rank: 1}},
					},
				},
			}),
			expResp: &SystemDrainResp{
				Responses: []*PoolRanksResp{
					{
						ID:      test.MockUUID(1),
						Results: []*PoolRankResult{{Rank: 1}},
					},
					{
						ID:      test.MockUUID(2),
						Results: []*PoolRankResult{{Rank: 1}},
					},
				},
			},
		},
		"dual pools; multiple ranks; with errors": {
			req: new(SystemDrainReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemDrainResp{
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id: test.MockUUID(1),
						Results: []*sharedpb.RankResult{
							{Rank: 0},
							{Rank: 1, Errored: true, Msg: "fail1"},
						},
					},
					{
						Id: test.MockUUID(2),
						Results: []*sharedpb.RankResult{
							{Rank: 0},
							{Rank: 1, Errored: true, Msg: "fail2"},
						},
					},
				},
			}),
			expResp: &SystemDrainResp{
				Responses: []*PoolRanksResp{
					{
						ID: test.MockUUID(1),
						Results: []*PoolRankResult{
							{Rank: 0},
							{Rank: 1, Errored: true, Msg: "fail1"},
						},
					},
					{
						ID: test.MockUUID(2),
						Results: []*PoolRankResult{
							{Rank: 0},
							{Rank: 1, Errored: true, Msg: "fail2"},
						},
					},
				},
			},
			expRespErr: errors.New("rank 1 failed on pool 00000001-0001-0001-0001-000000000001, rank 1 failed on pool 00000002-0002-0002-0002-000000000002"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemDrain(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemDrainResp{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemCleanup(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemCleanupReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemCleanupResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemCleanupReq request"),
		},
		"missing machine name": {
			req:    new(SystemCleanupReq),
			expErr: errors.New("requires a machine name"),
		},
		"local failure": {
			req:    &SystemCleanupReq{Machine: "foo"},
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    &SystemCleanupReq{Machine: "foo"},
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"no cleanup": {
			req: &SystemCleanupReq{Machine: "foo"},
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemCleanupResp{
				Results: []*mgmtpb.SystemCleanupResp_CleanupResult{},
			}),
			expResp: &SystemCleanupResp{},
		},
		"cleanup multiple handles": {
			req: &SystemCleanupReq{Machine: "foo"},
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemCleanupResp{
				Results: []*mgmtpb.SystemCleanupResp_CleanupResult{
					{PoolId: test.MockUUID(1), Count: 10},
					{PoolId: test.MockUUID(2), Count: 20},
				},
			}),
			expResp: &SystemCleanupResp{
				Results: []*CleanupResult{
					{PoolID: test.MockUUID(1), Count: 10},
					{PoolID: test.MockUUID(2), Count: 20},
				},
			},
		},
		"cleanup multiple handles; with errors": {
			req: &SystemCleanupReq{Machine: "foo"},
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemCleanupResp{
				Results: []*mgmtpb.SystemCleanupResp_CleanupResult{
					{
						PoolId: test.MockUUID(1),
						Status: -1, Msg: "fail1",
					},
					{
						PoolId: test.MockUUID(3),
						Status: -1, Msg: "fail3",
					},
					{PoolId: test.MockUUID(2), Count: 20},
				},
			}),
			expResp: &SystemCleanupResp{
				Results: []*CleanupResult{
					{
						PoolID: test.MockUUID(1),
						Status: -1, Msg: "fail1",
					},
					{
						PoolID: test.MockUUID(3),
						Status: -1, Msg: "fail3",
					},
					{PoolID: test.MockUUID(2), Count: 20},
				},
			},
			expRespErr: errors.New("fail1, fail3"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemCleanup(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemCleanupResp{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_System_checkSystemErase(t *testing.T) {
	for name, tc := range map[string]struct {
		sys          string
		uErr, expErr error
		members      []*mgmtpb.SystemMember
	}{
		"failed system query": {
			uErr:   errors.New("system failed"),
			expErr: errors.New("system failed"),
		},
		"not replica": {
			uErr: &system.ErrNotReplica{},
		},
		"raft unavailable": {
			uErr: system.ErrRaftUnavail,
		},
		"empty membership": {},
		"non-empty system name propagated to query": {
			sys: "daos_nonstd",
		},
		"rank not stopped": {
			members: []*mgmtpb.SystemMember{
				{Rank: 0, State: system.MemberStateStopped.String()},
				{Rank: 1, State: system.MemberStateJoined.String()},
			},
			expErr: errors.New("system erase requires the following 1 rank to be stopped: 1"),
		},
		"ranks not stopped": {
			members: []*mgmtpb.SystemMember{
				{Rank: 0, State: system.MemberStateJoined.String()},
				{Rank: 1, State: system.MemberStateStopped.String()},
				{Rank: 5, State: system.MemberStateJoined.String()},
				{Rank: 2, State: system.MemberStateJoined.String()},
				{Rank: 4, State: system.MemberStateJoined.String()},
				{Rank: 3, State: system.MemberStateJoined.String()},
				{Rank: 6, State: system.MemberStateStopped.String()},
			},
			expErr: errors.New("system erase requires the following 5 ranks to be stopped: 0,2-5"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError: tc.uErr,
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.SystemQueryResp{Members: tc.members}),
			})

			err := checkSystemErase(test.Context(t), mi, tc.sys)
			test.CmpErr(t, tc.expErr, err)

			if tc.uErr == nil {
				if len(mi.SentReqs) != 1 {
					t.Fatalf("expected 1 request to be sent, got %d", len(mi.SentReqs))
				}
				queryReq, ok := mi.SentReqs[0].(*SystemQueryReq)
				if !ok {
					t.Fatalf("expected *SystemQueryReq, got %T", mi.SentReqs[0])
				}
				if diff := cmp.Diff(tc.sys, queryReq.Sys); diff != "" {
					t.Fatalf("unexpected system name in query request (-want, +got):\n%s\n", diff)
				}
			}
		})
	}
}

func TestControl_SystemErase(t *testing.T) {
	member1 := system.MockMember(t, 1, system.MemberStateAwaitFormat)
	member3 := system.MockMember(t, 3, system.MemberStateAwaitFormat)
	member3.Addr = member1.Addr
	member2 := system.MockMember(t, 2, system.MemberStateAwaitFormat)
	member4 := system.MockMember(t, 4, system.MemberStateAwaitFormat)
	member4.Addr = member2.Addr
	member5 := system.MockMember(t, 5, system.MemberStateAwaitFormat)
	member6 := system.MockMember(t, 6, system.MemberStateAwaitFormat)
	member6.Addr = member5.Addr
	member7 := system.MockMember(t, 7, system.MemberStateAwaitFormat)
	member8 := system.MockMember(t, 8, system.MemberStateAwaitFormat)
	member8.Addr = member7.Addr
	mockMemberResult := func(m *system.Member, action string, err error, state system.MemberState) *system.MemberResult {
		mr := system.NewMemberResult(m.Rank, err, state, action)
		mr.Addr = m.Addr.String()
		return mr
	}

	for name, tc := range map[string]struct {
		req     *SystemEraseReq
		uErr    error
		uResp   *UnaryResponse
		expResp *SystemEraseResp
		expErr  error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemEraseReq request"),
		},
		"local failure": {
			req:    new(SystemEraseReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemEraseReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"remote unavailable": {
			req:    new(SystemEraseReq),
			uResp:  MockMSResponse("host1", system.ErrRaftUnavail, nil),
			expErr: system.ErrRaftUnavail,
		},
		"single host dual rank": {
			req: new(SystemEraseReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank: member1.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member1.Addr.String(),
					},
					{
						Rank: member2.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member2.Addr.String(),
					},
				},
			}),
			expResp: &SystemEraseResp{
				Results: system.MemberResults{
					mockMemberResult(member1, "system erase", nil, system.MemberStateAwaitFormat),
					mockMemberResult(member2, "system erase", nil, system.MemberStateAwaitFormat),
				},
			},
		},
		"single host dual rank one failed": {
			req: new(SystemEraseReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank: member1.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member1.Addr.String(),
						Errored: true, Msg: "erase failed",
					},
					{
						Rank: member2.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member2.Addr.String(),
					},
				},
			}),
			expResp: &SystemEraseResp{
				HostErrorsResp: MockHostErrorsResp(t,
					&MockHostError{
						Hosts: member1.Addr.String(),
						Error: "1 rank failed: erase failed",
					},
				),
				Results: system.MemberResults{
					mockMemberResult(member1, "system erase", errors.New("erase failed"), system.MemberStateStopped),
					mockMemberResult(member2, "system erase", nil, system.MemberStateAwaitFormat),
				},
			},
		},
		"multiple hosts dual rank mixed results": {
			req: new(SystemEraseReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank: member1.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member1.Addr.String(),
						Errored: true, Msg: "erase failed",
					},
					{
						Rank: member2.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member2.Addr.String(),
					},
					{
						Rank: member3.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member3.Addr.String(),
					},
					{
						Rank: member4.Rank.Uint32(), Action: "system erase",
						State: system.MemberStateAwaitFormat.String(),
						Addr:  member4.Addr.String(),
					},
					{
						Rank: member5.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member5.Addr.String(),
						Errored: true, Msg: "erase failed",
					},
					{
						Rank: member6.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member6.Addr.String(),
						Errored: true, Msg: "something bad",
					},
					{
						Rank: member7.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member7.Addr.String(),
						Errored: true, Msg: "erase failed",
					},
					{
						Rank: member8.Rank.Uint32(), Action: "system erase",
						State:   system.MemberStateErrored.String(),
						Addr:    member8.Addr.String(),
						Errored: true, Msg: "erase failed",
					},
				},
			}),
			expResp: &SystemEraseResp{
				HostErrorsResp: MockHostErrorsResp(t,
					&MockHostError{
						Hosts: hostlist.MustCreateSet(
							member1.Addr.String() + "," + member5.Addr.String(),
						).String(),
						Error: "1 rank failed: erase failed",
					},
					&MockHostError{
						Hosts: member7.Addr.String(),
						Error: "2 ranks failed: erase failed",
					},
					&MockHostError{
						Hosts: member5.Addr.String(),
						Error: "1 rank failed: something bad",
					},
				),
				Results: system.MemberResults{
					mockMemberResult(member1, "system erase", errors.New("erase failed"), system.MemberStateStopped),
					mockMemberResult(member2, "system erase", nil, system.MemberStateAwaitFormat),
					mockMemberResult(member3, "system erase", nil, system.MemberStateAwaitFormat),
					mockMemberResult(member4, "system erase", nil, system.MemberStateAwaitFormat),
					mockMemberResult(member5, "system erase", errors.New("erase failed"), system.MemberStateStopped),
					mockMemberResult(member6, "system erase", errors.New("something bad"), system.MemberStateErrored),
					mockMemberResult(member7, "system erase", errors.New("erase failed"), system.MemberStateStopped),
					mockMemberResult(member8, "system erase", errors.New("erase failed"), system.MemberStateErrored),
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemErase(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_LeaderQuery(t *testing.T) {
	for name, tc := range map[string]struct {
		req     *LeaderQueryReq
		uErr    error
		uResp   *UnaryResponse
		expResp *LeaderQueryResp
		expErr  error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.LeaderQueryReq request"),
		},
		"local failure": {
			req:    new(LeaderQueryReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(LeaderQueryReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"success": {
			req:     new(LeaderQueryReq),
			uResp:   MockMSResponse("host1", nil, &mgmtpb.LeaderQueryResp{}),
			expResp: &LeaderQueryResp{},
		},
		"success; multiple replicas": {
			req: new(LeaderQueryReq),
			uResp: &UnaryResponse{
				Responses: []*HostResponse{
					{
						Addr:    "host1",
						Message: &mgmtpb.LeaderQueryResp{},
					},
					{
						Addr:    "host2",
						Message: &mgmtpb.LeaderQueryResp{},
					},
				},
			},
			expResp: &LeaderQueryResp{},
		},
		"replica failure": {
			req: new(LeaderQueryReq),
			uResp: &UnaryResponse{
				Responses: []*HostResponse{
					{
						Addr:  "host1",
						Error: errors.New("remote failed"),
					},
					{
						Addr:    "host2",
						Message: &mgmtpb.LeaderQueryResp{},
					},
				},
			},
			expResp: &LeaderQueryResp{
				DownReplicas: []string{"host1"},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := LeaderQuery(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_EnginePreflight(t *testing.T) {
	for name, tc := range map[string]struct {
		uErr    error
		uResp   *UnaryResponse
		expErr  error
		expResp *EnginePreflightResp
	}{
		"local failure": {
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"results returned": {
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.EnginePreflightResp{
				Engines: []*mgmtpb.EnginePreflightResp_Engine{
					{Idx: 0, Start: true},
					{Idx: 1, Reason: "rank 2 is Stopped"},
				},
			}),
			expResp: &EnginePreflightResp{
				Engines: []*PreflightResult{
					{Idx: 0, Start: true},
					{Idx: 1, Reason: "rank 2 is Stopped"},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			req := &EnginePreflightReq{
				Engines: []*PreflightEngine{{Idx: 0, Rank: 1}, {Idx: 1, Rank: 2}},
			}
			gotResp, gotErr := EnginePreflight(test.Context(t), mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_SystemJoin_RetryableErrors(t *testing.T) {
	for name, testErr := range map[string]error{
		"system not formatted": system.ErrUninitialized,
		"system unavailable":   system.ErrRaftUnavail,
		"connection closed":    FaultConnectionClosed(""),
		"connection refused":   FaultConnectionRefused(""),
		"network unreachable":  FaultConnectionNetUnreachable(""),
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", testErr, nil),
					MockMSResponse("", nil, &mgmtpb.JoinResp{Rank: 42}),
				},
			})

			gotResp, gotErr := SystemJoin(test.Context(t), client, &SystemJoinReq{})
			if gotErr != nil {
				t.Fatalf("unexpected error: %v", gotErr)
			}

			expResp := &SystemJoinResp{Rank: 42, State: system.MemberStateJoined}
			if diff := cmp.Diff(expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_SystemJoin_NonRetryableErrors(t *testing.T) {
	for name, testErr := range map[string]error{
		"connection bad host": FaultConnectionBadHost("badhost"),
		"connection no route": FaultConnectionNoRoute("10.0.0.1"),
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", testErr, nil),
					MockMSResponse("", nil, &mgmtpb.JoinResp{Rank: 42}),
				},
			})

			_, gotErr := SystemJoin(test.Context(t), client, &SystemJoinReq{})
			test.CmpErr(t, testErr, gotErr)
		})
	}
}

func TestControl_SystemJoin_Timeouts(t *testing.T) {
	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		expResp *SystemJoinResp
		expErr  error
	}{
		"outer context is canceled; request times out": {
			mic: &MockInvokerConfig{
				ReqTimeout: 1 * time.Nanosecond,
				UnaryResponseDelays: [][]time.Duration{
					{time.Millisecond},
				},
			},
			expErr: FaultRpcTimeout(&SystemJoinReq{unaryRequest: unaryRequest{request: request{timeout: 1 * time.Nanosecond}}}),
		},
		"inner context is canceled; request is retried": {
			mic: &MockInvokerConfig{
				ReqTimeout:   500 * time.Millisecond, // outer timeout
				RetryTimeout: 10 * time.Millisecond,  // inner timeout
				UnaryResponseSet: []*UnaryResponse{
					{
						fromMS: true,
						Responses: []*HostResponse{
							{
								Error: FaultConnectionClosed(""),
							},
							{
								Error: FaultConnectionRefused(""),
							},
							{
								// should be delayed to trigger inner timeout
								Error: errors.New("the timeout should be retried"),
							},
						},
					},
					// on retry, the request should succeed
					MockMSResponse("", nil, &mgmtpb.JoinResp{Rank: 42}),
				},
				UnaryResponseDelays: [][]time.Duration{
					{
						2 * time.Millisecond,
						5 * time.Millisecond,
						20 * time.Millisecond,
					},
				},
			},
			expResp: &SystemJoinResp{Rank: 42, State: system.MemberStateJoined},
		},
		"MS response contains timeout; request is retried": {
			mic: &MockInvokerConfig{
				ReqTimeout:   100 * time.Millisecond, // outer timeout
				RetryTimeout: 10 * time.Millisecond,  // inner timeout
				UnaryResponseSet: []*UnaryResponse{
					{
						fromMS: true,
						Responses: []*HostResponse{
							{
								Error: FaultConnectionClosed(""),
							},
							{
								Error: FaultConnectionRefused(""),
							},
							{
								Error: context.DeadlineExceeded,
							},
						},
					},
					// on retry, the request should succeed
					MockMSResponse("", nil, &mgmtpb.JoinResp{Rank: 42}),
				},
			},
			expResp: &SystemJoinResp{Rank: 42, State: system.MemberStateJoined},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			ctx := test.Context(t)
			client := NewMockInvoker(log, tc.mic)
			gotResp, gotErr := SystemJoin(ctx, client, &SystemJoinReq{})
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defResCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_SystemSetAttr(t *testing.T) {
	for name, tc := range map[string]struct {
		req    *SystemSetAttrReq
		mic    *MockInvokerConfig
		expErr error
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"req fails": {
			req: &SystemSetAttrReq{
				Attributes: map[string]string{
					"foo": "bar",
				},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", errors.New("error"), nil),
				},
			},
			expErr: errors.New("error"),
		},
		"empty attributes": {
			req: &SystemSetAttrReq{
				Attributes: map[string]string{},
			},
			expErr: errors.New("cannot be empty"),
		},
		"success": {
			req: &SystemSetAttrReq{
				Attributes: map[string]string{
					"foo": "bar",
					"baz": "qux",
				},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, tc.mic)
			gotErr := SystemSetAttr(test.Context(t), client, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func TestControl_SystemGetAttr(t *testing.T) {
	for name, tc := range map[string]struct {
		req     *SystemGetAttrReq
		mic     *MockInvokerConfig
		expResp *SystemGetAttrResp
		expErr  error
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"req fails": {
			req: &SystemGetAttrReq{
				Keys: []string{"foo", "baz"},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", errors.New("error"), nil),
				},
			},
			expErr: errors.New("error"),
		},
		"success": {
			req: &SystemGetAttrReq{
				Keys: []string{"foo", "baz"},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", nil, &mgmtpb.SystemGetAttrResp{
						Attributes: map[string]string{
							"foo": "bar",
							"baz": "qux",
						},
					}),
				},
			},
			expResp: &SystemGetAttrResp{
				Attributes: map[string]string{
					"foo": "bar",
					"baz": "qux",
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, tc.mic)
			gotResp, gotErr := SystemGetAttr(test.Context(t), client, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_SystemRebuildManage(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemRebuildManageReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemRebuildManageResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemRebuildManageReq request"),
		},
		"opcode not supplied": {
			req:    new(SystemRebuildManageReq),
			expErr: errors.New("invalid pool-rebuild opcode"),
		},
		"local failure": {
			req:    &SystemRebuildManageReq{OpCode: PoolRebuildOpCodeStart},
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    &SystemRebuildManageReq{OpCode: PoolRebuildOpCodeStart},
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"no pools; rebuild-stop no-op": {
			req:     &SystemRebuildManageReq{OpCode: PoolRebuildOpCodeStop},
			uResp:   MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemRebuildManageResp{}),
			expResp: &SystemRebuildManageResp{},
		},
		"dual pools; rebuild-start": {
			req: &SystemRebuildManageReq{OpCode: PoolRebuildOpCodeStart},
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:     test.MockUUID(1),
						OpCode: uint32(PoolRebuildOpCodeStart),
					},
					{
						Id:     test.MockUUID(2),
						OpCode: uint32(PoolRebuildOpCodeStart),
					},
				},
			}),
			expResp: &SystemRebuildManageResp{
				Results: []*PoolRebuildManageResult{
					{
						ID:     test.MockUUID(1),
						OpCode: PoolRebuildOpCodeStart,
					},
					{
						ID:     test.MockUUID(2),
						OpCode: PoolRebuildOpCodeStart,
					},
				},
			},
		},
		"dual pools; rebuild-stop; with errors": {
			req: &SystemRebuildManageReq{OpCode: PoolRebuildOpCodeStop},
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:      test.MockUUID(1),
						OpCode:  uint32(PoolRebuildOpCodeStop),
						Errored: true,
						Msg:     "fail1",
					},
					{
						Id:      test.MockUUID(2),
						OpCode:  uint32(PoolRebuildOpCodeStop),
						Errored: true,
						Msg:     "fail2",
					},
				},
			}),
			expResp: &SystemRebuildManageResp{
				Results: []*PoolRebuildManageResult{
					{
						ID:      test.MockUUID(1),
						OpCode:  PoolRebuildOpCodeStop,
						Errored: true,
						Msg:     "fail1",
					},
					{
						ID:      test.MockUUID(2),
						OpCode:  PoolRebuildOpCodeStop,
						Errored: true,
						Msg:     "fail2",
					},
				},
			},
			expRespErr: errors.Errorf("pool-rebuild stop failed on pool %s: %s, pool-rebuild "+
				"stop failed on pool %s: %s", test.MockUUID(1), "fail1", test.MockUUID(2),
				"fail2"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemRebuildManage(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemRebuildManageResp{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemSelfHealEval(t *testing.T) {
	for name, tc := range map[string]struct {
		req        *SystemSelfHealEvalReq
		uErr       error
		uResp      *UnaryResponse
		expErr     error
		expResp    *SystemSelfHealEvalResp
		expRespErr error
	}{
		"nil req": {
			req:    nil,
			expErr: errors.New("nil *control.SystemSelfHealEvalReq request"),
		},
		"local failure": {
			req:    new(SystemSelfHealEvalReq),
			uErr:   errors.New("local failed"),
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req:    new(SystemSelfHealEvalReq),
			uResp:  MockMSResponse("host1", errors.New("remote failed"), nil),
			expErr: errors.New("remote failed"),
		},
		"success": {
			req:     new(SystemSelfHealEvalReq),
			uResp:   MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.DaosResp{}),
			expResp: new(SystemSelfHealEvalResp),
		},
		"failure": {
			req: new(SystemSelfHealEvalReq),
			uResp: MockMSResponse("10.0.0.1:10001", nil, &mgmtpb.DaosResp{
				Status: -1,
			}),
			expErr: errors.New("DER_UNKNOWN"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{
				UnaryError:    tc.uErr,
				UnaryResponse: tc.uResp,
			})

			gotResp, gotErr := SystemSelfHealEval(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(SystemSelfHealEvalResp{}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			test.CmpErr(t, tc.expRespErr, gotResp.Errors())
		})
	}
}

func TestControl_SystemSelfHealEval_RetryableErrors(t *testing.T) {
	for name, testErr := range map[string]error{
		"system unavailable":     system.ErrRaftUnavail,
		"leader step-up":         system.ErrLeaderStepUpInProgress,
		"connection closed":      FaultConnectionClosed(""),
		"connection refused":     FaultConnectionRefused(""),
		"network unreachable":    FaultConnectionNetUnreachable(""),
		"not leader":             &system.ErrNotLeader{LeaderHint: "host1", Replicas: []string{"host2"}},
		"not replica":            &system.ErrNotReplica{Replicas: []string{"host1", "host2"}},
		"data plane not started": &fault.Fault{Code: code.ServerDataPlaneNotStarted},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", testErr, nil),
					MockMSResponse("", nil, &mgmtpb.DaosResp{}),
				},
			})

			gotResp, gotErr := SystemSelfHealEval(test.Context(t), client, &SystemSelfHealEvalReq{})
			if gotErr != nil {
				t.Fatalf("unexpected error: %v", gotErr)
			}

			expResp := new(SystemSelfHealEvalResp)
			if diff := cmp.Diff(expResp, gotResp, cmpopts.IgnoreUnexported(SystemSelfHealEvalResp{})); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_SystemSelfHealEval_NonRetryableErrors(t *testing.T) {
	for name, tc := range map[string]struct {
		testErr error
		expErr  error
	}{
		"system uninitialized": {
			testErr: system.ErrUninitialized,
			expErr:  system.ErrUninitialized,
		},
		"generic error": {
			testErr: errors.New("something went wrong"),
			expErr:  errors.New("something went wrong"),
		},
		"connection bad host": {
			testErr: FaultConnectionBadHost("badhost"),
			expErr:  FaultConnectionBadHost("badhost"),
		},
		"connection no route": {
			testErr: FaultConnectionNoRoute("10.0.0.1"),
			expErr:  FaultConnectionNoRoute("10.0.0.1"),
		},
		"member exists": {
			testErr: system.ErrRankExists(1),
			expErr:  system.ErrRankExists(1),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			client := NewMockInvoker(log, &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("", tc.testErr, nil),
					MockMSResponse("", nil, &mgmtpb.DaosResp{}),
				},
			})

			_, gotErr := SystemSelfHealEval(test.Context(t), client, &SystemSelfHealEvalReq{})
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}
