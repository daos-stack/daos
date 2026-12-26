//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/dustin/go-humanize"
	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/proto/convert"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/fault"
	"github.com/daos-stack/daos/src/control/fault/code"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/server/storage"
	"github.com/daos-stack/daos/src/control/system"
)

func rankSetCmpOpt() []cmp.Option {
	return []cmp.Option{
		cmp.Transformer("RankSet", func(in *ranklist.RankSet) *[]ranklist.Rank {
			if in == nil {
				return nil
			}

			ranks := in.Ranks()
			return &ranks
		}),
	}
}

func TestControl_PoolDestroy(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolDestroyReq
		expErr error
	}{
		"local failure": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"-DER_GRPVER is retried": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.GroupVersionMismatch, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolDestroyResp{}),
				},
			},
		},
		"-DER_AGAIN is retried": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TryAgain, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolDestroyResp{}),
				},
			},
		},
		"-DER_HG is retried": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.MercuryError, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolDestroyResp{}),
				},
			},
		},
		"ErrPoolNotFound on first try is not retried": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", system.ErrPoolUUIDNotFound(test.MockPoolUUID()), nil),
				},
			},
			expErr: system.ErrPoolUUIDNotFound(test.MockPoolUUID()),
		},
		"ErrPoolNotFound on retry is treated as success": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TimedOut, nil),
					MockMSResponse("host1", system.ErrPoolUUIDNotFound(test.MockPoolUUID()), nil),
				},
			},
		},
		"DataPlaneNotStarted error is retried": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.ServerDataPlaneNotStarted}, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolDestroyResp{}),
				},
			},
		},
		"success": {
			req: &PoolDestroyReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolDestroyResp{},
				),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolDestroy(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func TestControl_PoolUpgrade(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolUpgradeReq
		expErr error
	}{
		"local failure": {
			req: &PoolUpgradeReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolUpgradeReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"-DER_GRPVER is retried": {
			req: &PoolUpgradeReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.GroupVersionMismatch, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"-DER_AGAIN is retried": {
			req: &PoolUpgradeReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TryAgain, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"success": {
			req: &PoolUpgradeReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolUpgrade(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func TestControl_PoolRanksReq_Convert(t *testing.T) {
	req := &PoolRanksReq{
		ID:        "foo",
		Ranks:     []ranklist.Rank{1, 2, 3},
		TargetIdx: []uint32{1, 2},
		Force:     true,
	}

	cmpOpt := cmpopts.IgnoreUnexported(mgmtpb.PoolDrainReq{}, mgmtpb.PoolExcludeReq{})

	drainPB := new(mgmtpb.PoolDrainReq)
	if err := convert.Types(req, drainPB); err != nil {
		t.Fatal(err)
	}
	expDrainPB := &mgmtpb.PoolDrainReq{
		Id:        "foo",
		TargetIdx: []uint32{1, 2},
	}
	if diff := cmp.Diff(expDrainPB, drainPB, cmpOpt); diff != "" {
		t.Fatalf("Unexpected drain request (-want, +got):\n%s\n", diff)
	}

	excludePB := new(mgmtpb.PoolExcludeReq)
	if err := convert.Types(req, excludePB); err != nil {
		t.Fatal(err)
	}
	expExcludePB := &mgmtpb.PoolExcludeReq{
		Id:        "foo",
		TargetIdx: []uint32{1, 2},
		Force:     true,
	}
	if diff := cmp.Diff(expExcludePB, excludePB, cmpOpt); diff != "" {
		t.Fatalf("Unexpected exclude request (-want, +got):\n%s\n", diff)
	}
}

func TestControl_PoolRanksResp_Errors(t *testing.T) {
	for name, tc := range map[string]struct {
		resp   *PoolRanksResp
		expErr error
	}{
		"nil resp": {
			expErr: errors.New("nil"),
		},
		"empty id": {
			resp: &PoolRanksResp{},
		},
		"no results": {
			resp: &PoolRanksResp{
				ID: test.MockUUID(),
			},
		},
		"success": {
			resp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1}, {Rank: 2},
				},
			},
		},
		"failure": {
			resp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1},
					{Rank: 2, Errored: true, Msg: "bad"},
					{Rank: 3, Errored: true, Msg: "bad"},
					{Rank: 4},
					{Rank: 5, Errored: true, Msg: "bad"},
				},
			},
			expErr: errors.Errorf("ranks [2-3,5] failed on pool %s", test.MockUUID()),
		},
		"failure; empty id": {
			resp: &PoolRanksResp{
				Results: []*PoolRankResult{
					{Rank: 2, Errored: true, Msg: "bad"},
					{Rank: 3, Errored: true, Msg: "bad"},
				},
			},
			expErr: errors.New("ranks [2-3] failed on pool <unknown>"),
		},
		"reintegration still being prepared": {
			resp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 2, Errored: true, Msg: "preparing"},
					{Rank: 3, Errored: true, Msg: "preparing"},
				},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{3},
			},
			expErr: errors.Wrapf(daos.ReintPreparing, "nothing reintegrated on pool %s",
				test.MockUUID()),
		},
		"reintegration still being prepared; no rank named or listed": {
			resp: &PoolRanksResp{
				ID:        test.MockUUID(),
				Preparing: true,
			},
			expErr: errors.Wrapf(daos.ReintPreparing, "nothing reintegrated on pool %s",
				test.MockUUID()),
		},
	} {
		t.Run(name, func(t *testing.T) {
			gotErr := tc.resp.Errors()
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.resp != nil && tc.resp.Preparing {
				// The status is what callers and the JSON output get.
				test.AssertEqual(t, daos.ReintPreparing, errors.Cause(gotErr), "")
			}
		})
	}
}

func TestControl_PoolRanksResp_RebuildTriggered(t *testing.T) {
	for name, tc := range map[string]struct {
		resp   *PoolRanksResp
		expRes bool
	}{
		"nil resp": {},
		"all ranks failed": {
			resp: &PoolRanksResp{
				Results: []*PoolRankResult{{Rank: 1, Errored: true, Msg: "bad"}},
			},
		},
		"success; nothing reported": {
			resp:   &PoolRanksResp{Results: []*PoolRankResult{{Rank: 1}}},
			expRes: true,
		},
		"success; rebuild scheduled": {
			resp: &PoolRanksResp{
				Results: []*PoolRankResult{{Rank: 1}},
				Rebuild: PoolReintRebuildScheduled,
			},
			expRes: true,
		},
		"success; no rebuild scheduled": {
			resp: &PoolRanksResp{
				Results: []*PoolRankResult{{Rank: 1}},
				Rebuild: PoolReintRebuildNotScheduled,
			},
		},
		"still being prepared": {
			resp: &PoolRanksResp{
				Results:   []*PoolRankResult{{Rank: 1, Errored: true, Msg: "preparing"}},
				Preparing: true,
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			test.AssertEqual(t, tc.expRes, tc.resp.RebuildTriggered(), "")
		})
	}
}

