//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"testing"

	"github.com/google/go-cmp/cmp"
	"github.com/pkg/errors"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
)

func TestControl_ObjBktsQuery(t *testing.T) {
	validReq := func() *ObjBktsQueryReq {
		return &ObjBktsQueryReq{
			PoolUUID: test.MockUUID(1),
			ContUUID: test.MockUUID(2),
			OidHi:    1,
			OidLo:    2,
			Rank:     ranklist.NilRank,
		}
	}
	pbRank := func(rank uint32) *ctlpb.ObjBktsRankResp {
		return &ctlpb.ObjBktsRankResp{
			Rank: rank,
			Targets: []*ctlpb.ObjBktsTarget{
				{
					TargetIdx: 1,
					Shards: []*ctlpb.ObjShardBkts{
						{
							Shard:        3,
							BktCnt:       2,
							Cached:       true,
							CachedBktCnt: 2,
							Bkts: []*ctlpb.ObjBkt{
								{Id: 5, Shared: true, Allocated: 100, MaxSize: 1000},
								{Id: 7, Allocated: 200, MaxSize: 1000},
							},
						},
					},
				},
				{
					TargetIdx: 2,
					Status:    daos.Nonexistent.Int32(),
				},
			},
		}
	}
	expRank := func(addr string, rank uint32) *ObjBktsRank {
		return &ObjBktsRank{
			Addr: addr,
			Rank: ranklist.Rank(rank),
			Targets: []*ObjBktsTarget{
				{
					TargetIdx: 1,
					Shards: []*ObjShardBkts{
						{
							Shard:        3,
							BktCnt:       2,
							Cached:       true,
							CachedBktCnt: 2,
							Bkts: []*ObjBkt{
								{ID: 5, Shared: true, Allocated: 100, MaxSize: 1000},
								{ID: 7, Allocated: 200, MaxSize: 1000},
							},
						},
					},
				},
				{
					TargetIdx: 2,
					Status:    daos.Nonexistent,
				},
			},
		}
	}

	for name, tc := range map[string]struct {
		req     *ObjBktsQueryReq
		mic     *MockInvokerConfig
		expResp *ObjBktsQueryResp
		expErr  error
	}{
		"nil request": {
			expErr: errors.New("nil"),
		},
		"invalid pool UUID": {
			req: func() *ObjBktsQueryReq {
				r := validReq()
				r.PoolUUID = "bad"
				return r
			}(),
			expErr: errors.New("invalid pool UUID"),
		},
		"invalid container UUID": {
			req: func() *ObjBktsQueryReq {
				r := validReq()
				r.ContUUID = "bad"
				return r
			}(),
			expErr: errors.New("invalid container UUID"),
		},
		"invalid object ID": {
			req: func() *ObjBktsQueryReq {
				r := validReq()
				r.OidHi = 0
				r.OidLo = 0
				return r
			}(),
			expErr: errors.New("invalid object ID"),
		},
		"local failure": {
			req: validReq(),
			mic: &MockInvokerConfig{
				UnaryError: errors.New("local failed"),
			},
			expErr: errors.New("local failed"),
		},
		"remote failure": {
			req: validReq(),
			mic: &MockInvokerConfig{
				UnaryResponse: &UnaryResponse{
					Responses: []*HostResponse{
						{Addr: "host1", Error: errors.New("remote failed")},
					},
				},
			},
			expResp: &ObjBktsQueryResp{
				HostErrorsResp: MockHostErrorsResp(t, &MockHostError{"host1", "remote failed"}),
			},
		},
		"multiple hosts sorted by rank": {
			req: validReq(),
			mic: &MockInvokerConfig{
				UnaryResponse: &UnaryResponse{
					Responses: []*HostResponse{
						{
							Addr: "host1",
							Message: &ctlpb.ObjBktsQueryResp{
								Ranks: []*ctlpb.ObjBktsRankResp{pbRank(3), pbRank(1)},
							},
						},
						{
							Addr: "host2",
							Message: &ctlpb.ObjBktsQueryResp{
								Ranks: []*ctlpb.ObjBktsRankResp{pbRank(2)},
							},
						},
					},
				},
			},
			expResp: &ObjBktsQueryResp{
				Ranks: []*ObjBktsRank{
					expRank("host1", 1), expRank("host2", 2), expRank("host1", 3),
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

			gotResp, gotErr := ObjBktsQuery(ctx, mi, tc.req)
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
