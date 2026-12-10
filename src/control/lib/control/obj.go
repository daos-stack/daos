//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"context"
	"sort"

	"github.com/pkg/errors"
	"google.golang.org/grpc"
	"google.golang.org/protobuf/proto"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

type (
	// ObjBktsQueryReq contains the parameters for an object buckets query request.
	ObjBktsQueryReq struct {
		unaryRequest
		PoolUUID  string
		ContUUID  string
		OidHi     uint64
		OidLo     uint64
		Rank      ranklist.Rank // ranklist.NilRank to query all ranks
		TargetIdx []uint32      // empty to query all targets
	}

	// ObjBkt describes an evictable memory bucket used by an object shard.
	ObjBkt struct {
		ID        uint32 `json:"id"`
		Shared    bool   `json:"shared"`
		Allocated uint64 `json:"allocated"`
		MaxSize   uint64 `json:"max_size"`
	}

	// ObjShardBkts describes the memory buckets used by an object shard.
	ObjShardBkts struct {
		Shard        uint32    `json:"shard"`
		LayoutVer    uint32    `json:"layout_ver"`
		BktCnt       uint32    `json:"bkt_cnt"`
		Bkts         []*ObjBkt `json:"bkts"`
		Cached       bool      `json:"cached"`
		CachedBktCnt uint32    `json:"cached_bkt_cnt"`
		Mismatch     bool      `json:"mismatch"`
	}

	// ObjBktsTarget contains the object shards found on an engine target.
	ObjBktsTarget struct {
		TargetIdx uint32          `json:"target_idx"`
		Status    daos.Status     `json:"status"`
		Shards    []*ObjShardBkts `json:"shards"`
	}

	// ObjBktsRank contains the object buckets query result of an engine rank.
	ObjBktsRank struct {
		Addr    string           `json:"addr"`
		Rank    ranklist.Rank    `json:"rank"`
		Status  daos.Status      `json:"status"`
		Targets []*ObjBktsTarget `json:"targets"`
	}

	// ObjBktsQueryResp contains the results of an object buckets query.
	ObjBktsQueryResp struct {
		HostErrorsResp
		Ranks []*ObjBktsRank `json:"ranks"`
	}
)

func objBktsRankFromPB(addr string, pbRank *ctlpb.ObjBktsRankResp) *ObjBktsRank {
	rank := &ObjBktsRank{
		Addr:   addr,
		Rank:   ranklist.Rank(pbRank.GetRank()),
		Status: daos.Status(pbRank.GetStatus()),
	}

	for _, pbTgt := range pbRank.GetTargets() {
		tgt := &ObjBktsTarget{
			TargetIdx: pbTgt.GetTargetIdx(),
			Status:    daos.Status(pbTgt.GetStatus()),
		}
		for _, pbShard := range pbTgt.GetShards() {
			shard := &ObjShardBkts{
				Shard:        pbShard.GetShard(),
				LayoutVer:    pbShard.GetLayoutVer(),
				BktCnt:       pbShard.GetBktCnt(),
				Cached:       pbShard.GetCached(),
				CachedBktCnt: pbShard.GetCachedBktCnt(),
				Mismatch:     pbShard.GetMismatch(),
			}
			for _, pbBkt := range pbShard.GetBkts() {
				shard.Bkts = append(shard.Bkts, &ObjBkt{
					ID:        pbBkt.GetId(),
					Shared:    pbBkt.GetShared(),
					Allocated: pbBkt.GetAllocated(),
					MaxSize:   pbBkt.GetMaxSize(),
				})
			}
			tgt.Shards = append(tgt.Shards, shard)
		}
		rank.Targets = append(rank.Targets, tgt)
	}

	return rank
}

// ObjBktsQuery queries the evictable memory buckets (MD-on-SSD phase 2) used by
// an object on engines of the hosts in the request host list.
func ObjBktsQuery(ctx context.Context, rpcClient UnaryInvoker, req *ObjBktsQueryReq) (*ObjBktsQueryResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}
	if err := checkUUID(req.PoolUUID); err != nil {
		return nil, errors.Wrap(err, "invalid pool UUID")
	}
	if err := checkUUID(req.ContUUID); err != nil {
		return nil, errors.Wrap(err, "invalid container UUID")
	}
	if req.OidHi == 0 && req.OidLo == 0 {
		return nil, errors.New("invalid object ID")
	}

	pbReq := &ctlpb.ObjBktsQueryReq{
		PoolUuid:  req.PoolUUID,
		ContUuid:  req.ContUUID,
		OidHi:     req.OidHi,
		OidLo:     req.OidLo,
		Rank:      req.Rank.Uint32(),
		TargetIdx: req.TargetIdx,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return ctlpb.NewCtlSvcClient(conn).ObjBktsQuery(ctx, pbReq)
	})

	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	resp := new(ObjBktsQueryResp)
	for _, hostResp := range ur.Responses {
		if hostResp.Error != nil {
			if err := resp.addHostError(hostResp.Addr, hostResp.Error); err != nil {
				return nil, err
			}
			continue
		}

		pbResp, ok := hostResp.Message.(*ctlpb.ObjBktsQueryResp)
		if !ok {
			return nil, errors.Errorf("unable to unpack message: %+v", hostResp.Message)
		}

		for _, pbRank := range pbResp.GetRanks() {
			resp.Ranks = append(resp.Ranks, objBktsRankFromPB(hostResp.Addr, pbRank))
		}
	}

	sort.Slice(resp.Ranks, func(i, j int) bool {
		return resp.Ranks[i].Rank < resp.Ranks[j].Rank
	})

	return resp, nil
}
