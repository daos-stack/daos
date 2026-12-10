//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"

	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/lib/daos"
)

// ObjBktsQuery implements the method defined for the Control Service.
//
// Query the evictable memory buckets used by an object on the engines of this host.
func (svc *ControlService) ObjBktsQuery(ctx context.Context, req *ctlpb.ObjBktsQueryReq) (*ctlpb.ObjBktsQueryResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	resp := new(ctlpb.ObjBktsQueryResp)
	for _, ei := range svc.harness.Instances() {
		if !ei.IsReady() {
			svc.log.Debugf("skipping not-ready instance")
			continue
		}

		engineRank, err := ei.GetRank()
		if err != nil {
			return nil, err
		}
		if !queryRank(req.GetRank(), engineRank) {
			svc.log.Debugf("skipping rank %d not specified in request", engineRank)
			continue
		}

		dresp, err := ei.CallDrpc(ctx, daos.MethodObjBktsQuery, req)
		if err != nil {
			return nil, errors.Wrapf(err, "rank %d object buckets query", engineRank)
		}

		rResp := new(ctlpb.ObjBktsRankResp)
		if err := proto.Unmarshal(dresp.Body, rResp); err != nil {
			return nil, errors.Wrap(err, "unmarshal ObjBktsQuery response")
		}
		rResp.Rank = engineRank.Uint32()

		resp.Ranks = append(resp.Ranks, rResp)
	}

	return resp, nil
}