// What reintegrate adds to the response is left out of the JSON unless reported, so that the
// output of the other operations and of an engine reporting nothing is unchanged.
func TestControl_PoolRanksResp_JSON(t *testing.T) {
	for name, tc := range map[string]struct {
		resp    *PoolRanksResp
		expJSON string
		expBack *PoolRanksResp // if not what was encoded
	}{
		"nothing reported": {
			resp: &PoolRanksResp{
				ID:      "p1",
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2, Errored: true, Msg: "bad"}},
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":false,"msg":""},` +
				`{"rank":2,"errored":true,"msg":"bad"}]}`,
		},
		"modes and rebuild": {
			resp: &PoolRanksResp{
				ID:      "p1",
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{
						Rank:   1,
						Mode:   PoolReintModeIncrPartialFull,
						Reason: PoolReintReasonSatisfied,
					},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildScheduled,
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":false,"msg":""},` +
				`{"rank":2,"errored":false,"msg":""}],"rank_info":[` +
				`{"rank":1,"mode":"incr_partial_full","reason":"satisfied"},` +
				`{"rank":2,"mode":"skipped","reason":"none"}],"rebuild":"scheduled"}`,
		},
		"still being prepared": {
			resp: &PoolRanksResp{
				ID:             "p1",
				Results:        []*PoolRankResult{{Rank: 1, Errored: true, Msg: "m"}},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{1},
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":true,"msg":"m"}],` +
				`"preparing":true,"preparing_ranks":[1]}`,
		},
		"still being prepared; no rank listed; the list is there and empty": {
			resp: &PoolRanksResp{
				ID:             "p1",
				Results:        []*PoolRankResult{{Rank: 1, Errored: true, Msg: "m"}},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{},
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":true,"msg":"m"}],` +
				`"preparing":true,"preparing_ranks":[]}`,
		},
		"still being prepared; nil list; the list is there and empty": {
			resp: &PoolRanksResp{
				ID:        "p1",
				Results:   []*PoolRankResult{{Rank: 1, Errored: true, Msg: "m"}},
				Preparing: true,
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":true,"msg":"m"}],` +
				`"preparing":true,"preparing_ranks":[]}`,
			expBack: &PoolRanksResp{
				ID:             "p1",
				Results:        []*PoolRankResult{{Rank: 1, Errored: true, Msg: "m"}},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{},
			},
		},
		"values not known to this version are kept": {
			resp: &PoolRanksResp{
				ID:      "p1",
				Results: []*PoolRankResult{{Rank: 1}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: 77, Reason: 99},
				},
				Rebuild: 55,
			},
			expJSON: `{"id":"p1","results":[{"rank":1,"errored":false,"msg":""}],` +
				`"rank_info":[{"rank":1,"mode":"77","reason":"99"}],"rebuild":"55"}`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			got, err := json.Marshal(tc.resp)
			if err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, tc.expJSON, string(got), "")

			// Names are read back, as are the numbers the MS sends.
			back := new(PoolRanksResp)
			if err := json.Unmarshal(got, back); err != nil {
				t.Fatal(err)
			}
			if tc.expBack == nil {
				tc.expBack = tc.resp
			}
			if diff := cmp.Diff(tc.expBack, back); diff != "" {
				t.Fatalf("Unexpected decoded response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolExclude(t *testing.T) {
	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *PoolRanksReq
		expErr  error
		expResp *PoolRanksResp
	}{
		"local failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "local failed",
					},
				},
			},
		},
		"remote failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "remote failed",
					},
				},
			},
		},
		"DataPlaneNotStarted error is retried": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.ServerDataPlaneNotStarted},
						nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{}),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 2}},
			},
		},
		"success": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{1, 2, 3},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				// PoolExclude server mgmtSvc gRPC handler to return success for
				// each rank call.
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{}),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1}, {Rank: 2}, {Rank: 3},
				},
			},
		},
		"mixed results; all targets": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{0, 1, 2, 3},
			},
			mic: &MockInvokerConfig{
				// PoolExclude server mgmtSvc gRPC handler to return different resp
				// for each rank call.
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{}),
					MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{
						Status: int32(daos.MiscError),
					}),
					MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{}),
					MockMSResponse("host1", nil, &mgmtpb.PoolExcludeResp{
						Status: int32(daos.IOError),
					}),
				},
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 0},
					{
						Rank:    1,
						Errored: true,
						Msg:     "DER_MISC(-1025): Miscellaneous error",
					},
					{Rank: 2},
					{
						Rank:    3,
						Errored: true,
						Msg:     "DER_IO(-2001): I / O error",
					},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			resp, gotErr := PoolExclude(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpt := cmpopts.IgnoreUnexported(mgmtpb.PoolRanksResp{})
			if diff := cmp.Diff(tc.expResp, resp, cmpOpt); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolDrain(t *testing.T) {
	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *PoolRanksReq
		expErr  error
		expResp *PoolRanksResp
	}{
		"local failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "local failed",
					},
				},
			},
		},
		"remote failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "remote failed",
					},
				},
			},
		},
		"DataPlaneNotStarted error is retried": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.ServerDataPlaneNotStarted},
						nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{}),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 2}},
			},
		},
		"success": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{1, 2, 3},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				// PoolDrain server mgmtSvc gRPC handler to return success for
				// each rank call.
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{}),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1}, {Rank: 2}, {Rank: 3},
				},
			},
		},
		"mixed results; all targets": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{0, 1, 2, 3},
			},
			mic: &MockInvokerConfig{
				// PoolDrain server mgmtSvc gRPC handler to return different resp
				// for each rank call.
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{}),
					MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{
						Status: int32(daos.MiscError),
					}),
					MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{}),
					MockMSResponse("host1", nil, &mgmtpb.PoolDrainResp{
						Status: int32(daos.IOError),
					}),
				},
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 0},
					{
						Rank:    1,
						Errored: true,
						Msg:     "DER_MISC(-1025): Miscellaneous error",
					},
					{Rank: 2},
					{
						Rank:    3,
						Errored: true,
						Msg:     "DER_IO(-2001): I / O error",
					},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			resp, gotErr := PoolDrain(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpt := cmpopts.IgnoreUnexported(mgmtpb.PoolRanksResp{})
			if diff := cmp.Diff(tc.expResp, resp, cmpOpt); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolReintegrate(t *testing.T) {
	wait, noWait := true, false
	// What an engine replies when no target of the ranks is to be changed.
	nothingDone := &mgmtpb.PoolReintResp{
		RankInfo: []*mgmtpb.PoolReintRankInfo{
			{Rank: 1, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
			{Rank: 2, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
		},
		Rebuild: mgmtpb.PoolReintResp_NOT_SCHEDULED,
	}

	for name, tc := range map[string]struct {
		mic            *MockInvokerConfig
		req            *PoolRanksReq
		expErr         error
		expResp        *PoolRanksResp
		expInvokeCount int
		expLogMsg      string
		// Whether a wait for the rebuild is to follow, if it is to be checked.
		expTriggered *bool
	}{
		"local failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "local failed",
					},
				},
			},
		},
		"remote failure": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{
						Rank:    2,
						Errored: true,
						Msg:     "remote failed",
					},
				},
			},
		},
		"DataPlaneNotStarted error is retried": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.ServerDataPlaneNotStarted},
						nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{}),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 2}},
			},
		},
		"success; single rank": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{}),
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 2}},
			},
			expInvokeCount: 1,
			expLogMsg:      "reintegrate rank/targets: 2/[]",
		},
		"success": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{1, 2, 3},
				TargetIdx: []uint32{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{}),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1}, {Rank: 2}, {Rank: 3},
				},
			},
			// All ranks, each with the target indexes, sent in one request.
			expInvokeCount: 1,
			expLogMsg:      "reintegrate rank/targets: 1/[1 2 3] 2/[1 2 3] 3/[1 2 3]",
		},
		"reserved target index; single rank": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{2},
				TargetIdx: []uint32{1, math.MaxUint32},
			},
			expErr: errors.New("invalid target index 4294967295"),
		},
		"reserved target index; multiple ranks": {
			req: &PoolRanksReq{
				ID:        test.MockUUID(),
				Ranks:     []ranklist.Rank{1, 2},
				TargetIdx: []uint32{math.MaxUint32},
			},
			expErr: errors.New("invalid target index 4294967295"),
		},
		"multiple ranks; failure applies to all ranks": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", daos.Busy, nil),
			},
			expResp: func() *PoolRanksResp {
				msg := daos.Busy.Error()
				return &PoolRanksResp{
					ID: test.MockUUID(),
					Results: []*PoolRankResult{
						{Rank: 1, Errored: true, Msg: msg},
						{Rank: 2, Errored: true, Msg: msg},
						{Rank: 3, Errored: true, Msg: msg},
					},
				}
			}(),
			expInvokeCount: 1,
			expLogMsg:      "reintegrate rank/targets: 1/[] 2/[] 3/[]",
		},
		"multiple ranks; remote failure applies to all ranks": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1, Errored: true, Msg: "remote failed"},
					{Rank: 2, Errored: true, Msg: "remote failed"},
				},
			},
			expInvokeCount: 1,
		},
		"success; modes and rebuild reported as they are": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2, 3, 4, 5},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{
					RankInfo: []*mgmtpb.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   mgmtpb.PoolReintRankInfo_INCREMENTAL,
							Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
						},
						{
							Rank:   2,
							Mode:   mgmtpb.PoolReintRankInfo_INCR_PARTIAL_FULL,
							Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
						},
						{
							Rank:   3,
							Mode:   mgmtpb.PoolReintRankInfo_FULL,
							Reason: mgmtpb.PoolReintRankInfo_NOT_ALIGNED,
						},
						{Rank: 4, Mode: mgmtpb.PoolReintRankInfo_NOT_APPLICABLE},
						{Rank: 5, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
					},
					Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
				}),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 1}, {Rank: 2}, {Rank: 3}, {Rank: 4}, {Rank: 5},
				},
				RankInfo: []*PoolReintRankInfo{
					{
						Rank:   1,
						Mode:   PoolReintModeIncremental,
						Reason: PoolReintReasonSatisfied,
					},
					{
						Rank:   2,
						Mode:   PoolReintModeIncrPartialFull,
						Reason: PoolReintReasonSatisfied,
					},
					{
						Rank:   3,
						Mode:   PoolReintModeFull,
						Reason: PoolReintReasonNotAligned,
					},
					{Rank: 4, Mode: PoolReintModeNotApplicable},
					{Rank: 5, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildScheduled,
			},
			expInvokeCount: 1,
		},
		"success; nothing done": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{
					RankInfo: []*mgmtpb.PoolReintRankInfo{
						{Rank: 1, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
						{Rank: 2, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
					},
					Rebuild: mgmtpb.PoolReintResp_NOT_SCHEDULED,
				}),
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeSkipped},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildNotScheduled,
			},
			expInvokeCount: 1,
			expTriggered:   &noWait,
		},
		"timeout of an attempt, then nothing done: not known": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TimedOut, nil),
					MockMSResponse("host1", nil, nothingDone),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeUnknown},
					{Rank: 2, Mode: PoolReintModeUnknown},
				},
				Rebuild: PoolReintRebuildUnknown,
			},
			expInvokeCount: 2,
			expTriggered:   &wait,
		},
		"pool locked, then nothing done: as reported": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.SystemPoolLocked},
						nil),
					MockMSResponse("host1", nil, nothingDone),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeSkipped},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildNotScheduled,
			},
			expInvokeCount: 2,
			expTriggered:   &noWait,
		},
		"not the leader, then nothing done: as reported": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &system.ErrNotLeader{
						LeaderHint: "host1",
						Replicas:   []string{"host1"},
					}, nil),
					MockMSResponse("host1", nil, nothingDone),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeSkipped},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildNotScheduled,
			},
			expInvokeCount: 2,
			expTriggered:   &noWait,
		},
		"timeout of an attempt, then the work done: as reported": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TimedOut, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{
						RankInfo: []*mgmtpb.PoolReintRankInfo{
							{Rank: 1, Mode: mgmtpb.PoolReintRankInfo_FULL},
							{Rank: 2, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
						},
						Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
					}),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeFull},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildScheduled,
			},
			expInvokeCount: 2,
			expTriggered:   &wait,
		},
		"timeout of an attempt, then one rank done without a rebuild: as reported": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TimedOut, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{
						RankInfo: []*mgmtpb.PoolReintRankInfo{
							{Rank: 1, Mode: mgmtpb.PoolReintRankInfo_NOT_APPLICABLE},
							{Rank: 2, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
						},
						Rebuild: mgmtpb.PoolReintResp_NOT_SCHEDULED,
					}),
				},
			},
			expResp: &PoolRanksResp{
				ID:      test.MockUUID(),
				Results: []*PoolRankResult{{Rank: 1}, {Rank: 2}},
				RankInfo: []*PoolReintRankInfo{
					{Rank: 1, Mode: PoolReintModeNotApplicable},
					{Rank: 2, Mode: PoolReintModeSkipped},
				},
				Rebuild: PoolReintRebuildNotScheduled,
			},
			expInvokeCount: 2,
			expTriggered:   &noWait,
		},
		"still being prepared; multiple ranks; ranks not ready named": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2, 3},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", &system.ErrPoolReintPreparing{
					Ranks: []ranklist.Rank{2, 3},
				}, nil),
			},
			expResp: func() *PoolRanksResp {
				msg := daos.ReintPreparing.Error()
				return &PoolRanksResp{
					ID: test.MockUUID(),
					Results: []*PoolRankResult{
						{Rank: 1, Errored: true, Msg: msg},
						{Rank: 2, Errored: true, Msg: msg},
						{Rank: 3, Errored: true, Msg: msg},
					},
					Preparing:      true,
					PreparingRanks: []ranklist.Rank{2, 3},
				}
			}(),
			// Not retried here.
			expInvokeCount: 1,
		},
		"still being prepared; multiple ranks; no rank named": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{1, 2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", &system.ErrPoolReintPreparing{},
					nil),
			},
			expResp: func() *PoolRanksResp {
				msg := daos.ReintPreparing.Error()
				return &PoolRanksResp{
					ID: test.MockUUID(),
					Results: []*PoolRankResult{
						{Rank: 1, Errored: true, Msg: msg},
						{Rank: 2, Errored: true, Msg: msg},
					},
					Preparing:      true,
					PreparingRanks: []ranklist.Rank{},
				}
			}(),
			expInvokeCount: 1,
		},
		"still being prepared; single rank; status only": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", daos.ReintPreparing, nil),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 2, Errored: true, Msg: daos.ReintPreparing.Error()},
				},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{},
			},
			expInvokeCount: 1,
		},
		"still being prepared; status in the response": {
			req: &PoolRanksReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolReintResp{
					Status:         int32(daos.ReintPreparing),
					PreparingRanks: []uint32{2},
				}),
			},
			expResp: &PoolRanksResp{
				ID: test.MockUUID(),
				Results: []*PoolRankResult{
					{Rank: 2, Errored: true, Msg: daos.ReintPreparing.Error()},
				},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{2},
			},
			expInvokeCount: 1,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			resp, gotErr := PoolReintegrate(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				test.AssertEqual(t, 0, mi.GetInvokeCount(), "unexpected request")
				return
			}

			cmpOpt := cmpopts.IgnoreUnexported(mgmtpb.PoolRanksResp{})
			if diff := cmp.Diff(tc.expResp, resp, cmpOpt); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
			if tc.expInvokeCount != 0 {
				test.AssertEqual(t, tc.expInvokeCount, mi.GetInvokeCount(),
					"unexpected number of requests")
			}
			if tc.expTriggered != nil {
				test.AssertEqual(t, *tc.expTriggered, resp.RebuildTriggered(),
					"unexpected wait for the rebuild")
			}
			if tc.expResp.Preparing {
				// Never a success, whether or not a rank is named.
				test.AssertFalse(t, resp.HasSuccess(), "unexpected success")
				test.AssertEqual(t, daos.ReintPreparing, errors.Cause(resp.Errors()),
					"unexpected error")
			}
			if !strings.Contains(buf.String(), tc.expLogMsg) {
				t.Fatalf("expected log to contain %q", tc.expLogMsg)
			}
		})
	}
}

func TestControl_WaitForPoolRebuild(t *testing.T) {
	doneResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
		Rebuild: &mgmtpb.PoolRebuildStatus{State: mgmtpb.PoolRebuildStatus_DONE},
	})
	busyResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
		Rebuild: &mgmtpb.PoolRebuildStatus{State: mgmtpb.PoolRebuildStatus_BUSY},
	})
	idleResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
		Rebuild: &mgmtpb.PoolRebuildStatus{State: mgmtpb.PoolRebuildStatus_IDLE},
	})
	failedResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
		Rebuild: &mgmtpb.PoolRebuildStatus{
			State:  mgmtpb.PoolRebuildStatus_DONE,
			Status: int32(daos.MiscError),
		},
	})
	stoppedResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
		Rebuild: &mgmtpb.PoolRebuildStatus{
			State:  mgmtpb.PoolRebuildStatus_IDLE,
			Status: int32(daos.OpCanceled),
		},
	})
	missingRebuildResp := MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{})

	for name, tc := range map[string]struct {
		mic        *MockInvokerConfig
		cancelCtx  bool
		expErr     error
		expQueries int
	}{
		"already done": {
			mic: &MockInvokerConfig{
				UnaryResponse: doneResp,
			},
			expQueries: 1,
		},
		"transitions to done": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{idleResp, busyResp, doneResp},
			},
			expQueries: 3,
		},
		"done with nonzero error is a failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: failedResp,
			},
			expErr: errors.New("rebuild failed"),
		},
		"transitions to failed": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{idleResp, busyResp, failedResp},
			},
			expErr: errors.New("rebuild failed"),
		},
		"stopped before completing is a failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: stoppedResp,
			},
			expErr: errors.New("rebuild stopped before completing"),
		},
		"query error propagates": {
			mic: &MockInvokerConfig{
				UnaryError: errors.New("network down"),
			},
			expErr: errors.New("pool query while waiting for pool state: network down"),
		},
		"missing rebuild status is an error": {
			mic: &MockInvokerConfig{
				UnaryResponse: missingRebuildResp,
			},
			expErr: errors.New("pool rebuild status missing from query response"),
		},
		"context cancellation aborts wait": {
			mic: &MockInvokerConfig{
				UnaryResponse: idleResp,
			},
			cancelCtx: true,
			expErr:    context.Canceled,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}
			mi := NewMockInvoker(log, mic)

			ctx, cancel := context.WithCancel(test.Context(t))
			defer cancel()
			if tc.cancelCtx {
				cancel()
			}

			gotErr := WaitForPoolRebuild(ctx, mi, test.MockUUID(), time.Microsecond)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

