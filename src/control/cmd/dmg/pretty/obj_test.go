//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package pretty

import (
	"strings"
	"testing"

	"github.com/google/go-cmp/cmp"

	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
)

func TestPretty_PrintObjBktsQueryResp(t *testing.T) {
	for name, tc := range map[string]struct {
		resp   *control.ObjBktsQueryResp
		expOut string
	}{
		"nil response": {
			expOut: "",
		},
		"no shard": {
			resp: &control.ObjBktsQueryResp{
				Ranks: []*control.ObjBktsRank{
					{Addr: "host1", Rank: 0, Targets: []*control.ObjBktsTarget{{TargetIdx: 0}}},
				},
			},
			expOut: "No object shard found\n",
		},
		"shards and failures": {
			resp: &control.ObjBktsQueryResp{
				Ranks: []*control.ObjBktsRank{
					{
						Addr: "host1",
						Rank: 1,
						Targets: []*control.ObjBktsTarget{
							{
								TargetIdx: 2,
								Shards: []*control.ObjShardBkts{
									{
										Shard:        5,
										LayoutVer:    3,
										BktCnt:       2,
										Cached:       true,
										CachedBktCnt: 1,
										Mismatch:     true,
										Bkts: []*control.ObjBkt{
											{ID: 7, Shared: true, Allocated: 1 << 20, MaxSize: 16 << 20},
											{ID: 9, Allocated: 4096, MaxSize: 16 << 20},
										},
									},
								},
							},
							{TargetIdx: 3, Status: daos.Nonexistent},
							{TargetIdx: 4, Status: daos.Nonexistent},
						},
					},
					{Addr: "host2", Rank: 2, Status: daos.TryAgain},
				},
			},
			expOut: `
Rank 1 (host1), target 2, shard 5, layout version 3
  Durable bucket count: 2
  Cached bucket count: 1
  WARNING: cached bucket chain differs from the durable one
  Bucket ID Shared Allocated Max Size 
  --------- ------ --------- -------- 
  7         yes    1.0 MiB   16 MiB   
  9         no     4.0 KiB   16 MiB   

Rank 1 (host1), target(s) [3-4]: ` + daos.Nonexistent.Error() + `
Rank 2 (host2): ` + daos.TryAgain.Error() + `
`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			var out strings.Builder
			err := PrintObjBktsQueryResp(tc.resp, &out)
			if tc.resp == nil {
				if err == nil {
					t.Fatal("expected error")
				}
				return
			}
			if err != nil {
				t.Fatal(err)
			}
			if diff := cmp.Diff(strings.TrimLeft(tc.expOut, "\n"), out.String()); diff != "" {
				t.Fatalf("unexpected output (-want, +got):\n%s\n", diff)
			}
		})
	}
}
