//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"testing"

	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/testing/protocmp"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/server/config"
	"github.com/daos-stack/daos/src/control/server/engine"
)

func TestServer_ControlService_ObjBktsQuery(t *testing.T) {
	rankNums := []uint32{1, 6}

	engineResp := &ctlpb.ObjBktsRankResp{
		Targets: []*ctlpb.ObjBktsTarget{
			{
				TargetIdx: 0,
				Shards: []*ctlpb.ObjShardBkts{
					{
						Shard:  2,
						BktCnt: 2,
						Bkts: []*ctlpb.ObjBkt{
							{Id: 5, Shared: true, Allocated: 4096, MaxSize: 16 << 20},
							{Id: 9, Allocated: 8192, MaxSize: 16 << 20},
						},
					},
				},
			},
			{
				TargetIdx: 1,
				Status:    daos.Nonexistent.Int32(),
			},
		},
	}

	drpcRespWithMessage := func(t *testing.T, message proto.Message) *drpc.Response {
		mesgBytes, err := proto.Marshal(message)
		if err != nil {
			t.Fatal(err)
		}

		return &drpc.Response{
			Body: mesgBytes,
		}
	}

	rankResp := func(rank uint32) *ctlpb.ObjBktsRankResp {
		rr := proto.Clone(engineResp).(*ctlpb.ObjBktsRankResp)
		rr.Rank = rank
		return rr
	}

	for name, tc := range map[string]struct {
		req      *ctlpb.ObjBktsQueryReq
		drpcErr  error
		drpcResp *drpc.Response
		expErr   error
		expResp  *ctlpb.ObjBktsQueryResp
	}{
		"nil req": {
			expErr: errors.New("nil"),
		},
		"all ranks": {
			req:      &ctlpb.ObjBktsQueryReq{Rank: uint32(ranklist.NilRank)},
			drpcResp: drpcRespWithMessage(t, engineResp),
			expResp: &ctlpb.ObjBktsQueryResp{
				Ranks: []*ctlpb.ObjBktsRankResp{rankResp(rankNums[0]), rankResp(rankNums[1])},
			},
		},
		"single rank": {
			req:      &ctlpb.ObjBktsQueryReq{Rank: rankNums[1]},
			drpcResp: drpcRespWithMessage(t, engineResp),
			expResp: &ctlpb.ObjBktsQueryResp{
				Ranks: []*ctlpb.ObjBktsRankResp{rankResp(rankNums[1])},
			},
		},
		"rank not on server": {
			req:      &ctlpb.ObjBktsQueryReq{Rank: 42},
			drpcResp: drpcRespWithMessage(t, engineResp),
			expResp:  &ctlpb.ObjBktsQueryResp{},
		},
		"engine failure": {
			req:      &ctlpb.ObjBktsQueryReq{Rank: rankNums[0]},
			drpcResp: drpcRespWithMessage(t, &ctlpb.ObjBktsRankResp{Status: daos.NotSupported.Int32()}),
			expResp: &ctlpb.ObjBktsQueryResp{
				Ranks: []*ctlpb.ObjBktsRankResp{
					{Rank: rankNums[0], Status: daos.NotSupported.Int32()},
				},
			},
		},
		"dRPC error": {
			req:     &ctlpb.ObjBktsQueryReq{Rank: rankNums[0]},
			drpcErr: errors.New("mock dRPC Connect error"),
			expErr:  errors.New("mock dRPC Connect error"),
		},
		"dRPC bad response": {
			req:      &ctlpb.ObjBktsQueryReq{Rank: rankNums[0]},
			drpcResp: &drpc.Response{Body: []byte("garbage")},
			expErr:   errors.New("unmarshal"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(2),
				engine.MockConfig().WithTargetCount(2),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)
			for i, e := range svc.harness.instances {
				srv, ok := e.(*EngineInstance)
				if !ok {
					t.Fatalf("setup error - wrong type for Engine (%T)", e)
				}

				setupTestEngine(t, srv, rankNums[i])

				drpcCfg := new(mockDrpcClientConfig)
				drpcCfg.ConnectError = tc.drpcErr
				drpcCfg.SendMsgResponse = tc.drpcResp

				srv.getDrpcClientFn = func(s string) drpc.DomainSocketClient {
					return newMockDrpcClient(drpcCfg)
				}
			}

			resp, err := svc.ObjBktsQuery(ctx, tc.req)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "ObjBktsQueryResp", tc.expResp, resp, protocmp.Transform())
		})
	}
}