func TestControl_PoolEvict(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolEvictReq
		expErr error
	}{
		"local failure": {
			req: &PoolEvictReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolEvictReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"success": {
			req: &PoolEvictReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolEvictResp{},
				),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolEvict(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func TestControl_PoolDiscardEnums_JSON(t *testing.T) {
	for _, tc := range []struct {
		value fmt.Stringer
		name  string
	}{
		{PoolDiscardOutcomeUnknown, "unknown"},
		{PoolDiscardOutcomeAccepted, "accepted"},
		{PoolDiscardOutcomeReused, "reused"},
		{PoolDiscardOutcomeRejected, "rejected"},
		{PoolDiscardOutcomeNotSent, "not_sent"},
		{PoolDiscardNever, "never"},
		{PoolDiscardDiscarding, "discarding"},
		{PoolDiscardQuiescing, "quiescing"},
		{PoolDiscardDone, "done"},
		{PoolDiscardFailed, "failed"},
		{PoolDiscardSourceUnknown, "unknown"},
		{PoolDiscardSourceManual, "manual"},
		{PoolDiscardSourceAutomatic, "automatic"},
		{PoolDiscardOutcome(99), "invalid"},
		{PoolDiscardPhase(99), "invalid"},
		{PoolDiscardPhase(-1), "invalid"},
		{PoolDiscardSource(99), "invalid"},
	} {
		t.Run(fmt.Sprintf("%T/%d", tc.value, tc.value), func(t *testing.T) {
			if got := tc.value.String(); got != tc.name {
				t.Fatalf("expected name %q, got %q", tc.name, got)
			}
			data, err := json.Marshal(tc.value)
			if err != nil {
				t.Fatal(err)
			}
			if want := fmt.Sprintf("%q", tc.name); string(data) != want {
				t.Fatalf("expected string JSON %s, got %s", want, data)
			}
			if tc.name == "invalid" {
				return
			}
			inputs := []string{
				string(data), strings.ToUpper(string(data)),
				fmt.Sprintf("%d", tc.value), fmt.Sprintf(`"%d"`, tc.value),
			}
			for _, input := range inputs {
				got := reflect.New(reflect.TypeOf(tc.value))
				if err := json.Unmarshal([]byte(input), got.Interface()); err != nil {
					t.Fatalf("failed to decode %s: %s", input, err)
				}
				if diff := cmp.Diff(tc.value, got.Elem().Interface()); diff != "" {
					t.Fatalf("unexpected decoded enum (-want, +got):\n%s", diff)
				}
			}
		})
	}
}

func TestControl_PoolDiscardEnums_InvalidJSON(t *testing.T) {
	outcome, phase, source := PoolDiscardOutcomeAccepted, PoolDiscardDone, PoolDiscardSourceManual
	for name, target := range map[string]json.Unmarshaler{
		"outcome": &outcome, "phase": &phase, "source": &source,
	} {
		t.Run(name, func(t *testing.T) {
			before := reflect.ValueOf(target).Elem().Interface()
			inputs := []string{
				`"unrecognized"`, `"invalid"`, `"INVALID"`, `null`, `true`,
				`99`, `"99"`, `-1`, `"-1"`, `2147483648`, `"2147483648"`,
			}
			if name == "phase" {
				inputs = append(inputs, `"unknown"`, `"UNKNOWN"`)
			}
			for _, input := range inputs {
				if err := json.Unmarshal([]byte(input), target); err == nil {
					t.Fatalf("expected an error for %s", input)
				}
				if got := reflect.ValueOf(target).Elem().Interface(); got != before {
					t.Fatalf("invalid JSON changed enum from %v to %v", before, got)
				}
			}
		})
	}
}

func TestControl_PoolDiscard(t *testing.T) {
	unknownResult := func(rank ranklist.Rank) *PoolDiscardRankResult {
		return &PoolDiscardRankResult{
			Rank: rank, Status: int32(daos.ProtocolError), Outcome: PoolDiscardOutcomeUnknown,
		}
	}
	for name, tc := range map[string]struct {
		mic        *MockInvokerConfig
		req        *PoolDiscardReq
		expResp    *PoolDiscardResp
		expErr     error
		expRankErr error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"empty pool id": {
			req: &PoolDiscardReq{
				Ranks: []ranklist.Rank{2},
			},
			expErr: errors.New("empty pool id"),
		},
		"no ranks": {
			req: &PoolDiscardReq{
				ID: test.MockUUID(),
			},
			expErr: errors.New("no ranks in request"),
		},
		"excessive quiesce": {
			req: &PoolDiscardReq{
				ID:         test.MockUUID(),
				Ranks:      []ranklist.Rank{2},
				QuiesceSec: daos.PoolDiscardMaxQuiesceSec + 1,
			},
			expErr: errors.New("quiesce-sec must not exceed 1800"),
		},
		"maximum quiesce": {
			req: &PoolDiscardReq{
				ID:         test.MockUUID(),
				Ranks:      []ranklist.Rank{2},
				QuiesceSec: daos.PoolDiscardMaxQuiesceSec,
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
					},
				}),
			},
			expResp: &PoolDiscardResp{
				Results: []*PoolDiscardRankResult{
					{Rank: 2, Outcome: PoolDiscardOutcomeAccepted},
				},
			},
		},
		"local failure": {
			req: &PoolDiscardReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolDiscardReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"discard refused by leader": {
			req: &PoolDiscardReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Status: int32(daos.MiscError),
				}),
			},
			expErr: errors.New("pool discard submission failed"),
		},
		"missing result": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{
				{Rank: 1, Outcome: PoolDiscardOutcomeAccepted},
				unknownResult(2),
			}},
			expErr: errors.New("check 'query-discard' before resubmitting: expected 2 discard results, got 1"),
		},
		"malformed results preserve valid ranks": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2, 3, 4, 5, 6}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 2, Outcome: 99},
						{Rank: 3, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED, Status: int32(daos.MiscError)},
						nil,
						{Rank: 99, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 6, Outcome: mgmtpb.PoolDiscardResp_RankResult_REUSED},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{
				{Rank: 1, Outcome: PoolDiscardOutcomeAccepted},
				unknownResult(2), unknownResult(3), unknownResult(4), unknownResult(5),
				{Rank: 6, Outcome: PoolDiscardOutcomeReused},
			}},
			expErr: errors.New("invalid discard outcome 99 for rank 2"),
		},
		"invalid rejected status preserves accepted ranks": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_REJECTED, Status: 0},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{
				{Rank: 1, Outcome: PoolDiscardOutcomeAccepted},
				unknownResult(2),
			}},
			expErr: errors.Errorf("invalid discard status 0 for rank 2 outcome %d", PoolDiscardOutcomeRejected),
		},
		"duplicate results stay unconfirmed": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2, 3, 4}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_REJECTED, Status: int32(daos.MiscError)},
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 4, Outcome: mgmtpb.PoolDiscardResp_RankResult_REUSED},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{
				unknownResult(1), unknownResult(2), unknownResult(3),
				{Rank: 4, Outcome: PoolDiscardOutcomeReused},
			}},
			expErr: errors.New("duplicate discard result for rank 1"),
		},
		"unexpected rank": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 99, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{unknownResult(1)}},
			expErr:  errors.New("unexpected discard result for rank 99"),
		},
		"extra result preserves accepted ranks": {
			req: &PoolDiscardReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_REUSED},
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 99, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
					},
				}),
			},
			expResp: &PoolDiscardResp{Results: []*PoolDiscardRankResult{
				{Rank: 1, Outcome: PoolDiscardOutcomeAccepted},
				{Rank: 2, Outcome: PoolDiscardOutcomeReused},
			}},
			expErr: errors.New("expected 2 discard results, got 3"),
		},
		"mixed outcomes and duplicate input ranks": {
			req: &PoolDiscardReq{
				ID: test.MockUUID(), Ranks: []ranklist.Rank{5, 3, 2, 1, 4, 2}, QuiesceSec: 180,
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
					Results: []*mgmtpb.PoolDiscardResp_RankResult{
						{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
						{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_REUSED},
						{Rank: 3, Outcome: mgmtpb.PoolDiscardResp_RankResult_REJECTED, Status: int32(daos.MiscError)},
						{Rank: 4, Outcome: mgmtpb.PoolDiscardResp_RankResult_NOT_SENT, Status: int32(daos.MiscError)},
						{Rank: 5, Outcome: mgmtpb.PoolDiscardResp_RankResult_UNKNOWN, Status: int32(daos.MiscError)},
					},
				}),
			},
			expResp: &PoolDiscardResp{
				Results: []*PoolDiscardRankResult{
					{Rank: 1, Outcome: PoolDiscardOutcomeAccepted},
					{Rank: 2, Outcome: PoolDiscardOutcomeReused},
					{Rank: 3, Outcome: PoolDiscardOutcomeRejected, Status: int32(daos.MiscError)},
					{Rank: 4, Outcome: PoolDiscardOutcomeNotSent, Status: int32(daos.MiscError)},
					{Rank: 5, Outcome: PoolDiscardOutcomeUnknown, Status: int32(daos.MiscError)},
				},
			},
			expRankErr: errors.New("pool discard acceptance not confirmed on rank(s) [3-5]"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := PoolDiscard(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if diff := cmp.Diff(tc.expResp, gotResp); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
			if tc.expErr == nil {
				test.CmpErr(t, tc.expRankErr, gotResp.Errors())
			}
		})
	}
}

func TestControl_PoolDiscardQuery(t *testing.T) {
	unknownState := func(rank ranklist.Rank) *PoolDiscardRankState {
		return &PoolDiscardRankState{Rank: rank, QueryStatus: int32(daos.ProtocolError)}
	}
	for name, tc := range map[string]struct {
		mic        *MockInvokerConfig
		req        *PoolDiscardQueryReq
		expResp    *PoolDiscardQueryResp
		expErr     error
		expRankErr error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"empty pool id": {
			req: &PoolDiscardQueryReq{
				Ranks: []ranklist.Rank{2},
			},
			expErr: errors.New("empty pool id"),
		},
		"no ranks": {
			req: &PoolDiscardQueryReq{
				ID: test.MockUUID(),
			},
			expErr: errors.New("no ranks in request"),
		},
		"local failure": {
			req: &PoolDiscardQueryReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolDiscardQueryReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"query refused by leader": {
			req: &PoolDiscardQueryReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{2},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					Status: int32(daos.MiscError),
				}),
			},
			expErr: errors.New("pool discard query failed"),
		},
		"missing state": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{2, 3}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{{Rank: 2}},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				{Rank: 2}, unknownState(3),
			}},
			expErr: errors.New("expected 2 discard query states, got 1"),
		},
		"malformed states preserve valid ranks": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2, 3, 4}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{
						{Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42},
						nil,
						{Rank: 99},
						{Rank: 4, QueryStatus: int32(daos.MiscError)},
					},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				{Rank: 1, Phase: PoolDiscardDone, DoneAgeSec: 42},
				unknownState(2), unknownState(3),
				{Rank: 4, QueryStatus: int32(daos.MiscError)},
			}},
			expErr: errors.New("invalid discard query state for some rank"),
		},
		"duplicate states clear metadata and stay unknown": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2, 3, 4}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{
						{
							Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_FAILED,
							DoneAgeSec: 999, Status: int32(daos.MiscError),
							Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 99,
						},
						{Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_QUIESCING},
						{Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42},
						{Rank: 4, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING},
					},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				unknownState(1), unknownState(2), unknownState(3),
				{Rank: 4, Phase: PoolDiscardDiscarding},
			}},
			expErr: errors.New("duplicate discard query state for rank 1"),
		},
		"unexpected rank": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{{Rank: 99}},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{unknownState(1)}},
			expErr:  errors.New("unexpected discard query state for rank 99"),
		},
		"extra state preserves valid ranks": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1, 2}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{
						{Rank: 2, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING},
						{Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42},
						{Rank: 99},
					},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				{Rank: 1, Phase: PoolDiscardDone, DoneAgeSec: 42},
				{Rank: 2, Phase: PoolDiscardDiscarding},
			}},
			expErr: errors.New("expected 2 discard query states, got 3"),
		},
		"unrecognized metadata is preserved": {
			req: &PoolDiscardQueryReq{ID: test.MockUUID(), Ranks: []ranklist.Rank{1}},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{{Rank: 1, Phase: 99, Source: 99}},
				}),
			},
			expResp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{{Rank: 1, Phase: 99, Source: 99}}},
		},
		"success with metadata and duplicate input ranks": {
			req: &PoolDiscardQueryReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{3, 2, 1, 2, 4},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
					States: []*mgmtpb.PoolDiscardQueryResp_RankState{
						{
							Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING,
							Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 7,
						},
						{
							Rank: 2, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42,
							Source: mgmtpb.PoolDiscardQueryResp_RankState_AUTOMATIC, MapVersion: 8,
						},
						{
							Rank: 3, Phase: mgmtpb.PoolDiscardQueryResp_RankState_FAILED,
							Status: int32(daos.MiscError),
						},
						{
							Rank: 4, QueryStatus: int32(daos.MiscError),
							Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 999,
							Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 99,
						},
					},
				}),
			},
			expResp: &PoolDiscardQueryResp{
				States: []*PoolDiscardRankState{
					{Rank: 1, Phase: PoolDiscardDiscarding, Source: PoolDiscardSourceManual, MapVersion: 7},
					{
						Rank: 2, Phase: PoolDiscardDone, DoneAgeSec: 42,
						Source: PoolDiscardSourceAutomatic, MapVersion: 8,
					},
					{Rank: 3, Phase: PoolDiscardFailed, Status: int32(daos.MiscError)},
					{
						Rank: 4, QueryStatus: int32(daos.MiscError),
						Phase: PoolDiscardDone, DoneAgeSec: 999,
						Source: PoolDiscardSourceManual, MapVersion: 99,
					},
				},
			},
			expRankErr: errors.New("pool discard query failed on rank(s) 4"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := PoolDiscardQuery(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if diff := cmp.Diff(tc.expResp, gotResp); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
			if tc.expErr == nil {
				test.CmpErr(t, tc.expRankErr, gotResp.Errors())
			}
		})
	}
}

func TestControl_PoolDiscardQueryResp_Errors(t *testing.T) {
	for name, tc := range map[string]struct {
		resp   *PoolDiscardQueryResp
		expErr error
	}{
		"nil response": {
			expErr: errors.New("nil *control.PoolDiscardQueryResp"),
		},
		"empty states": {
			resp:   &PoolDiscardQueryResp{},
			expErr: errors.New("no pool discard query states"),
		},
		"nil state": {
			resp:   &PoolDiscardQueryResp{States: []*PoolDiscardRankState{nil}},
			expErr: errors.New("nil pool discard query state"),
		},
		"retrieved phases are not query failures": {
			resp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				{Rank: 1, Phase: PoolDiscardNever},
				{Rank: 2, Phase: PoolDiscardDiscarding},
				{Rank: 3, Phase: PoolDiscardQuiescing},
				{Rank: 4, Phase: PoolDiscardDone},
				{Rank: 5, Phase: PoolDiscardFailed, Status: int32(daos.MiscError)},
			}},
		},
		"query failures are sorted and deduplicated": {
			resp: &PoolDiscardQueryResp{States: []*PoolDiscardRankState{
				{Rank: 4, QueryStatus: int32(daos.MiscError), Phase: PoolDiscardDone, DoneAgeSec: 999},
				{Rank: 2, QueryStatus: int32(daos.ProtocolError)},
				{Rank: 3, QueryStatus: 1},
				{Rank: 2, QueryStatus: int32(daos.MiscError)},
				{Rank: 1, Phase: PoolDiscardFailed, Status: int32(daos.MiscError)},
			}},
			expErr: errors.New("pool discard query failed on rank(s) [2-4]"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			test.CmpErr(t, tc.expErr, tc.resp.Errors())
		})
	}
}

func TestControl_PoolExtend(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		expErr error
	}{
		"ranks already in pool": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", daos.Exists, nil),
			},
			expErr: errors.New("some ranks are already in the pool, specify only new ranks"),
		},
		"other failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", daos.InvalidInput, nil),
			},
			expErr: daos.InvalidInput,
		},
		"success": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolExtendResp{}),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := &PoolExtendReq{
				ID:    test.MockUUID(),
				Ranks: []ranklist.Rank{0, 1},
			}
			gotErr := PoolExtend(test.Context(t), NewMockInvoker(log, tc.mic), req)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

func strVal(s string) daos.PoolPropertyValue {
	v := daos.PoolPropertyValue{}
	v.SetString(s)
	return v
}

func TestControl_PoolCreateReq_Convert(t *testing.T) {
	req := &PoolCreateReq{
		User:       "bob",
		UserGroup:  "work",
		NumSvcReps: 2,
		TotalBytes: 1,
		TierRatio:  []float64{0.06, 0.94},
		NumRanks:   3,
		Ranks:      []ranklist.Rank{1, 2, 3},
		TierBytes:  []uint64{humanize.GiByte, 10 * humanize.GiByte},
		MemRatio:   0.55,
		Properties: []*daos.PoolProperty{
			{
				Name:   "label",
				Number: daos.PoolPropertyLabel,
				Value:  strVal("foo"),
			},
		},
	}
	reqPB := new(mgmtpb.PoolCreateReq)
	if err := convert.Types(req, reqPB); err != nil {
		t.Fatal(err)
	}
	expReqPB := &mgmtpb.PoolCreateReq{
		User:       "bob",
		UserGroup:  "work",
		NumSvcReps: 2,
		TotalBytes: 1,
		TierRatio:  []float64{0.06, 0.94},
		NumRanks:   3,
		Ranks:      []uint32{1, 2, 3},
		TierBytes:  []uint64{humanize.GiByte, 10 * humanize.GiByte},
		MemRatio:   0.55,
		Properties: []*mgmtpb.PoolProperty{
			{Number: 1, Value: &mgmtpb.PoolProperty_Strval{"foo"}},
		},
	}

	cmpOpt := cmpopts.IgnoreUnexported(mgmtpb.PoolCreateReq{}, mgmtpb.PoolProperty{})
	if diff := cmp.Diff(expReqPB, reqPB, cmpOpt); diff != "" {
		t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
	}
}

