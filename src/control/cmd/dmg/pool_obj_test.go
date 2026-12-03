//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"testing"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

func TestDmg_PoolQueryObjBktsCmd(t *testing.T) {
	poolUUID := "031bcaf8-f0f5-42ef-b3c5-ee048676dceb"
	contUUID := "12345678-1234-1234-1234-123456789abc"

	runCmdTests(t, []cmdTest{
		{
			"missing container",
			"pool query-obj-bkts " + poolUUID + " --oid 1.2",
			"",
			errors.New("--cont"),
		},
		{
			"missing oid",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID,
			"",
			errors.New("--oid"),
		},
		{
			"bad oid format",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID + " --oid foo",
			"",
			errors.New("invalid object ID"),
		},
		{
			"trailing garbage in oid",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID + " --oid 1.2x",
			"",
			errors.New("invalid object ID"),
		},
		{
			"zero oid",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID + " --oid 0.0",
			"",
			errors.New("invalid object ID"),
		},
		{
			"bad container uuid",
			"pool query-obj-bkts " + poolUUID + " --cont foo --oid 1.2",
			"",
			errors.New("invalid container UUID"),
		},
		{
			"all ranks and targets",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID + " --oid 1.2",
			printRequest(t, &control.ObjBktsQueryReq{
				PoolUUID: poolUUID,
				ContUUID: contUUID,
				OidHi:    1,
				OidLo:    2,
				Rank:     ranklist.NilRank,
			}),
			nil,
		},
		{
			"specific rank and targets",
			"pool query-obj-bkts " + poolUUID + " --cont " + contUUID +
				" --oid 72057594037927936.3 --rank 2 --target-idx 0,3-4",
			printRequest(t, &control.ObjBktsQueryReq{
				PoolUUID:  poolUUID,
				ContUUID:  contUUID,
				OidHi:     72057594037927936,
				OidLo:     3,
				Rank:      2,
				TargetIdx: []uint32{0, 3, 4},
			}),
			nil,
		},
	})
}
