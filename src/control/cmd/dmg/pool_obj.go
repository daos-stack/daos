//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"strings"

	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/cmd/dmg/pretty"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ui"
)

// objectIDFlag is a DAOS object ID in the format of "<hi>.<lo>".
type objectIDFlag struct {
	hi uint64
	lo uint64
}

func (f *objectIDFlag) UnmarshalFlag(fv string) error {
	var hi, lo uint64
	var extra string

	if n, _ := fmt.Sscanf(fv, "%d.%d%s", &hi, &lo, &extra); n != 2 {
		return errors.Errorf("invalid object ID %q, expected format <hi>.<lo>", fv)
	}
	if hi == 0 && lo == 0 {
		return errors.Errorf("invalid object ID %q", fv)
	}

	f.hi = hi
	f.lo = lo
	return nil
}

func (f objectIDFlag) String() string {
	return fmt.Sprintf("%d.%d", f.hi, f.lo)
}

// poolQueryObjBktsCmd is the struct representing the command to query the evictable
// memory buckets used by an object.
type poolQueryObjBktsCmd struct {
	poolCmd
	hostListCmd
	rankCmd

	Cont    string         `long:"cont" required:"1" description:"Container UUID"`
	OID     objectIDFlag   `long:"oid" required:"1" description:"Object ID (<hi>.<lo>)"`
	Targets ui.RankSetFlag `long:"target-idx" description:"Comma-separated list of target index(es) to be queried (default: all)"`
}

func (cmd *poolQueryObjBktsCmd) poolUUID() (string, error) {
	if cmd.PoolID().HasUUID() {
		return cmd.PoolID().UUID.String(), nil
	}

	// Engine only knows the pool UUID, resolve the label through the MS.
	resp, err := control.PoolQuery(cmd.MustLogCtx(), cmd.ctlInvoker, &control.PoolQueryReq{
		ID:        cmd.PoolID().String(),
		QueryMask: daos.HealthOnlyPoolQueryMask,
	})
	if err != nil {
		return "", errors.Wrap(err, "pool query failed")
	}
	if resp.UUID == uuid.Nil {
		return "", errors.Errorf("failed to resolve pool %s", cmd.PoolID())
	}

	return resp.UUID.String(), nil
}

// Execute is run when poolQueryObjBktsCmd subcommand is activated.
func (cmd *poolQueryObjBktsCmd) Execute(_ []string) error {
	ctx := cmd.MustLogCtx()

	if _, err := uuid.Parse(cmd.Cont); err != nil {
		return errors.Errorf("invalid container UUID %q", cmd.Cont)
	}

	poolUUID, err := cmd.poolUUID()
	if err != nil {
		return err
	}

	req := &control.ObjBktsQueryReq{
		PoolUUID: poolUUID,
		ContUUID: cmd.Cont,
		OidHi:    cmd.OID.hi,
		OidLo:    cmd.OID.lo,
		Rank:     cmd.GetRank(),
	}
	for _, tgt := range cmd.Targets.RankSet.Ranks() {
		req.TargetIdx = append(req.TargetIdx, tgt.Uint32())
	}
	req.SetHostList(cmd.getHostList())

	resp, err := control.ObjBktsQuery(ctx, cmd.ctlInvoker, req)
	if cmd.JSONOutputEnabled() {
		if err != nil {
			return cmd.OutputJSON(nil, err)
		}
		return cmd.OutputJSON(resp, resp.Errors())
	}
	if err != nil {
		return errors.Wrap(err, "object buckets query failed")
	}

	var outErr strings.Builder
	if err := pretty.PrintResponseErrors(resp, &outErr); err != nil {
		return err
	}
	if outErr.Len() > 0 {
		cmd.Error(outErr.String())
	}

	var out strings.Builder
	fmt.Fprintf(&out, "Object %s in pool %s container %s\n", cmd.OID, poolUUID, cmd.Cont)
	if err := pretty.PrintObjBktsQueryResp(resp, &out); err != nil {
		return err
	}
	cmd.Info(out.String())

	return resp.Errors()
}