func TestControl_poolCreateReqChkSizes(t *testing.T) {
	tierRatios := []float64{0.06, 0.94}
	sameTierRatios := []float64{0.80, 0.80}
	tierBytes := []uint64{humanize.GiByte * 6, humanize.GiByte * 94}

	for name, tc := range map[string]struct {
		req              PoolCreateReq
		getMaxScm        uint64
		getMaxNvme       uint64
		getMaxErr        error
		expNrGetMaxCalls int
		expReq           *PoolCreateReq
		expErr           error
	}{
		"empty request": {
			expErr: errors.New("unexpected param"),
		},
		"diff tier ratios but no total": {
			req: PoolCreateReq{
				TierRatio: tierRatios,
			},
			expErr: errors.New("no total size"),
		},
		"auto-total-size": {
			req: PoolCreateReq{
				TierRatio:  tierRatios,
				TotalBytes: humanize.GiByte * 20,
			},
			expReq: &PoolCreateReq{
				TierRatio:  tierRatios,
				TotalBytes: humanize.GiByte * 20,
			},
		},
		"auto-percentage-size; not enough capacity": {
			req: PoolCreateReq{
				TierRatio: sameTierRatios,
			},
			expErr: errors.New("Not enough SCM"),
		},
		"auto-percentage-size; no nvme": {
			req: PoolCreateReq{
				TierRatio: sameTierRatios,
			},
			getMaxScm:        100 * humanize.GiByte,
			expNrGetMaxCalls: 1,
			expReq: &PoolCreateReq{
				TierBytes: []uint64{80 * humanize.GiByte, 0},
			},
		},
		"auto-percentage-size": {
			req: PoolCreateReq{
				TierRatio: sameTierRatios,
			},
			getMaxScm:        100 * humanize.GiByte,
			getMaxNvme:       200 * humanize.GiByte,
			expNrGetMaxCalls: 1,
			expReq: &PoolCreateReq{
				TierBytes: []uint64{80 * humanize.GiByte, 160 * humanize.GiByte},
			},
		},
		"manual-size": {
			req: PoolCreateReq{
				TierBytes: tierBytes,
			},
			expReq: &PoolCreateReq{
				TierBytes: tierBytes,
			},
		},
		"tier bytes and ratio": {
			req: PoolCreateReq{
				TierBytes: tierBytes,
				TierRatio: tierRatios,
			},
			expErr: errors.New("unexpected param"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			nrGetMaxCalls := 0
			getMaxPoolSz := func(createReq *PoolCreateReq) (uint64, uint64, error) {
				nrGetMaxCalls++
				return tc.getMaxScm, tc.getMaxNvme, tc.getMaxErr
			}

			gotErr := poolCreateReqChkSizes(log, getMaxPoolSz, &tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expNrGetMaxCalls, nrGetMaxCalls,
				"unexpected number of calls to getMaxPoolSize()")

			cmpOpt := cmpopts.IgnoreUnexported(PoolCreateReq{},
				daos.PoolPropertyValue{})
			if tc.expReq == nil {
				t.Fatalf("expected request not given in test case %s", name)
			}
			if diff := cmp.Diff(*tc.expReq, tc.req, cmpOpt); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolCreate(t *testing.T) {
	mockTierRatios := []float64{0.06, 0.94}
	mockTierBytes := []uint64{humanize.GiByte * 6, humanize.GiByte * 94}
	validReq := &PoolCreateReq{
		TierBytes: []uint64{
			humanize.GiByte * 6,
			humanize.GiByte * 10,
		},
	}
	customPoolUUID := test.MockPoolUUID()

	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *PoolCreateReq
		expResp *PoolCreateResp
		cmpUUID bool
		expErr  error
	}{
		"local failure": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"non-retryable failure": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.IOError, nil),
				},
			},
			expErr: daos.IOError,
		},
		"missing storage params": {
			req:    &PoolCreateReq{},
			expErr: errors.New("unexpected parameters"),
		},
		"bad storage params; unequal ratios with no total bytes": {
			req: &PoolCreateReq{
				TierRatio: mockTierRatios,
			},
			expErr: errors.New("different tier ratios with no total"),
		},
		"bad storage params; missing tier ratio": {
			req: &PoolCreateReq{
				TotalBytes: humanize.GiByte * 20,
			},
			expErr: errors.New("unexpected parameters"),
		},
		"bad storage params; incorrect length tier ratio": {
			req: &PoolCreateReq{
				TierRatio:  []float64{0.06},
				TotalBytes: humanize.GiByte * 20,
			},
			expErr: errors.New("unexpected parameters"),
		},
		"bad storage params; unexpected total bytes": {
			req: &PoolCreateReq{
				TierBytes:  mockTierBytes,
				TotalBytes: humanize.GiByte * 20,
			},
			expErr: errors.New("unexpected parameters"),
		},
		"bad storage params; unexpected tier ratio": {
			req: &PoolCreateReq{
				TierBytes: mockTierBytes,
				TierRatio: mockTierRatios,
			},
			expErr: errors.New("unexpected parameters"),
		},
		"bad storage params; incorrect length tier bytes": {
			req: &PoolCreateReq{
				TierBytes: []uint64{humanize.GiByte * 20},
			},
			expErr: errors.New("unexpected parameters"),
		},
		"bad label": {
			req: &PoolCreateReq{
				TierRatio:  mockTierRatios,
				TotalBytes: humanize.GiByte * 20,
				Properties: []*daos.PoolProperty{
					{
						Name:   "label",
						Number: daos.PoolPropertyLabel,
						Value:  strVal("yikes!"),
					},
				},
			},
			expErr: errors.New("invalid label"),
		},
		"create -DER_TIMEDOUT is retried": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TimedOut, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolCreateResp{}),
				},
			},
			expResp: &PoolCreateResp{},
		},
		"create -DER_GRPVER is retried": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.GroupVersionMismatch, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolCreateResp{}),
				},
			},
			expResp: &PoolCreateResp{},
		},
		"create -DER_AGAIN is retried": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TryAgain, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolCreateResp{}),
				},
			},
			expResp: &PoolCreateResp{},
		},
		"create DataPlaneNotStarted error is retried": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", &fault.Fault{Code: code.ServerDataPlaneNotStarted}, nil),
					MockMSResponse("host1", nil, &mgmtpb.PoolCreateResp{}),
				},
			},
			expResp: &PoolCreateResp{},
		},
		"success": {
			req: &PoolCreateReq{
				TierRatio:  mockTierRatios,
				TotalBytes: humanize.GiByte * 20,
				Properties: []*daos.PoolProperty{
					{
						Name:   "label",
						Number: daos.PoolPropertyLabel,
						Value:  strVal("foo"),
					},
				},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolCreateResp{
						SvcLdr:   1,
						SvcReps:  []uint32{0, 1, 2},
						TgtRanks: []uint32{0, 1, 2},
					},
				),
			},
			expResp: &PoolCreateResp{
				Leader:   1,
				SvcReps:  []uint32{0, 1, 2},
				TgtRanks: []uint32{0, 1, 2},
			},
		},
		"success no props": {
			req: validReq,
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolCreateResp{
						SvcLdr:   2,
						SvcReps:  []uint32{0, 1, 2},
						TgtRanks: []uint32{0, 1, 2},
					},
				),
			},
			expResp: &PoolCreateResp{
				Leader:   2,
				SvcReps:  []uint32{0, 1, 2},
				TgtRanks: []uint32{0, 1, 2},
			},
		},
		"custom UUID": {
			req: &PoolCreateReq{
				UUID:       customPoolUUID,
				TierRatio:  mockTierRatios,
				TotalBytes: humanize.GiByte * 20,
				Properties: []*daos.PoolProperty{
					{
						Name:   "label",
						Number: daos.PoolPropertyLabel,
						Value:  strVal("foo"),
					},
				},
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolCreateResp{
						SvcLdr:   1,
						SvcReps:  []uint32{0, 1, 2},
						TgtRanks: []uint32{0, 1, 2},
					},
				),
			},
			expResp: &PoolCreateResp{
				UUID:     customPoolUUID.String(),
				Leader:   1,
				SvcReps:  []uint32{0, 1, 2},
				TgtRanks: []uint32{0, 1, 2},
			},
			cmpUUID: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := PoolCreate(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			var cmpOpts cmp.Options
			if !tc.cmpUUID {
				cmpOpts = append(cmpOpts, cmpopts.IgnoreFields(PoolCreateResp{}, "UUID"))
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_UpdateState(t *testing.T) {
	poolUUID := test.MockPoolUUID()

	for name, tc := range map[string]struct {
		pqr      *PoolQueryResp
		expState string
	}{
		"Pool state as Ready": {
			pqr: &PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:         poolUUID,
					TotalTargets: 1,
				},
			},
			expState: daos.PoolServiceStateReady.String(),
		},
		"Pool state as TargetsExcluded": {
			pqr: &PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:            poolUUID,
					TotalTargets:    2,
					DisabledTargets: 1,
					State:           daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:   daos.PoolRebuildStateBusy,
						Objects: 1,
						Records: 2,
					},
				},
			},
			expState: daos.PoolServiceStateTargetsExcluded.String(),
		},
		"Pool state as Unknown": {
			pqr: &PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:         poolUUID,
					TotalTargets: 0,
					State:        daos.PoolServiceStateReady,
				},
			},
			expState: daos.PoolServiceStateUnknown.String(),
		},
		"Pool state as Default": {
			pqr: &PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:         poolUUID,
					TotalTargets: 1,
					State:        daos.PoolServiceStateUnknown,
				},
			},
			expState: daos.PoolServiceStateReady.String(),
		},
	} {
		t.Run(name, func(t *testing.T) {
			tc.pqr.UpdateState()

			if diff := cmp.Diff(tc.expState, tc.pqr.State.String()); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolQueryResp_MarshalJSON(t *testing.T) {
	poolUUID := test.MockPoolUUID()

	for name, tc := range map[string]struct {
		pqr *PoolQueryResp
		exp string
	}{
		"nil": {
			exp: "null",
		},
		"null rankset": {
			pqr: &PoolQueryResp{
				Status: 42,
				PoolInfo: daos.PoolInfo{
					QueryMask:        daos.DefaultPoolQueryMask,
					State:            daos.PoolServiceStateReady,
					UUID:             poolUUID,
					TotalTargets:     1,
					ActiveTargets:    2,
					TotalEngines:     3,
					DisabledTargets:  4,
					Version:          5,
					ServiceLeader:    6,
					ServiceReplicas:  []ranklist.Rank{0, 1, 2},
					PoolLayoutVer:    7,
					UpgradeLayoutVer: 8,
					SelfHealPolicy:   "exclude;rebuild",
				},
			},
			exp: `{"query_mask":"disabled_engines,rebuild,space","state":"Ready","uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"svc_ldr":6,"svc_reps":[0,1,2],"rebuild":null,"tier_stats":null,"pool_layout_ver":7,"upgrade_layout_ver":8,"mem_file_bytes":0,"md_on_ssd_active":false,"self_heal_policy":"exclude;rebuild","status":42}`,
		},
		"valid rankset default query": {
			pqr: &PoolQueryResp{
				Status: 42,
				PoolInfo: daos.PoolInfo{
					QueryMask:        daos.DefaultPoolQueryMask,
					State:            daos.PoolServiceStateReady,
					UUID:             poolUUID,
					TotalTargets:     1,
					ActiveTargets:    2,
					TotalEngines:     3,
					DisabledTargets:  4,
					Version:          5,
					ServiceLeader:    6,
					ServiceReplicas:  []ranklist.Rank{0, 1, 2},
					EnabledRanks:     ranklist.MustCreateRankSet("[0-3,5]"),
					DisabledRanks:    &ranklist.RankSet{},
					PoolLayoutVer:    7,
					UpgradeLayoutVer: 8,
					MemFileBytes:     1000,
					MdOnSsdActive:    true,
					SelfHealPolicy:   "exclude;rebuild",
				},
			},
			exp: `{"query_mask":"disabled_engines,rebuild,space","state":"Ready","uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"svc_ldr":6,"svc_reps":[0,1,2],"rebuild":null,"tier_stats":null,"enabled_ranks":[0,1,2,3,5],"disabled_ranks":[],"pool_layout_ver":7,"upgrade_layout_ver":8,"mem_file_bytes":1000,"md_on_ssd_active":true,"self_heal_policy":"exclude;rebuild","status":42}`,
		},
		"valid rankset health query": {
			pqr: &PoolQueryResp{
				Status: 42,
				PoolInfo: daos.PoolInfo{
					QueryMask:        daos.HealthOnlyPoolQueryMask,
					State:            daos.PoolServiceStateReady,
					UUID:             poolUUID,
					TotalTargets:     1,
					ActiveTargets:    2,
					TotalEngines:     3,
					DisabledTargets:  4,
					Version:          5,
					ServiceLeader:    6,
					ServiceReplicas:  []ranklist.Rank{0, 1, 2},
					DisabledRanks:    &ranklist.RankSet{},
					DeadRanks:        ranklist.MustCreateRankSet("[7,8,9]"),
					PoolLayoutVer:    7,
					UpgradeLayoutVer: 8,
				},
			},
			exp: `{"query_mask":"dead_engines,disabled_engines,rebuild","state":"Ready","uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"svc_ldr":6,"svc_reps":[0,1,2],"rebuild":null,"tier_stats":null,"disabled_ranks":[],"dead_ranks":[7,8,9],"pool_layout_ver":7,"upgrade_layout_ver":8,"mem_file_bytes":0,"md_on_ssd_active":false,"self_heal_policy":"","status":42}`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			got, err := json.Marshal(tc.pqr)
			if err != nil {
				t.Fatalf("Unexpected error: %s\n", err.Error())
			}

			if diff := cmp.Diff(tc.exp, string(got)); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolQueryResp_UnmarshalJSON(t *testing.T) {
	poolUUID := test.MockPoolUUID()

	for name, tc := range map[string]struct {
		data    string
		expResp PoolQueryResp
		expErr  error
	}{
		"null rankset": {
			data: `{"enabled_ranks":null,"disabled_ranks":null,"status":0,"uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"svc_ldr":6,"svc_reps":null,"rebuild":null,"tier_stats":null,"pool_layout_ver":7,"upgrade_layout_ver":8}`,
			expResp: PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     1,
					ActiveTargets:    2,
					TotalEngines:     3,
					DisabledTargets:  4,
					Version:          5,
					ServiceLeader:    6,
					PoolLayoutVer:    7,
					UpgradeLayoutVer: 8,
				},
			},
		},
		"valid rankset": {
			data: `{"enabled_ranks":"[0,1-3,5]","dead_ranks":"[4]","disabled_ranks":"[]","status":0,"uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"svc_ldr":6,"svc_reps":null,"rebuild":null,"tier_stats":null,"pool_layout_ver":7,"upgrade_layout_ver":8,"mem_file_bytes":1000,"self_heal_policy":"exclude;rebuild"}`,
			expResp: PoolQueryResp{
				Status: 0,
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     1,
					ActiveTargets:    2,
					TotalEngines:     3,
					DisabledTargets:  4,
					Version:          5,
					ServiceLeader:    6,
					EnabledRanks:     ranklist.MustCreateRankSet("[0-3,5]"),
					DisabledRanks:    &ranklist.RankSet{},
					DeadRanks:        ranklist.MustCreateRankSet("[4]"),
					PoolLayoutVer:    7,
					UpgradeLayoutVer: 8,
					MemFileBytes:     1000,
					SelfHealPolicy:   "exclude;rebuild",
				},
			},
		},
		"invalid resp": {
			data:   `a cow goes quack`,
			expErr: errors.New("invalid character"),
		},
		"invalid rankset": {
			data:   `{"enabled_ranks":"a cow goes quack","disabled_ranks":null,"status":0,"uuid":"` + poolUUID.String() + `","total_targets":1,"active_targets":2,"total_engines":3,"disabled_targets":4,"version":5,"leader":6,"svc_reps":null,"rebuild":null,"tier_stats":null,"pool_layout_ver":7,"upgrade_layout_ver":8}`,
			expErr: errors.New("unexpected alphabetic character(s)"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			var gotResp PoolQueryResp
			err := json.Unmarshal([]byte(tc.data), &gotResp)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, rankSetCmpOpt()...); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestControl_PoolQueryResp_UpdateSelfHealPolicy(t *testing.T) {
	type prop struct {
		number uint32
		value  interface{}
	}
	makePropResp := func(props ...prop) *mgmtpb.PoolGetPropResp {
		pbProps := make([]*mgmtpb.PoolProperty, 0, len(props))
		for _, p := range props {
			switch v := p.value.(type) {
			case string:
				pbProps = append(pbProps, &mgmtpb.PoolProperty{
					Number: p.number,
					Value:  &mgmtpb.PoolProperty_Strval{Strval: v},
				})
			case int:
				pbProps = append(pbProps, &mgmtpb.PoolProperty{
					Number: p.number,
					Value:  &mgmtpb.PoolProperty_Numval{Numval: uint64(v)},
				})
			}
		}
		return &mgmtpb.PoolGetPropResp{
			Properties: pbProps,
		}
	}
	selfHealPropNum := propWithVal("self_heal", "").Number

	for name, tc := range map[string]struct {
		getPropResp *mgmtpb.PoolGetPropResp
		getPropErr  error
		expValue    string
		expErr      string
	}{
		"no properties returned": {
			getPropResp: makePropResp(), // no properties
			expValue:    "exclude;rebuild",
		},
		"single string value; not set value ignored": {
			getPropResp: makePropResp(prop{selfHealPropNum, "rebuild"}),
			expValue:    "exclude;rebuild",
		},
		"single num value": {
			getPropResp: makePropResp(prop{selfHealPropNum, daos.PoolSelfHealingAutoRebuild}),
			expValue:    "rebuild",
		},
		"multiple properties returned": {
			getPropResp: makePropResp(
				prop{selfHealPropNum, daos.PoolSelfHealingAutoRebuild},
				prop{selfHealPropNum, daos.PoolSelfHealingAutoExclude},
			),
			expErr: "> 1 occurrences of prop 4",
		},
		"get-prop returns error": {
			getPropErr: errors.New("something bad"),
			expErr:     "something bad",
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", tc.getPropErr, tc.getPropResp),
				},
			}
			resp := &PoolQueryResp{}
			gotErr := resp.UpdateSelfHealPolicy(context.Background(),
				NewMockInvoker(log, mic))

			var expErr error
			if tc.expErr != "" {
				expErr = errors.New(tc.expErr)
			}
			test.CmpErr(t, expErr, gotErr)
			if expErr != nil {
				return
			}

			if resp.SelfHealPolicy != tc.expValue {
				t.Errorf("expected SelfHealPolicy %q, got %q", tc.expValue, resp.SelfHealPolicy)
			}
		})
	}
}

func TestControl_PoolQuery(t *testing.T) {
	poolUUID := test.MockPoolUUID()

	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *PoolQueryReq
		expResp *PoolQueryResp
		expErr  error
	}{
		"local failure": {
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"query succeeds": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:             poolUUID.String(),
						TotalTargets:     42,
						ActiveTargets:    16,
						DisabledTargets:  17,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						State:            mgmtpb.PoolServiceState_TargetsExcluded,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Objects: 1,
							Records: 2,
						},
						TierStats: []*mgmtpb.StorageUsageStats{
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeScm),
							},
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeNvme),
							},
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     42,
					ActiveTargets:    16,
					DisabledTargets:  17,
					PoolLayoutVer:    1,
					UpgradeLayoutVer: 2,
					State:            daos.PoolServiceStateTargetsExcluded,
					Rebuild: &daos.PoolRebuildStatus{
						State:   daos.PoolRebuildStateBusy,
						Objects: 1,
						Records: 2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
				},
			},
		},
		"query succeeds enabled ranks": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:             poolUUID.String(),
						TotalTargets:     42,
						ActiveTargets:    16,
						DisabledTargets:  17,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						State:            mgmtpb.PoolServiceState_TargetsExcluded,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Objects: 1,
							Records: 2,
						},
						TierStats: []*mgmtpb.StorageUsageStats{
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeScm),
							},
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeNvme),
							},
						},
						EnabledRanks: "[0,1,2,3,5]",
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     42,
					ActiveTargets:    16,
					DisabledTargets:  17,
					PoolLayoutVer:    1,
					UpgradeLayoutVer: 2,
					State:            daos.PoolServiceStateTargetsExcluded,
					Rebuild: &daos.PoolRebuildStatus{
						State:   daos.PoolRebuildStateBusy,
						Objects: 1,
						Records: 2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
					EnabledRanks: ranklist.MustCreateRankSet("[0-3,5]"),
				},
			},
		},
		"query succeeds disabled ranks": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:             poolUUID.String(),
						TotalTargets:     42,
						ActiveTargets:    16,
						DisabledTargets:  17,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						State:            mgmtpb.PoolServiceState_TargetsExcluded,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Objects: 1,
							Records: 2,
						},
						TierStats: []*mgmtpb.StorageUsageStats{
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeScm),
							},
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeNvme),
							},
						},
						DisabledRanks: "[]",
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     42,
					ActiveTargets:    16,
					DisabledTargets:  17,
					PoolLayoutVer:    1,
					UpgradeLayoutVer: 2,
					State:            daos.PoolServiceStateTargetsExcluded,
					Rebuild: &daos.PoolRebuildStatus{
						State:   daos.PoolRebuildStateBusy,
						Objects: 1,
						Records: 2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
					DisabledRanks: &ranklist.RankSet{},
				},
			},
		},
		"query succeeds dead ranks": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:             poolUUID.String(),
						TotalTargets:     42,
						ActiveTargets:    16,
						DisabledTargets:  17,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						State:            mgmtpb.PoolServiceState_TargetsExcluded,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Objects: 1,
							Records: 2,
						},
						TierStats: []*mgmtpb.StorageUsageStats{
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeScm),
							},
							{
								Total:     123456,
								Free:      0,
								Min:       1,
								Max:       2,
								Mean:      3,
								MediaType: mgmtpb.StorageMediaType(daos.StorageMediaTypeNvme),
							},
						},
						DeadRanks: "[1,2,3,7]",
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:             poolUUID,
					TotalTargets:     42,
					ActiveTargets:    16,
					DisabledTargets:  17,
					PoolLayoutVer:    1,
					UpgradeLayoutVer: 2,
					State:            daos.PoolServiceStateTargetsExcluded,
					Rebuild: &daos.PoolRebuildStatus{
						State:   daos.PoolRebuildStateBusy,
						Objects: 1,
						Records: 2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     123456,
							Free:      0,
							Min:       1,
							Max:       2,
							Mean:      3,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
					DeadRanks: ranklist.MustCreateRankSet("[1-3,7]"),
				},
			},
		},
		"query succeeds self_heal policies provided; missing pool self_heal property": {
			req: &PoolQueryReq{
				ID:        poolUUID.String(),
				QueryMask: daos.MustNewPoolQueryMask(daos.PoolQueryOptionSelfHealPolicy),
			},
			// With SelfHealPolicy option selected, pool query gRPC is followed by pool
			// get-prop self_heal which returns empty if no property has been set.
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{}),
				},
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          test.MockPoolUUID(1),
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateIdle,
						DerivedState: daos.PoolRebuildStateIdle,
						Objects:      1,
						Records:      2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1000,
							Max:       2000,
							Mean:      1500,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     1234567,
							Free:      600000,
							Min:       1000,
							Max:       2000,
							Mean:      15000,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
					// GetPropResp returned without any matching self_heal
					// property so default value applied.
					SelfHealPolicy: "exclude;rebuild",
				},
				SysSelfHealPolicy: "exclude;pool_exclude;pool_rebuild",
			},
		},
		"query succeeds self_heal policies provided; pool self_heal property fetched": {
			req: &PoolQueryReq{
				ID:        poolUUID.String(),
				QueryMask: daos.MustNewPoolQueryMask(daos.PoolQueryOptionSelfHealPolicy),
			},
			// With SelfHealPolicy option selected, pool query gRPC is followed by pool
			// get-prop self_heal which returns with delay_rebuild instead of rebuild
			// flag.
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
						Properties: []*mgmtpb.PoolProperty{
							{
								Number: propWithVal("self_heal", "").Number,
								Value: &mgmtpb.PoolProperty_Numval{
									daos.PoolSelfHealingAutoExclude |
										daos.PoolSelfHealingDelayRebuild,
								},
							},
						},
					}),
				},
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          test.MockPoolUUID(1),
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateIdle,
						DerivedState: daos.PoolRebuildStateIdle,
						Objects:      1,
						Records:      2,
					},
					TierStats: []*daos.StorageUsageStats{
						{
							Total:     123456,
							Free:      0,
							Min:       1000,
							Max:       2000,
							Mean:      1500,
							MediaType: daos.StorageMediaTypeScm,
						},
						{
							Total:     1234567,
							Free:      600000,
							Min:       1000,
							Max:       2000,
							Mean:      15000,
							MediaType: daos.StorageMediaTypeNvme,
						},
					},
					// GetPropResp returned without any matching self_heal
					// property so default value applied.
					SelfHealPolicy: "exclude;delay_rebuild",
				},
				SysSelfHealPolicy: "exclude;pool_exclude;pool_rebuild",
			},
		},
		"pool get-prop returns error": {
			req: &PoolQueryReq{
				ID:        poolUUID.String(),
				QueryMask: daos.MustNewPoolQueryMask(daos.PoolQueryOptionSelfHealPolicy),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", errors.New("get-prop failure"), nil),
				},
			},
			expErr: errors.New("pool get-prop self_heal failed"),
		},
		"pool get-prop returns multiple properties": {
			req: &PoolQueryReq{
				ID:        poolUUID.String(),
				QueryMask: daos.MustNewPoolQueryMask(daos.PoolQueryOptionSelfHealPolicy),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
						Properties: []*mgmtpb.PoolProperty{
							{
								Number: propWithVal("self_heal", "").Number,
								Value:  &mgmtpb.PoolProperty_Strval{Strval: "exclude"},
							},
							{
								Number: propWithVal("self_heal", "").Number,
								Value:  &mgmtpb.PoolProperty_Strval{Strval: "rebuild"},
							},
						},
					}),
				},
			},
			expErr: errors.New("> 1 occurrences of prop 4 in resp"),
		},
		"query with rebuild state busy with DER_OP_CANCELED (stopping)": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							Status:  int32(daos.OpCanceled),
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Objects: 100,
							Records: 500,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						Status:       int32(daos.OpCanceled),
						State:        daos.PoolRebuildStateBusy,
						DerivedState: daos.PoolRebuildStateStopping,
						Objects:      100,
						Records:      500,
					},
				},
			},
		},
		"query with rebuild state idle with DER_OP_CANCELED (stopped)": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							Status:  int32(daos.OpCanceled),
							State:   mgmtpb.PoolRebuildStatus_IDLE,
							Objects: 0,
							Records: 0,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						Status:       int32(daos.OpCanceled),
						State:        daos.PoolRebuildStateIdle,
						DerivedState: daos.PoolRebuildStateStopped,
						Objects:      0,
						Records:      0,
					},
				},
			},
		},
		"query with rebuild state busy with error (failing)": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_BUSY,
							Status:  -1,
							Objects: 75,
							Records: 300,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateBusy,
						DerivedState: daos.PoolRebuildStateFailing,
						Status:       -1,
						Objects:      75,
						Records:      300,
					},
				},
			},
		},
		"query with rebuild state idle with error (failed)": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:  mgmtpb.PoolRebuildStatus_IDLE,
							Status: -5,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateIdle,
						DerivedState: daos.PoolRebuildStateFailed,
						Status:       -5,
					},
				},
			},
		},
		"query with rebuild state done": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State:   mgmtpb.PoolRebuildStatus_DONE,
							Objects: 200,
							Records: 1000,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateDone,
						DerivedState: daos.PoolRebuildStateDone,
						Objects:      200,
						Records:      1000,
					},
				},
			},
		},
		"query with rebuild state idle": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.PoolQueryResp{
						Uuid:          poolUUID.String(),
						TotalTargets:  42,
						ActiveTargets: 42,
						State:         mgmtpb.PoolServiceState_Ready,
						Rebuild: &mgmtpb.PoolRebuildStatus{
							State: mgmtpb.PoolRebuildStatus_IDLE,
						},
					},
				),
			},
			expResp: &PoolQueryResp{
				PoolInfo: daos.PoolInfo{
					UUID:          poolUUID,
					TotalTargets:  42,
					ActiveTargets: 42,
					State:         daos.PoolServiceStateReady,
					Rebuild: &daos.PoolRebuildStatus{
						State:        daos.PoolRebuildStateIdle,
						DerivedState: daos.PoolRebuildStateIdle,
					},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := tc.req
			if req == nil {
				req = &PoolQueryReq{
					ID: test.MockUUID(),
				}
			}
			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := PoolQuery(ctx, mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, rankSetCmpOpt()...); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func propWithVal(key, val string) *daos.PoolProperty {
	hdlr := daos.PoolProperties()[key]
	prop := hdlr.GetProperty(key)
	if val != "" {
		if err := prop.SetValue(val); err != nil {
			panic(err)
		}
	}
	return prop
}

func TestControl_PoolSetProp(t *testing.T) {
	defaultReq := &PoolSetPropReq{
		ID:         test.MockUUID(),
		Properties: []*daos.PoolProperty{propWithVal("label", "foo")},
	}

	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolSetPropReq
		expErr error
	}{
		"local failure": {
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"empty request properties": {
			req: &PoolSetPropReq{
				ID: test.MockUUID(),
			},
			expErr: errors.New("empty properties list"),
		},
		"unknown property": {
			req: &PoolSetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					{
						Name: "fido",
					},
				},
			},
			expErr: errors.New("unknown property"),
		},
		"bad property": {
			req: &PoolSetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					{
						Name: "label",
					},
				},
			},
			expErr: errors.New("invalid label"),
		},
		"success": {
			req: &PoolSetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					propWithVal("label", "ok"),
					propWithVal("space_rb", "5"),
				},
			},
		},
		"success with byte value": {
			req: &PoolSetPropReq{
				ID: test.MockUUID(),
				Properties: func() []*daos.PoolProperty {
					p := propWithVal("label", "ok")
					p.Value.SetBytes([]byte("test-byte-data"))
					return []*daos.PoolProperty{p}
				}(),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := tc.req
			if req == nil {
				req = defaultReq
			}
			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolSetProp(ctx, mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func propWithNoVal(s string) *daos.PoolProperty {
	p := propWithVal(s, "")
	p.Value = daos.PoolPropertyValue{}
	return p
}

func TestControl_PoolGetProp(t *testing.T) {
	defaultReq := &PoolGetPropReq{
		ID: test.MockUUID(),
		Properties: []*daos.PoolProperty{propWithVal("label", ""),
			propWithVal("data_thresh", "")},
	}
	props2_2 := []*mgmtpb.PoolProperty{
		{
			Number: propWithVal("label", "").Number,
			Value:  &mgmtpb.PoolProperty_Strval{"foo"},
		},
		{
			Number: propWithVal("space_rb", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{42},
		},
		{
			Number: propWithVal("upgrade_status", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{1},
		},
		{
			Number: propWithVal("reclaim", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{daos.PoolSpaceReclaimDisabled},
		},
		{
			Number: propWithVal("self_heal", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{daos.PoolSelfHealingAutoExclude},
		},
		{
			Number: propWithVal("ec_cell_sz", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{4096},
		},
		{
			Number: propWithVal("rd_fac", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{1},
		},
		{
			Number: propWithVal("ec_pda", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{1},
		},
		{
			Number: propWithVal("global_version", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{1},
		},
		{
			Number: propWithVal("rp_pda", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{2},
		},
		{
			Number: propWithVal("data_thresh", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{4096},
		},
		{
			Number: propWithVal("perf_domain", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{255},
		},
		{
			Number: propWithVal("svc_list", "").Number,
			Value:  &mgmtpb.PoolProperty_Strval{"[0-3]"},
		},
	}
	props2_4 := append(props2_2, []*mgmtpb.PoolProperty{
		{
			Number: propWithVal("scrub", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{daos.PoolScrubModeTimed},
		},
		{
			Number: propWithVal("scrub_freq", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{1024},
		},
		{
			Number: propWithVal("scrub_thresh", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{0},
		},
		{
			Number: propWithVal("svc_rf", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{3},
		},
		{
			Number: propWithVal("checkpoint", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{daos.PoolCheckpointTimed},
		},
		{
			Number: propWithVal("checkpoint_freq", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{10000},
		},
		{
			Number: propWithVal("checkpoint_thresh", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{20},
		},
		{
			Number: propWithVal("reintegration", "").Number,
			Value:  &mgmtpb.PoolProperty_Numval{daos.PoolReintModeNoDataSync},
		},
	}...)

	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *PoolGetPropReq
		expResp []*daos.PoolProperty
		expErr  error
	}{
		"local failure": {
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"nil prop in request": {
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					propWithVal("label", ""),
					nil,
					propWithVal("space_rb", ""),
				},
			},
			expErr: errors.New("nil prop"),
		},
		"duplicate props in response": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: []*mgmtpb.PoolProperty{
						{
							Number: propWithVal("label", "").Number,
							Value:  &mgmtpb.PoolProperty_Strval{"foo"},
						},
						{
							Number: propWithVal("label", "").Number,
							Value:  &mgmtpb.PoolProperty_Strval{"foo"},
						},
					},
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
			},
			expErr: errors.New("got > 1"),
		},
		"nil prop value in response": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: []*mgmtpb.PoolProperty{
						{
							Number: propWithVal("label", "").Number,
							Value:  nil,
						},
					},
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					propWithVal("label", ""),
				},
			},
			expErr: errors.New("unable to represent"),
		},
		"all props requested": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: props2_4,
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
			},
			expResp: []*daos.PoolProperty{
				propWithVal("checkpoint", "timed"),
				propWithVal("checkpoint_freq", "10000"),
				propWithVal("checkpoint_thresh", "20"),
				propWithVal("data_thresh", "4096"),
				propWithVal("ec_cell_sz", "4096"),
				propWithVal("ec_pda", "1"),
				propWithVal("global_version", "1"),
				propWithVal("label", "foo"),
				propWithVal("perf_domain", "root"),
				propWithVal("rd_fac", "1"),
				propWithVal("reclaim", "disabled"),
				propWithVal("reintegration", "no_data_sync"),
				propWithVal("rp_pda", "2"),
				propWithVal("scrub", "timed"),
				propWithVal("scrub_freq", "1024"),
				propWithVal("scrub_thresh", "0"),
				propWithVal("self_heal", "exclude"),
				propWithVal("space_rb", "42"),
				func() *daos.PoolProperty {
					p := propWithVal("svc_list", "")
					p.Value.SetString("[0-3]")
					return p
				}(),
				propWithVal("svc_rf", "3"),
				propWithVal("upgrade_status", "in progress"),
			},
		},
		"specific props requested": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: []*mgmtpb.PoolProperty{
						{
							Number: propWithVal("label", "").Number,
							Value:  &mgmtpb.PoolProperty_Strval{"foo"},
						},
						{
							Number: propWithVal("space_rb", "").Number,
							Value:  &mgmtpb.PoolProperty_Numval{42},
						},
					},
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					propWithVal("label", ""),
					propWithVal("space_rb", ""),
				},
			},
			expResp: []*daos.PoolProperty{
				propWithVal("label", "foo"),
				propWithVal("space_rb", "42"),
			},
		},
		"byte value in response": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: []*mgmtpb.PoolProperty{
						{
							Number: propWithVal("label", "").Number,
							Value:  &mgmtpb.PoolProperty_Byteval{Byteval: []byte("test-cert-data")},
						},
					},
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
				Properties: []*daos.PoolProperty{
					propWithVal("label", ""),
				},
			},
			expResp: []*daos.PoolProperty{
				func() *daos.PoolProperty {
					p := propWithVal("label", "")
					p.Value.SetBytes([]byte("test-cert-data"))
					return p
				}(),
			},
		},
		"missing props in response; compatibility with old pool": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil, &mgmtpb.PoolGetPropResp{
					Properties: props2_2,
				}),
			},
			req: &PoolGetPropReq{
				ID: test.MockUUID(),
			},
			expResp: []*daos.PoolProperty{
				propWithVal("data_thresh", "4096"),
				propWithVal("ec_cell_sz", "4096"),
				propWithVal("ec_pda", "1"),
				propWithVal("global_version", "1"),
				propWithVal("label", "foo"),
				propWithVal("perf_domain", "root"),
				propWithVal("rd_fac", "1"),
				propWithVal("reclaim", "disabled"),
				propWithVal("rp_pda", "2"),
				propWithVal("self_heal", "exclude"),
				propWithVal("space_rb", "42"),
				func() *daos.PoolProperty {
					p := propWithVal("svc_list", "")
					p.Value.SetString("[0-3]")
					return p
				}(),
				propWithVal("upgrade_status", "in progress"),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := tc.req
			if req == nil {
				req = defaultReq
			}
			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := PoolGetProp(ctx, mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmpopts.IgnoreUnexported(daos.PoolProperty{}),
				cmp.Comparer(func(a, b daos.PoolPropertyValue) bool {
					return a.String() == b.String()
				}),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			// Verify response can be marshalled without error.
			_, err := json.Marshal(gotResp)
			if err != nil {
				t.Fatalf("Unexpected error: %s\n", err.Error())
			}
		})
	}
}

func TestControl_PoolGetPropResp_MarshalJSON(t *testing.T) {
	for name, tc := range map[string]struct {
		resp    []*daos.PoolProperty
		expData string
		expErr  error
	}{
		"nil": {
			expData: "null",
		},
		"all props": {
			resp: []*daos.PoolProperty{
				propWithVal("checkpoint", "timed"),
				propWithVal("checkpoint_freq", "10000"),
				propWithVal("checkpoint_thresh", "20"),
				propWithVal("ec_cell_sz", "4096"),
				propWithVal("ec_pda", "1"),
				propWithVal("global_version", "1"),
				propWithVal("label", "foo"),
				propWithVal("perf_domain", "root"),
				propWithVal("data_thresh", "4096"),
				propWithVal("rd_fac", "1"),
				propWithVal("reclaim", "disabled"),
				propWithVal("rp_pda", "2"),
				propWithVal("scrub", "timed"),
				propWithVal("scrub_freq", "1024"),
				propWithVal("scrub_thresh", "0"),
				propWithVal("self_heal", "exclude"),
				propWithVal("space_rb", "42"),
				func() *daos.PoolProperty {
					p := propWithVal("svc_list", "")
					p.Value.SetString("[0-3]")
					return p
				}(),
				propWithVal("svc_rf", "3"),
				propWithVal("upgrade_status", "in progress"),
			},
			expData: `[{"name":"checkpoint","description":"WAL checkpointing behavior","value":"timed"},{"name":"checkpoint_freq","description":"WAL checkpointing frequency, in seconds","value":10000},{"name":"checkpoint_thresh","description":"WAL checkpoint threshold, in percentage","value":20},{"name":"ec_cell_sz","description":"EC cell size","value":4096},{"name":"ec_pda","description":"Performance domain affinity level of EC","value":1},{"name":"global_version","description":"Global Version","value":1},{"name":"label","description":"Pool label","value":"foo"},{"name":"perf_domain","description":"Pool performance domain","value":"root"},{"name":"data_thresh","description":"Data bdev threshold size","value":4096},{"name":"rd_fac","description":"Pool redundancy factor","value":1},{"name":"reclaim","description":"Reclaim strategy","value":"disabled"},{"name":"rp_pda","description":"Performance domain affinity level of RP","value":2},{"name":"scrub","description":"Checksum scrubbing mode","value":"timed"},{"name":"scrub_freq","description":"Checksum scrubbing frequency","value":1024},{"name":"scrub_thresh","description":"Checksum scrubbing threshold","value":0},{"name":"self_heal","description":"Self-healing policy","value":"exclude"},{"name":"space_rb","description":"Rebuild space ratio","value":42},{"name":"svc_list","description":"Pool service replica list","value":[0,1,2,3]},{"name":"svc_rf","description":"Pool service redundancy factor","value":3},{"name":"upgrade_status","description":"Upgrade Status","value":"in progress"}]`,
		},
		"missing props; v2_2 pool": {
			resp: []*daos.PoolProperty{
				propWithNoVal("checkpoint"),
				propWithNoVal("checkpoint_freq"),
				propWithNoVal("checkpoint_thresh"),
				propWithVal("data_thresh", "4096"),
				propWithVal("ec_cell_sz", "4096"),
				propWithVal("ec_pda", "1"),
				propWithVal("global_version", "1"),
				propWithVal("label", "foo"),
				propWithVal("perf_domain", "root"),
				propWithVal("rd_fac", "1"),
				propWithVal("reclaim", "disabled"),
				propWithVal("rp_pda", "2"),
				propWithNoVal("scrub"),
				propWithNoVal("scrub_freq"),
				propWithNoVal("scrub_thresh"),
				propWithVal("self_heal", "exclude"),
				propWithVal("space_rb", "42"),
				func() *daos.PoolProperty {
					p := propWithVal("svc_list", "")
					p.Value.SetString("[0-3]")
					return p
				}(),
				propWithNoVal("svc_rf"),
				propWithVal("upgrade_status", "in progress"),
			},
			expErr: errors.New("value not set"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			gotData, gotErr := json.Marshal(tc.resp)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expData, string(gotData)); diff != "" {
				t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func queryResp(i int32) *mgmtpb.PoolQueryResp {
	total := uint32(42)
	disabled := uint32(0)
	rebuildState := mgmtpb.PoolRebuildStatus_IDLE
	if i%2 == 0 {
		disabled = total - 16
		rebuildState = mgmtpb.PoolRebuildStatus_BUSY
	}
	active := uint32(total - disabled)

	return &mgmtpb.PoolQueryResp{
		Uuid:            test.MockUUID(i),
		TotalTargets:    total,
		ActiveTargets:   active,
		DisabledTargets: disabled,
		Rebuild: &mgmtpb.PoolRebuildStatus{
			State:   rebuildState,
			Objects: 1,
			Records: 2,
		},
		TierStats: []*mgmtpb.StorageUsageStats{
			{
				Total:     123456,
				Free:      0,
				Min:       1000,
				Max:       2000,
				Mean:      1500,
				MediaType: mgmtpb.StorageMediaType_SCM,
			},
			{
				Total:     1234567,
				Free:      600000,
				Min:       1000,
				Max:       2000,
				Mean:      15000,
				MediaType: mgmtpb.StorageMediaType_NVME,
			},
		},
		SysSelfHealPolicy: "exclude;pool_exclude;pool_rebuild",
	}
}

func TestControl_ListPools(t *testing.T) {
	expRebuildStatus := func(i uint32) *daos.PoolRebuildStatus {
		rebuildState := daos.PoolRebuildStateIdle
		if i%2 == 0 {
			rebuildState = daos.PoolRebuildStateBusy
		}
		return &daos.PoolRebuildStatus{
			State:        rebuildState,
			DerivedState: rebuildState,
			Objects:      1,
			Records:      2,
		}
	}
	expTierStats := []*daos.StorageUsageStats{
		{
			Total:     123456,
			Free:      0,
			Min:       1000,
			Max:       2000,
			Mean:      1500,
			MediaType: daos.StorageMediaTypeScm,
		},
		{
			Total:     1234567,
			Free:      600000,
			Min:       1000,
			Max:       2000,
			Mean:      15000,
			MediaType: daos.StorageMediaTypeNvme,
		},
	}

	for name, tc := range map[string]struct {
		mic     *MockInvokerConfig
		req     *ListPoolsReq
		expResp *ListPoolsResp
		expErr  error
	}{
		"local failure": {
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"no pools": {
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{},
					},
				),
			},
			expResp: &ListPoolsResp{
				QueryErrors: make(map[uuid.UUID]*PoolQueryErr),
			},
		},
		"one pool": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:    test.MockUUID(1),
								SvcReps: []uint32{1, 3, 5, 8},
								State:   daos.PoolServiceStateReady.String(),
							},
						},
					}),
					MockMSResponse("host1", nil, queryResp(1)),
				},
			},
			expResp: &ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						State:           daos.PoolServiceStateReady,
						UUID:            test.MockPoolUUID(1),
						TotalTargets:    42,
						ActiveTargets:   42,
						ServiceReplicas: []ranklist.Rank{1, 3, 5, 8},
						Rebuild:         expRebuildStatus(1),
						TierStats:       expTierStats,
					},
				},
				QueryErrors: make(map[uuid.UUID]*PoolQueryErr),
			},
		},
		"one pool; uuid mismatch in query response": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:    test.MockUUID(1),
								SvcReps: []uint32{1, 3, 5, 8},
								State:   daos.PoolServiceStateReady.String(),
							},
						},
					}),
					MockMSResponse("host1", nil, queryResp(2)),
				},
			},
			expErr: errors.New("uuid does not match"),
		},
		"two pools": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:    test.MockUUID(1),
								SvcReps: []uint32{1, 3, 5, 8},
								State:   daos.PoolServiceStateReady.String(),
							},
							{
								Uuid:    test.MockUUID(2),
								SvcReps: []uint32{1, 2, 3},
								State:   daos.PoolServiceStateReady.String(),
							},
						},
					}),
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", nil, queryResp(2)),
				},
			},
			expResp: &ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						State:           daos.PoolServiceStateReady,
						UUID:            test.MockPoolUUID(1),
						TotalTargets:    42,
						ActiveTargets:   42,
						ServiceReplicas: []ranklist.Rank{1, 3, 5, 8},
						Rebuild:         expRebuildStatus(1),
						TierStats:       expTierStats,
					},
					{
						State:           daos.PoolServiceStateTargetsExcluded,
						UUID:            test.MockPoolUUID(2),
						TotalTargets:    42,
						ActiveTargets:   16,
						DisabledTargets: 26,
						ServiceReplicas: []ranklist.Rank{1, 2, 3},
						Rebuild:         expRebuildStatus(2),
						TierStats:       expTierStats,
					},
				},
				QueryErrors: make(map[uuid.UUID]*PoolQueryErr),
			},
		},
		"two pools; one query has error": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:         test.MockUUID(1),
								SvcReps:      []uint32{1, 3, 5, 8},
								State:        daos.PoolServiceStateReady.String(),
								RebuildState: "busy",
							},
							{
								Uuid:         test.MockUUID(2),
								SvcReps:      []uint32{1, 2, 3},
								State:        daos.PoolServiceStateReady.String(),
								RebuildState: "busy",
							},
						},
					}),
					MockMSResponse("host1", errors.New("remote failed"), nil),
					MockMSResponse("host1", nil, queryResp(2)),
				},
			},
			expResp: &ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						State:           daos.PoolServiceStateReady,
						UUID:            test.MockPoolUUID(1),
						ServiceReplicas: []ranklist.Rank{1, 3, 5, 8},
					},
					{
						State:           daos.PoolServiceStateTargetsExcluded,
						UUID:            test.MockPoolUUID(2),
						TotalTargets:    42,
						ActiveTargets:   16,
						DisabledTargets: 26,
						ServiceReplicas: []ranklist.Rank{1, 2, 3},
						Rebuild:         expRebuildStatus(2),
						TierStats:       expTierStats,
					},
				},
				QueryErrors: map[uuid.UUID]*PoolQueryErr{
					test.MockPoolUUID(1): {
						Error: errors.New("remote failed"),
					},
				},
			},
		},
		"two pools; one query has bad status": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:         test.MockUUID(1),
								SvcReps:      []uint32{1, 3, 5, 8},
								State:        daos.PoolServiceStateReady.String(),
								RebuildState: "busy",
							},
							{
								Uuid:         test.MockUUID(2),
								SvcReps:      []uint32{1, 2, 3},
								State:        daos.PoolServiceStateReady.String(),
								RebuildState: "busy",
							},
						},
					}),
					MockMSResponse("host1", nil, &mgmtpb.PoolQueryResp{
						Status: int32(daos.NotInit),
					}),
					MockMSResponse("host1", nil, queryResp(2)),
				},
			},
			expResp: &ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						State:           daos.PoolServiceStateReady,
						UUID:            test.MockPoolUUID(1),
						ServiceReplicas: []ranklist.Rank{1, 3, 5, 8},
					},
					{
						State:           daos.PoolServiceStateTargetsExcluded,
						UUID:            test.MockPoolUUID(2),
						TotalTargets:    42,
						ActiveTargets:   16,
						DisabledTargets: 26,
						ServiceReplicas: []ranklist.Rank{1, 2, 3},
						Rebuild:         expRebuildStatus(2),
						TierStats:       expTierStats,
					},
				},
				QueryErrors: map[uuid.UUID]*PoolQueryErr{
					test.MockPoolUUID(1): {
						Status: daos.NotInit,
					},
				},
			},
		},
		"two pools; one in destroying state": {
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", nil, &mgmtpb.ListPoolsResp{
						Pools: []*mgmtpb.ListPoolsResp_Pool{
							{
								Uuid:    test.MockUUID(1),
								SvcReps: []uint32{1, 3, 5, 8},
								State:   daos.PoolServiceStateReady.String(),
							},
							{
								Uuid:         test.MockUUID(2),
								SvcReps:      []uint32{1, 2, 3},
								State:        daos.PoolServiceStateDestroying.String(),
								RebuildState: "busy",
							},
						},
					}),
					MockMSResponse("host1", nil, queryResp(1)),
					MockMSResponse("host1", nil, queryResp(2)),
				},
			},
			expResp: &ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						State:           daos.PoolServiceStateReady,
						UUID:            test.MockPoolUUID(1),
						TotalTargets:    42,
						ActiveTargets:   42,
						ServiceReplicas: []ranklist.Rank{1, 3, 5, 8},
						Rebuild:         expRebuildStatus(1),
						TierStats:       expTierStats,
					},
					{
						State:           daos.PoolServiceStateDestroying,
						UUID:            test.MockPoolUUID(2),
						ServiceReplicas: []ranklist.Rank{1, 2, 3},
					},
				},
				QueryErrors: make(map[uuid.UUID]*PoolQueryErr),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := tc.req
			if req == nil {
				req = &ListPoolsReq{}
			}
			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotResp, gotErr := ListPools(ctx, mi, req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			cmpOpts := []cmp.Option{
				cmp.Comparer(test.CmpErrBool),
			}
			if diff := cmp.Diff(tc.expResp, gotResp, cmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

// Helper to generate typical SCM configs with rank and optional size params.
func newScmCfg(rank int, size ...uint64) MockScmConfig {
	sz := uint64(100) * humanize.GByte
	if len(size) > 0 {
		sz = size[0]
	}
	return MockScmConfig{
		MockStorageConfig: MockStorageConfig{
			TotalBytes:  sz,
			AvailBytes:  sz,
			UsableBytes: sz,
		},
		Rank: ranklist.Rank(rank),
	}
}

// Helper to generate typical NVMe configs with rank, roles and optional size params.
func newNvmeCfg(rank int, roles storage.OptionBits, size ...uint64) MockNvmeConfig {
	sz := uint64(humanize.TByte)
	if len(size) > 0 {
		sz = size[0]
	}
	return MockNvmeConfig{
		MockStorageConfig: MockStorageConfig{
			TotalBytes:  sz,
			AvailBytes:  sz,
			UsableBytes: sz,
			NvmeRole:    &storage.BdevRoles{OptionBits: roles},
		},
		Rank: ranklist.Rank(rank),
	}
}

// Helper to add joined members in SystemQueryResp for all ranks in hostsConfigArray.
func getSysQueryRespMembers(cfg []MockHostStorageConfig, resp *mgmtpb.SystemQueryResp) {
	rankSet := make(map[ranklist.Rank]bool)
	for _, hostCfg := range cfg {
		for _, scmCfg := range hostCfg.ScmConfig {
			rankSet[scmCfg.Rank] = true
		}
	}
	for rank := range rankSet {
		resp.Members = append(resp.Members, &mgmtpb.SystemMember{
			Rank:  uint32(rank),
			Uuid:  test.MockUUID(int32(rank)),
			State: system.MemberStateJoined.String(),
			Addr:  fmt.Sprintf("10.0.0.%d:10001", rank),
		})
	}
}

func TestControl_getMaxPoolSize(t *testing.T) {
	devStateFaulty := storage.NvmeStateFaulty
	devStateNew := storage.NvmeStateNew

	for name, tc := range map[string]struct {
		hostsConfigArray    []MockHostStorageConfig
		tgtRanks            []ranklist.Rank
		memberStates        map[ranklist.Rank]system.MemberState
		memRatio            float32
		queryError          error
		expCreateReqRanks   []ranklist.Rank
		expUnavailableRanks []ranklist.Rank
		expScmBytes         uint64
		expNvmeBytes        uint64
		expError            error
		expDebug            string
	}{
		"single server": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"single MD-on-SSD server; no mem-ratio specified; defaults to 1.0": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, storage.BdevRoleData),
						newNvmeCfg(0,
							storage.BdevRoleWAL|storage.BdevRoleMeta,
							2*humanize.TByte),
					},
				},
			},
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"single MD-on-SSD server; invalid mem-ratio; high": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, storage.BdevRoleData),
						newNvmeCfg(0,
							storage.BdevRoleWAL|storage.BdevRoleMeta,
							2*humanize.TByte),
					},
				},
			},
			memRatio: 1.1,
			expError: errors.New("invalid mem-ratio"),
		},
		"single MD-on-SSD server; invalid mem-ratio; low": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, storage.BdevRoleData),
						newNvmeCfg(0,
							storage.BdevRoleWAL|storage.BdevRoleMeta,
							2*humanize.TByte),
					},
				},
			},
			memRatio: -1.1,
			expError: errors.New("invalid mem-ratio"),
		},
		"single MD-on-SSD server; phase-1 mode (mem-file-sz == meta-blob-sz)": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, storage.BdevRoleData),
						newNvmeCfg(0,
							storage.BdevRoleWAL|storage.BdevRoleMeta,
							2*humanize.TByte),
					},
				},
			},
			memRatio:          1,
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"single MD-on-SSD server; phase-2 mode (mem-file-sz < meta-blob-sz)": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, storage.BdevRoleData),
						newNvmeCfg(0,
							storage.BdevRoleWAL|storage.BdevRoleMeta,
							2*humanize.TByte),
					},
				},
			},
			memRatio:          0.5,
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       200 * humanize.GByte, // Double meta-blob-sz due to mem-ratio.
			expNvmeBytes:      humanize.TByte,
		},
		"single ephemeral server": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"double server": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar[1,3]",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 3,
						},
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 3,
						},
					},
				},
			},
			expCreateReqRanks: ranklist.RankList{0, 1, 2, 3},
			expScmBytes:       50 * humanize.GByte,
			expNvmeBytes:      700 * humanize.GByte,
		},
		"double server; rank filter": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar[1,3]",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2, humanize.TByte),
						newScmCfg(3, humanize.GByte),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 4,
						},
						newScmCfg(5, humanize.GByte),
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						newNvmeCfg(3, 0, humanize.GByte),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 4,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 5,
						},
					},
				},
			},
			tgtRanks:     []ranklist.Rank{0, 1, 2, 4},
			expScmBytes:  50 * humanize.GByte,
			expNvmeBytes: 700 * humanize.GByte,
		},
		"No NVMe; single server": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{},
				},
			},
			expCreateReqRanks: []ranklist.Rank{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      uint64(0),
		},
		"No NVMe; double server": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2, humanize.TByte),
						newScmCfg(3, humanize.GByte),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 4,
						},
						newScmCfg(5, humanize.GByte),
					},
					NvmeConfig: []MockNvmeConfig{
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						newNvmeCfg(3, 0, humanize.GByte),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 4,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 5,
						},
					},
				},
			},
			tgtRanks:     []ranklist.Rank{0, 1, 2, 4},
			expScmBytes:  50 * humanize.GByte,
			expNvmeBytes: uint64(0),
		},
		"SCM:NVMe ratio": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, 0, 100*humanize.TByte),
					},
				},
			},
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      100 * humanize.TByte,
		},
		"invalid response message": {
			hostsConfigArray: []MockHostStorageConfig{{}},
			expError:         errors.New("unable to unpack message"),
		},
		"empty response": {
			hostsConfigArray: []MockHostStorageConfig{},
			expError:         errors.New("host storage response"),
		},
		"query fails": {
			hostsConfigArray: []MockHostStorageConfig{},
			queryError:       errors.New("query whoops"),
			expError:         errors.New("query whoops"),
		},
		"no SCM storage": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{},
					NvmeConfig: []MockNvmeConfig{},
				},
			},
			expError: errors.New("Host without SCM storage"),
		},
		"engine with two SCM storage": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName: "foo",
					ScmConfig: []MockScmConfig{
						newScmCfg(0, humanize.TByte),
						newScmCfg(0, humanize.TByte),
					},
					NvmeConfig: []MockNvmeConfig{},
				},
			},
			expError: errors.New("Multiple SCM devices found for rank"),
		},
		"unusable NVMe device": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  humanize.TByte,
								UsableBytes: humanize.TByte,
								NvmeState:   &devStateFaulty,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 0,
						},
					},
				},
			},
			expError: errors.New("not usable"),
		},
		"new NVMe device": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  humanize.TByte,
								UsableBytes: humanize.TByte,
								NvmeState:   &devStateNew,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 0,
						},
					},
				},
			},
			expCreateReqRanks: ranklist.RankList{0},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      uint64(0),
		},
		"unmounted SCM device": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar[1,3]",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  uint64(0),
								AvailBytes:  uint64(0),
								UsableBytes: uint64(0),
								NvmeRole:    &storage.BdevRoles{},
							},
						},
						newScmCfg(2),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
							},
							Rank: 3,
						},
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
							},
							Rank: 3,
						},
					},
				},
			},
			expError: errors.New("is not mounted"),
		},
		"SMD without SCM": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(1, 0)},
				},
			},
			tgtRanks: []ranklist.Rank{0, 1},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateJoined,
				1: system.MemberStateJoined,
			},
			expError: errors.New("without SCM device and at least one SMD device"),
		},
		"no SCM": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			tgtRanks: []ranklist.Rank{1},
			memberStates: map[ranklist.Rank]system.MemberState{
				1: system.MemberStateJoined,
			},
			expError: errors.New("No SCM storage space available"),
		},
		"all requested ranks non-joined": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			tgtRanks: []ranklist.Rank{0},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateStopped,
			},
			expError: errors.New("none of the requested ranks"),
		},
		"multiple requested ranks with downout retained but not scanned": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName:   "bar",
					ScmConfig:  []MockScmConfig{newScmCfg(1), newScmCfg(2)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(1, 0), newNvmeCfg(2, 0)},
				},
			},
			tgtRanks: []ranklist.Rank{0, 1, 2},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateJoined,
				1: system.MemberStateStopped,
				2: system.MemberStateExcluded,
			},
			expCreateReqRanks: ranklist.RankList{0, 1, 2},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"requested excluded rank retained but not scanned": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName:   "bar",
					ScmConfig:  []MockScmConfig{newScmCfg(1, 50*humanize.GByte)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(1, 0, 500*humanize.GByte)},
				},
			},
			tgtRanks: []ranklist.Rank{0, 1},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateJoined,
				1: system.MemberStateExcluded,
			},
			expCreateReqRanks: ranklist.RankList{0, 1},
			expScmBytes:       100 * humanize.GByte,
			expNvmeBytes:      humanize.TByte,
		},
		"all requested ranks joined": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName:   "bar",
					ScmConfig:  []MockScmConfig{newScmCfg(1), newScmCfg(2)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(1, 0), newNvmeCfg(2, 0)},
				},
			},
			tgtRanks: []ranklist.Rank{0, 1},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateJoined,
				1: system.MemberStateJoined,
				2: system.MemberStateStopped,
			},
			expScmBytes:  100 * humanize.GByte,
			expNvmeBytes: humanize.TByte,
		},
		"no requested ranks; records joined ranks and all non-joined as downout": {
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2),
						newScmCfg(3, 50*humanize.GByte),
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						newNvmeCfg(2, 0),
						newNvmeCfg(3, 0, 500*humanize.GByte),
					},
				},
			},
			memberStates: map[ranklist.Rank]system.MemberState{
				0: system.MemberStateJoined,
				1: system.MemberStateJoined,
				2: system.MemberStateStopped,
				3: system.MemberStateExcluded,
				4: system.MemberStateReady,
			},
			expCreateReqRanks:   ranklist.RankList{0, 1},
			expUnavailableRanks: ranklist.RankList{2, 3, 4},
			expScmBytes:         100 * humanize.GByte,
			expNvmeBytes:        humanize.TByte,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			// Build SystemQueryResp with members based on memberStates
			systemQueryResp := &mgmtpb.SystemQueryResp{}
			if tc.memberStates != nil {
				for rank, state := range tc.memberStates {
					systemQueryResp.Members = append(systemQueryResp.Members, &mgmtpb.SystemMember{
						Rank:  uint32(rank),
						Uuid:  test.MockUUID(int32(rank)),
						State: state.String(),
						Addr:  fmt.Sprintf("10.0.0.%d:10001", rank),
					})
				}
			} else {
				// If memberStates not specified, create joined members for all ranks in hostsConfigArray
				getSysQueryRespMembers(tc.hostsConfigArray, systemQueryResp)
			}

			mockInvokerConfig := &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					{
						Responses: []*HostResponse{
							{
								Addr:    "foo",
								Message: systemQueryResp,
								Error:   tc.queryError,
							},
						},
					},
					{
						Responses: []*HostResponse{},
					},
				},
			}

			for _, hostStorageConfig := range tc.hostsConfigArray {
				var hostResponse *HostResponse
				if hostStorageConfig.HostName == "" {
					hostResponse = new(HostResponse)
				} else {
					storageScanResp := MockStorageScanResp(t,
						hostStorageConfig.ScmConfig,
						hostStorageConfig.NvmeConfig)
					hostResponse = &HostResponse{
						Addr:    hostStorageConfig.HostName,
						Message: storageScanResp,
					}
				}
				scanResp := mockInvokerConfig.UnaryResponseSet[1]
				scanResp.Responses = append(scanResp.Responses, hostResponse)
			}
			mockInvoker := NewMockInvoker(log, mockInvokerConfig)

			createReq := &PoolCreateReq{Ranks: tc.tgtRanks, MemRatio: tc.memRatio}
			scmBytes, nvmeBytes, gotErr := getMaxPoolSize(test.Context(t), mockInvoker,
				createReq)

			test.CmpErr(t, tc.expError, gotErr)
			if gotErr != nil {
				return
			}

			if tc.expCreateReqRanks == nil {
				tc.expCreateReqRanks = tc.tgtRanks
			}
			if diff := cmp.Diff(tc.expCreateReqRanks, createReq.Ranks); diff != "" {
				t.Fatalf("Unexpected ranks in create request (-want, +got):\n%s\n", diff)
			}
			if tc.expUnavailableRanks != nil {
				if diff := cmp.Diff(tc.expUnavailableRanks, createReq.UnavailableRanks); diff != "" {
					t.Fatalf("Unexpected unavailable ranks in create request (-want, +got):\n%s\n", diff)
				}
			}

			test.AssertEqual(t, tc.expScmBytes, scmBytes,
				fmt.Sprintf("Invalid SCM pool size, want %s got %s",
					humanize.Bytes(tc.expScmBytes), humanize.Bytes(scmBytes)))

			test.AssertEqual(t, tc.expNvmeBytes, nvmeBytes,
				fmt.Sprintf("Invalid NVMe pool size, want %s got %s",
					humanize.Bytes(tc.expNvmeBytes), humanize.Bytes(nvmeBytes)))

			if tc.expDebug != "" {
				test.AssertTrue(t, strings.Contains(buf.String(), tc.expDebug),
					"Missing log message: "+tc.expDebug)
			}
		})
	}
}

type MockRequestsRecorderInvoker struct {
	MockInvoker
	Requests []UnaryRequest
}

func (invoker *MockRequestsRecorderInvoker) InvokeUnaryRPC(context context.Context, request UnaryRequest) (*UnaryResponse, error) {
	invoker.Requests = append(invoker.Requests, request)
	return invoker.MockInvoker.InvokeUnaryRPC(context, request)
}

func TestControl_PoolCreateAllCmd(t *testing.T) {
	for name, tc := range map[string]struct {
		hostsConfigArray  []MockHostStorageConfig
		storageRatio      float64
		tgtRanks          string
		expPoolConfig     MockPoolRespConfig
		expCreateReqRanks []ranklist.Rank
		expError          error
		expWarning        string
	}{
		"single server": {
			storageRatio: 1,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0",
				ScmBytes:  100 * humanize.GByte,
				NvmeBytes: 1 * humanize.TByte,
			},
		},
		"single server 30%": {
			storageRatio: 0.3,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0",
				ScmBytes:  30 * humanize.GByte,
				NvmeBytes: 300 * humanize.GByte,
			},
		},
		"double server": {
			storageRatio: 1,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
							},
							Rank: 3,
						},
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 3,
						},
					},
				},
			},
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0,1,2,3",
				ScmBytes:  50 * humanize.GByte,
				NvmeBytes: 700 * humanize.GByte,
			},
		},
		"double server; rank filter": {
			storageRatio: 1,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
				{
					HostName: "bar",
					ScmConfig: []MockScmConfig{
						newScmCfg(1, humanize.TByte),
						newScmCfg(2),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  50 * humanize.GByte,
								UsableBytes: 50 * humanize.GByte,
							},
							Rank: 3,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  1 * humanize.GByte,
								UsableBytes: 1 * humanize.GByte,
							},
							Rank: 4,
						},
					},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(1, 0),
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  400 * humanize.GByte,
								UsableBytes: 400 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  1 * humanize.TByte,
								AvailBytes:  300 * humanize.GByte,
								UsableBytes: 300 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 2,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  2 * humanize.TByte,
								UsableBytes: 2 * humanize.TByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 3,
						},
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  3 * humanize.TByte,
								AvailBytes:  1 * humanize.GByte,
								UsableBytes: 1 * humanize.GByte,
								NvmeRole:    &storage.BdevRoles{},
							},
							Rank: 4,
						},
					},
				},
			},
			tgtRanks: "0,1,2,3",
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0,1,2,3",
				ScmBytes:  50 * humanize.GByte,
				NvmeBytes: 700 * humanize.GByte,
			},
		},
		"No NVME": {
			storageRatio: 1,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:   "foo",
					ScmConfig:  []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{},
				},
			},
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0",
				ScmBytes:  100 * humanize.GByte,
				NvmeBytes: uint64(0),
			},
			expWarning: "Creating DAOS pool without NVME storage",
		},
		"SCM:NVME ratio": {
			storageRatio: 1,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName:  "foo",
					ScmConfig: []MockScmConfig{newScmCfg(0)},
					NvmeConfig: []MockNvmeConfig{
						newNvmeCfg(0, 0, 100*humanize.TByte),
					},
				},
			},
			expPoolConfig: MockPoolRespConfig{
				HostName:  "foo",
				Ranks:     "0",
				ScmBytes:  100 * humanize.GByte,
				NvmeBytes: 100 * humanize.TByte,
			},
			expWarning: "SCM:NVMe ratio is less than",
		},
		"single server error 1%": {
			storageRatio: 0.01,
			hostsConfigArray: []MockHostStorageConfig{
				{
					HostName: "foo",
					ScmConfig: []MockScmConfig{
						{
							MockStorageConfig: MockStorageConfig{
								TotalBytes:  100 * humanize.GByte,
								AvailBytes:  uint64(1),
								UsableBytes: uint64(1),
							},
							Rank: 0,
						},
					},
					NvmeConfig: []MockNvmeConfig{newNvmeCfg(0, 0)},
				},
			},
			expError: errors.New("Not enough SCM storage available with ratio 1%"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			// Add joined members for ranks referenced in MockHostStorageConfig.
			systemQueryResp := new(mgmtpb.SystemQueryResp)
			getSysQueryRespMembers(tc.hostsConfigArray, systemQueryResp)

			mockInvokerConfig := &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					{
						Responses: []*HostResponse{
							{
								Addr:    "foo",
								Message: systemQueryResp,
							},
						},
					},
				},
			}

			unaryResponse := new(UnaryResponse)
			for _, hostStorageConfig := range tc.hostsConfigArray {
				storageScanResp := MockStorageScanResp(t,
					hostStorageConfig.ScmConfig,
					hostStorageConfig.NvmeConfig)
				hostResponse := &HostResponse{
					Addr:    hostStorageConfig.HostName,
					Message: storageScanResp,
				}
				unaryResponse.Responses = append(unaryResponse.Responses, hostResponse)
			}
			mockInvokerConfig.UnaryResponseSet = append(mockInvokerConfig.UnaryResponseSet, unaryResponse)

			if tc.expPoolConfig.Ranks != "" {
				poolCreateResp := MockPoolCreateResp(t, &tc.expPoolConfig)
				hostResponse := &HostResponse{
					Addr:    tc.expPoolConfig.HostName,
					Message: poolCreateResp,
				}
				unaryResponse = new(UnaryResponse)
				unaryResponse.Responses = append(unaryResponse.Responses, hostResponse)
				mockInvokerConfig.UnaryResponseSet = append(mockInvokerConfig.UnaryResponseSet, unaryResponse)
			}

			mockInvoker := &MockRequestsRecorderInvoker{
				MockInvoker: *NewMockInvoker(log, mockInvokerConfig),
				Requests:    []UnaryRequest{},
			}

			req := &PoolCreateReq{}

			if tc.storageRatio != 0 {
				req.TierRatio = []float64{tc.storageRatio, tc.storageRatio}
			}
			if tc.tgtRanks != "" {
				req.Ranks = ranklist.RanksFromUint32(mockRanks(tc.tgtRanks))
			}

			_, gotErr := PoolCreate(context.Background(), mockInvoker, req)
			test.CmpErr(t, tc.expError, gotErr)
			if gotErr != nil {
				return
			}

			test.AssertEqual(t, len(mockInvoker.Requests), 3, "Invalid number of request sent")
			test.AssertTrue(t,
				reflect.TypeOf(mockInvoker.Requests[0]) == reflect.TypeOf(&SystemQueryReq{}),
				"Invalid request type: wanted="+reflect.TypeOf(&SystemQueryReq{}).String()+
					" got="+reflect.TypeOf(mockInvoker.Requests[0]).String())
			test.AssertTrue(t,
				reflect.TypeOf(mockInvoker.Requests[1]) == reflect.TypeOf(&StorageScanReq{}),
				"Invalid request type: wanted="+reflect.TypeOf(&StorageScanReq{}).String()+
					" got="+reflect.TypeOf(mockInvoker.Requests[1]).String())
			test.AssertTrue(t,
				reflect.TypeOf(mockInvoker.Requests[2]) == reflect.TypeOf(&PoolCreateReq{}),
				"Invalid request type: wanted="+reflect.TypeOf(&PoolCreateReq{}).String()+
					" got="+reflect.TypeOf(mockInvoker.Requests[2]).String())
			poolCreateRequest := mockInvoker.Requests[2].(*PoolCreateReq)
			test.AssertEqual(t,
				poolCreateRequest.TierBytes[0],
				tc.expPoolConfig.ScmBytes,
				"Invalid size of allocated SCM")
			test.AssertEqual(t,
				poolCreateRequest.TierBytes[1],
				tc.expPoolConfig.NvmeBytes,
				"Invalid size of allocated NVME")
			test.AssertEqual(t,
				poolCreateRequest.TotalBytes,
				uint64(0),
				"Invalid size of TotalBytes attribute: disabled with manual allocation")
			test.AssertTrue(t,
				poolCreateRequest.TierRatio == nil,
				"Invalid size of TierRatio attribute: disabled with manual allocation")

			test.AssertEqual(t,
				poolCreateRequest.Ranks,
				ranklist.MustCreateRankSet(tc.expPoolConfig.Ranks).Ranks(),
				"Invalid list of Ranks")
		})
	}
}

func TestControl_PoolRebuildManage(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolRebuildManageReq
		expErr error
	}{
		"no opcode": {
			req: &PoolRebuildManageReq{
				ID: test.MockUUID(),
			},
			expErr: errors.New("invalid pool-rebuild opcode"),
		},
		"local failure": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStart,
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStart,
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"-DER_GRPVER is retried": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStart,
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.GroupVersionMismatch, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"-DER_AGAIN is retried": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStop,
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TryAgain, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"start rebuild": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStart,
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.DaosResp{},
				),
			},
		},
		"start rebuild; with force flag": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStart,
				Force:  true,
			},
			expErr: errors.New("force flag not supported"),
		},
		"stop rebuild; with force flag": {
			req: &PoolRebuildManageReq{
				ID:     test.MockUUID(),
				OpCode: PoolRebuildOpCodeStop,
				Force:  true,
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.DaosResp{},
				),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolRebuildManage(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}

func TestControl_PoolSelfHealEval(t *testing.T) {
	for name, tc := range map[string]struct {
		mic    *MockInvokerConfig
		req    *PoolSelfHealEvalReq
		expErr error
	}{
		"local failure": {
			req: &PoolSelfHealEvalReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: &PoolSelfHealEvalReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", errors.New("remote failed"), nil),
			},
			expErr: errors.New("remote failed"),
		},
		"-DER_GRPVER is retried": {
			req: &PoolSelfHealEvalReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.GroupVersionMismatch, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"-DER_AGAIN is retried": {
			req: &PoolSelfHealEvalReq{
				ID: test.MockUUID(),
			},
			mic: &MockInvokerConfig{
				UnaryResponseSet: []*UnaryResponse{
					MockMSResponse("host1", daos.TryAgain, nil),
					MockMSResponse("host1", nil, &mgmtpb.DaosResp{}),
				},
			},
		},
		"self-heal evaluate": {
			req: &PoolSelfHealEvalReq{
				ID:         test.MockUUID(),
				SysPropVal: "exclude;pool_rebuild",
			},
			mic: &MockInvokerConfig{
				UnaryResponse: MockMSResponse("host1", nil,
					&mgmtpb.DaosResp{},
				),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mic := tc.mic
			if mic == nil {
				mic = DefaultMockInvokerConfig()
			}

			ctx := test.Context(t)
			mi := NewMockInvoker(log, mic)

			gotErr := PoolSelfHealEval(ctx, mi, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
		})
	}
}
