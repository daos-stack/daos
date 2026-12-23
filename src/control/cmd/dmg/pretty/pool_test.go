//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package pretty

import (
	"errors"
	"fmt"
	"strings"
	"testing"

	"github.com/dustin/go-humanize"
	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

func TestPretty_PrintPoolQueryTargetResponse(t *testing.T) {
	tier0 := &daos.StorageUsageStats{
		Total:     6000000000,
		Free:      5000000000,
		MediaType: daos.StorageMediaTypeScm,
	}
	tier1 := &daos.StorageUsageStats{
		Total:     100000000000,
		Free:      90000000000,
		MediaType: daos.StorageMediaTypeNvme,
	}

	for name, tc := range map[string]struct {
		pqtr        *control.PoolQueryTargetResp
		expPrintStr string
	}{
		"empty response": {
			pqtr:        &control.PoolQueryTargetResp{},
			expPrintStr: "\n",
		},
		"der_nonexist response (e.g., invalid target_idx input)": {
			pqtr: &control.PoolQueryTargetResp{
				Status: -1005,
			},
			expPrintStr: "\n",
		},
		"valid: multiple target (mixed statuses exclude 2 targets in progress)": {
			pqtr: &control.PoolQueryTargetResp{
				Status: 0,
				Infos: []*daos.PoolQueryTargetInfo{
					{
						State: daos.PoolTargetStateDown,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateDownOut,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
				},
			},
			expPrintStr: `
Target: state down
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state down_out
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
`,
		},
		"invalid target state": {
			pqtr: &control.PoolQueryTargetResp{
				Status: 0,
				Infos: []*daos.PoolQueryTargetInfo{
					{
						State: 42,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateDownOut,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{tier0, tier1},
					},
				},
			},
			expPrintStr: `
Target: state invalid
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state down_out
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
`,
		},
		"three tiers; third tier unknown StorageMediaType": {
			pqtr: &control.PoolQueryTargetResp{
				Status: 0,
				Infos: []*daos.PoolQueryTargetInfo{
					{
						State: daos.PoolTargetStateDown,
						Space: []*daos.StorageUsageStats{
							tier0, tier1,
							{
								Total: 800000000000,
								Free:  200000000000,
							},
						},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{
							tier0, tier1,
							{
								Total: 800000000000,
								Free:  200000000000,
							},
						},
					},
					{
						State: daos.PoolTargetStateDownOut,
						Space: []*daos.StorageUsageStats{
							tier0, tier1,
							{
								Total:     800000000000,
								Free:      200000000000,
								MediaType: daos.StorageMediaType(3),
							},
						},
					},
					{
						State: daos.PoolTargetStateUpIn,
						Space: []*daos.StorageUsageStats{
							tier0, tier1,
							{
								Total: 800000000000,
								Free:  200000000000,
							},
						},
					},
				},
			},
			expPrintStr: `
Target: state down
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
- Storage tier 2 (UNKNOWN):
  Total size: 800 GB
  Free: 200 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
- Storage tier 2 (UNKNOWN):
  Total size: 800 GB
  Free: 200 GB
Target: state down_out
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
- Storage tier 2 (UNKNOWN):
  Total size: 800 GB
  Free: 200 GB
Target: state up_in
- Storage tier 0 (SCM):
  Total size: 6.0 GB
  Free: 5.0 GB
- Storage tier 1 (NVME):
  Total size: 100 GB
  Free: 90 GB
- Storage tier 2 (UNKNOWN):
  Total size: 800 GB
  Free: 200 GB
`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			var bld strings.Builder
			if err := PrintPoolQueryTargetResponse(tc.pqtr, &bld); err != nil {
				t.Fatal(err)
			}

			if diff := cmp.Diff(strings.TrimLeft(tc.expPrintStr, "\n"), bld.String()); diff != "" {
				t.Fatalf("unexpected format string (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func mockRanks(ranks ...uint32) []uint32 {
	return ranks
}

func TestPretty_PrintPoolCreateResp(t *testing.T) {
	for name, tc := range map[string]struct {
		pcr         *control.PoolCreateResp
		expPrintStr string
		expErr      error
	}{
		"nil response": {
			expErr: errors.New("nil response"),
		},
		"empty response": {
			pcr:    &control.PoolCreateResp{},
			expErr: errors.New("0 storage tiers"),
		},
		"basic": {
			pcr: &control.PoolCreateResp{
				UUID:     test.MockUUID(),
				SvcReps:  mockRanks(0, 1, 2),
				TgtRanks: mockRanks(0, 1, 2, 3),
				TierBytes: []uint64{
					600 * humanize.MByte,
					10 * humanize.GByte,
				},
				MemFileBytes: 300 * humanize.MByte,
			},
			expPrintStr: fmt.Sprintf(`
Pool created with 5.66%%,94.34%% storage tier ratio
-------------------------------------------------
  UUID                 : %s
  Service Leader       : 0                                   
  Service Ranks        : [0-2]                               
  Storage Ranks        : [0-3]                               
  Total Size           : 42 GB                               
  Storage tier 0 (SCM) : 2.4 GB (600 MB / rank)              
  Storage tier 1 (NVMe): 40 GB (10 GB / rank)                

`, test.MockPoolUUID()),
		},
		"basic; MD-on-SSD": {
			pcr: &control.PoolCreateResp{
				UUID:     test.MockUUID(),
				SvcReps:  mockRanks(0, 1, 2),
				TgtRanks: mockRanks(0, 1, 2, 3),
				TierBytes: []uint64{
					600 * humanize.MByte,
					10 * humanize.GByte,
				},
				MemFileBytes:  300 * humanize.MByte,
				MdOnSsdActive: true,
			},
			expPrintStr: fmt.Sprintf(`
Pool created with 5.66%%,94.34%% storage tier ratio
-------------------------------------------------
  UUID             : %s
  Service Leader   : 0                                   
  Service Ranks    : [0-2]                               
  Storage Ranks    : [0-3]                               
  Total Size       : 42 GB                               
  Metadata Storage : 2.4 GB (600 MB / rank)              
  Data Storage     : 40 GB (10 GB / rank)                
  Memory File Size : 1.2 GB (300 MB / rank)              

`, test.MockPoolUUID()),
		},
		"no nvme": {
			pcr: &control.PoolCreateResp{
				UUID:     test.MockUUID(),
				SvcReps:  mockRanks(0, 1, 2),
				TgtRanks: mockRanks(0, 1, 2, 3),
				TierBytes: []uint64{
					600 * humanize.MByte,
				},
			},
			expPrintStr: fmt.Sprintf(`
Pool created with 100.00%% storage tier ratio
--------------------------------------------
  UUID                 : %s
  Service Leader       : 0                                   
  Service Ranks        : [0-2]                               
  Storage Ranks        : [0-3]                               
  Total Size           : 2.4 GB                              
  Storage tier 0 (SCM) : 2.4 GB (600 MB / rank)              

`, test.MockPoolUUID()),
		},
	} {
		t.Run(name, func(t *testing.T) {
			var bld strings.Builder
			gotErr := PrintPoolCreateResponse(tc.pcr, &bld)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(strings.TrimLeft(tc.expPrintStr, "\n"), bld.String()); diff != "" {
				t.Fatalf("unexpected format string (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestPretty_PrintListPoolsResponse(t *testing.T) {
	exampleTierStats := []*daos.StorageUsageStats{
		{
			MediaType: daos.StorageMediaTypeScm,
			Total:     100 * humanize.GByte,
			Free:      20 * humanize.GByte,
			Min:       5 * humanize.GByte,
			Max:       6 * humanize.GByte,
		},
		{
			MediaType: daos.StorageMediaTypeNvme,
			Total:     6 * humanize.TByte,
			Free:      1 * humanize.TByte,
			Min:       20 * humanize.GByte,
			Max:       50 * humanize.GByte,
		},
	}

	for name, tc := range map[string]struct {
		resp        *control.ListPoolsResp
		verbose     bool
		noQuery     bool
		expErr      error
		expPrintStr string
	}{
		"empty response": {
			resp:        &control.ListPoolsResp{},
			expPrintStr: msgNoPools + "\n",
		},
		"one pool; no uuid": {
			resp: &control.ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						ServiceReplicas: []ranklist.Rank{0, 1, 2},
						TierStats:       exampleTierStats,
					},
				},
			},
			expErr: errors.New("no uuid"),
		},
		"two pools; diff num tiers": {
			resp: &control.ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						UUID:             test.MockPoolUUID(1),
						ServiceReplicas:  []ranklist.Rank{0, 1, 2},
						TierStats:        exampleTierStats,
						TotalTargets:     16,
						ActiveTargets:    16,
						DisabledTargets:  0,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						QueryMask:        daos.DefaultPoolQueryMask,
					},
					{
						UUID:             test.MockPoolUUID(2),
						Label:            "one",
						ServiceReplicas:  []ranklist.Rank{3, 4, 5},
						TierStats:        exampleTierStats[1:],
						TotalTargets:     64,
						ActiveTargets:    56,
						DisabledTargets:  8,
						PoolLayoutVer:    2,
						UpgradeLayoutVer: 2,
						QueryMask:        daos.DefaultPoolQueryMask,
					},
				},
			},
			expErr: errors.New("has 1 storage tiers, want 2"),
		},
		"two pools; one failed query": {
			resp: &control.ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						Label:            "one",
						UUID:             test.MockPoolUUID(1),
						ServiceReplicas:  []ranklist.Rank{0, 1, 2},
						TierStats:        exampleTierStats,
						TotalTargets:     16,
						ActiveTargets:    16,
						DisabledTargets:  0,
						State:            daos.PoolServiceStateReady,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						QueryMask:        daos.DefaultPoolQueryMask,
					},
					{
						Label:           "two",
						UUID:            test.MockPoolUUID(2),
						ServiceReplicas: []ranklist.Rank{3, 4, 5},
					},
				},
				QueryErrors: map[uuid.UUID]*control.PoolQueryErr{
					test.MockPoolUUID(2): {
						Error: errors.New("stats unavailable"),
					},
				},
			},
			expPrintStr: `
Query on pool "two" unsuccessful, error: "stats unavailable"

Pool Size   State Used Imbalance Disabled UpgradeNeeded? 
---- ----   ----- ---- --------- -------- -------------- 
one  6.0 TB Ready 83%  8%        0/16     1->2           

`,
		},
		"three pools; one failed query; one query bad status": {
			resp: &control.ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						Label:            "one",
						UUID:             test.MockPoolUUID(1),
						ServiceReplicas:  []ranklist.Rank{0, 1, 2},
						TierStats:        exampleTierStats,
						TotalTargets:     16,
						ActiveTargets:    16,
						DisabledTargets:  0,
						State:            daos.PoolServiceStateReady,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 1,
						QueryMask:        daos.DefaultPoolQueryMask,
					},
					{
						UUID:            test.MockPoolUUID(2),
						ServiceReplicas: []ranklist.Rank{3, 4, 5},
					},
					{
						Label:           "three",
						UUID:            test.MockPoolUUID(3),
						ServiceReplicas: []ranklist.Rank{3, 4, 5},
					},
				},
				QueryErrors: map[uuid.UUID]*control.PoolQueryErr{
					test.MockPoolUUID(2): {
						Error: errors.New("stats unavailable"),
					},
					test.MockPoolUUID(3): {
						Status: daos.NotInit,
					},
				},
			},
			expPrintStr: fmt.Sprintf(`
Query on pool "00000002" unsuccessful, error: "stats unavailable"
Query on pool "three" unsuccessful, status: %q

Pool Size   State Used Imbalance Disabled 
---- ----   ----- ---- --------- -------- 
one  6.0 TB Ready 83%%  8%%        0/16     

`, daos.NotInit),
		},
		"verbose, empty response": {
			resp:        &control.ListPoolsResp{},
			verbose:     true,
			expPrintStr: msgNoPools + "\n",
		},
		"verbose, two pools": {
			resp: &control.ListPoolsResp{
				Pools: []*daos.PoolInfo{
					{
						UUID:             test.MockPoolUUID(1),
						TierStats:        exampleTierStats,
						TotalTargets:     16,
						ActiveTargets:    16,
						DisabledTargets:  0,
						State:            daos.PoolServiceStateReady,
						PoolLayoutVer:    1,
						UpgradeLayoutVer: 2,
						Rebuild: &daos.PoolRebuildStatus{
							State: daos.PoolRebuildStateIdle,
						},
						QueryMask: daos.DefaultPoolQueryMask,
					},
				},
			},
			verbose: true,
			expPrintStr: `
Label UUID                                 State SvcReps SCM Size SCM Used SCM Imbalance NVME Size NVME Used NVME Imbalance Disabled UpgradeNeeded? Rebuild State 
----- ----                                 ----- ------- -------- -------- ------------- --------- --------- -------------- -------- -------------- ------------- 
-     00000001-0001-0001-0001-000000000001 Ready N/A     100 GB   80 GB    16%           6.0 TB    5.0 TB    8%             0/16     1->2           idle          

`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			var bld strings.Builder

			// pass the same io writer to standard and error stream
			// parameters to mimic combined output seen on terminal
			err := PrintListPoolsResponse(&bld, &bld, tc.resp, tc.verbose, tc.noQuery)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(strings.TrimLeft(tc.expPrintStr, "\n"), bld.String()); diff != "" {
				t.Fatalf("unexpected format string (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestPretty_PrintPoolRanksResps(t *testing.T) {
	for name, tc := range map[string]struct {
		resps  []*control.PoolRanksResp
		expErr error
		expOut string
	}{
		"normal pool drain response": {
			resps: []*control.PoolRanksResp{
				{
					ID: test.MockUUID(1),
					Results: []*control.PoolRankResult{
						{Rank: 0}, {Rank: 1}, {Rank: 2},
					},
				},
			},
			expOut: `
Pool                                 Ranks Result Reason 
----                                 ----- ------ ------ 
00000001-0001-0001-0001-000000000001 0-2   OK     -      

`,
		},
		"normal response; use labels": {
			resps: []*control.PoolRanksResp{
				{
					ID: "label1",
					Results: []*control.PoolRankResult{
						{Rank: 0}, {Rank: 1}, {Rank: 2}, {Rank: 3},
					},
				},
				{
					ID: "label2",
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 2}, {Rank: 3}, {Rank: 4},
					},
				},
			},
			expOut: `
Pool   Ranks Result Reason 
----   ----- ------ ------ 
label1 0-3   OK     -      
label2 1-4   OK     -      

`,
		},
		"multiple response with failures": {
			resps: []*control.PoolRanksResp{
				{
					ID: test.MockUUID(1),
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 2},
					},
				},
				{
					ID: test.MockUUID(2),
					Results: []*control.PoolRankResult{
						{Rank: 0},
						{Rank: 1, Errored: true, Msg: "fail1"},
						{Rank: 2, Errored: true, Msg: "fail2"},
						{Rank: 3, Errored: true, Msg: "fail1"},
					},
				},
			},
			expOut: `
Pool                                 Ranks Result Reason 
----                                 ----- ------ ------ 
00000001-0001-0001-0001-000000000001 1-2   OK     -      
00000002-0002-0002-0002-000000000002 0     OK     -      
00000002-0002-0002-0002-000000000002 1,3   FAIL   fail1  
00000002-0002-0002-0002-000000000002 2     FAIL   fail2  

`,
		},
		"reintegrate; modes of the ranks reported": {
			resps: []*control.PoolRanksResp{
				{
					ID: "label1",
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 2}, {Rank: 3}, {Rank: 4},
						{Rank: 5}, {Rank: 6},
					},
					RankInfo: []*control.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   control.PoolReintModeIncremental,
							Reason: control.PoolReintReasonSatisfied,
						},
						{
							Rank:   2,
							Mode:   control.PoolReintModeIncrPartialFull,
							Reason: control.PoolReintReasonSatisfied,
						},
						{
							Rank:   3,
							Mode:   control.PoolReintModeIncremental,
							Reason: control.PoolReintReasonSatisfied,
						},
						// Only some of the ranks joined: the others are
						// not given the mode of the request.
						{Rank: 4, Mode: control.PoolReintModeSkipped},
						// Mode not reported for ranks 5 and 6.
						{Rank: 5},
					},
					Rebuild: control.PoolReintRebuildScheduled,
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode                      
----   ----- ------ ------ ----                      
label1 5-6   OK     -      -                         
label1 1,3   OK     -      incremental               
label1 2     OK     -      incremental, partial full 
label1 4     OK     -      skipped                   

Pool label1: rebuild scheduled.
`,
		},
		"reintegrate; full with the reason": {
			resps: []*control.PoolRanksResp{
				{
					ID:      "label1",
					Results: []*control.PoolRankResult{{Rank: 1}, {Rank: 2}},
					RankInfo: []*control.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   control.PoolReintModeFull,
							Reason: control.PoolReintReasonNotTopWindow,
						},
						{
							Rank:   2,
							Mode:   control.PoolReintModeFull,
							Reason: control.PoolReintReasonNotTopWindow,
						},
					},
					Rebuild: control.PoolReintRebuildScheduled,
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode                                                    
----   ----- ------ ------ ----                                                    
label1 1-2   OK     -      full (not all members of the latest incremental window) 

Pool label1: rebuild scheduled.
`,
		},
		"reintegrate; debt, snapshots and a pool not enabled": {
			resps: []*control.PoolRanksResp{
				{
					ID: "label1",
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 2}, {Rank: 3},
					},
					RankInfo: []*control.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   control.PoolReintModeFull,
							Reason: control.PoolReintReasonOwesFull,
						},
						{
							Rank:   2,
							Mode:   control.PoolReintModeIncrPartialFull,
							Reason: control.PoolReintReasonContSnapshot,
						},
						{
							Rank:   3,
							Mode:   control.PoolReintModeFull,
							Reason: control.PoolReintReasonPoolNotEnabled,
						},
					},
					Rebuild: control.PoolReintRebuildScheduled,
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode                                                                                  
----   ----- ------ ------ ----                                                                                  
label1 3     OK     -      full (pool not enabled for incremental reintegration (created by an earlier version)) 
label1 1     OK     -      full (the targets owe a full reintegration)                                           
label1 2     OK     -      incremental, partial full (container with snapshots)                                  

Pool label1: rebuild scheduled.
`,
		},
		"reintegrate; mode and reason not known to this version": {
			resps: []*control.PoolRanksResp{
				{
					ID:      "label1",
					Results: []*control.PoolRankResult{{Rank: 1}, {Rank: 2}},
					RankInfo: []*control.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   control.PoolReintModeFull,
							Reason: 99,
						},
						{Rank: 2, Mode: 77},
					},
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode             
----   ----- ------ ------ ----             
label1 1     OK     -      full (reason 99) 
label1 2     OK     -      mode 77          

`,
		},
		"reintegrate; nothing done": {
			resps: []*control.PoolRanksResp{
				{
					ID:      "label1",
					Results: []*control.PoolRankResult{{Rank: 1}, {Rank: 2}},
					RankInfo: []*control.PoolReintRankInfo{
						{Rank: 1, Mode: control.PoolReintModeSkipped},
						{Rank: 2, Mode: control.PoolReintModeSkipped},
					},
					Rebuild: control.PoolReintRebuildNotScheduled,
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode    
----   ----- ------ ------ ----    
label1 1-2   OK     -      skipped 

Pool label1: nothing to reintegrate, the targets are up or up-in already.
`,
		},
		"reintegrate; not incremental and no rebuild": {
			resps: []*control.PoolRanksResp{
				{
					ID:      "label1",
					Results: []*control.PoolRankResult{{Rank: 1}},
					RankInfo: []*control.PoolReintRankInfo{
						{Rank: 1, Mode: control.PoolReintModeNotApplicable},
					},
					Rebuild: control.PoolReintRebuildNotScheduled,
				},
			},
			expOut: `
Pool   Ranks Result Reason Mode           
----   ----- ------ ------ ----           
label1 1     OK     -      not applicable 

`,
		},
		"reintegrate; a pool done and pools still being prepared": {
			resps: []*control.PoolRanksResp{
				{
					ID:      "label1",
					Results: []*control.PoolRankResult{{Rank: 1}, {Rank: 2}},
					RankInfo: []*control.PoolReintRankInfo{
						{
							Rank:   1,
							Mode:   control.PoolReintModeIncremental,
							Reason: control.PoolReintReasonSatisfied,
						},
						{
							Rank:   2,
							Mode:   control.PoolReintModeIncremental,
							Reason: control.PoolReintReasonSatisfied,
						},
					},
					Rebuild: control.PoolReintRebuildScheduled,
				},
				{
					// No rank named: it is still not a success.
					ID: "label2",
					Results: []*control.PoolRankResult{
						{Rank: 1, Errored: true, Msg: "preparing"},
						{Rank: 2, Errored: true, Msg: "preparing"},
					},
					Preparing: true,
				},
				{
					ID: "label3",
					Results: []*control.PoolRankResult{
						{Rank: 1, Errored: true, Msg: "preparing"},
						{Rank: 2, Errored: true, Msg: "preparing"},
					},
					Preparing:      true,
					PreparingRanks: []ranklist.Rank{2},
				},
				{
					ID: "label4",
					Results: []*control.PoolRankResult{
						{Rank: 1, Errored: true, Msg: "bad"},
					},
				},
			},
			expOut: `
Pool   Ranks Result    Reason    Mode        
----   ----- ------    ------    ----        
label1 1-2   OK        -         incremental 
label2 1-2   PREPARING preparing -           
label3 1-2   PREPARING preparing -           
label4 1     FAIL      bad       -           

Pool label1: rebuild scheduled.
Pool label2: reintegration is still being prepared. No pool map update was committed by this request. Data preparation may already be in progress. The pool cannot start it yet, it may be waiting for an earlier rebuild to be taken over. Run the same command again later.
Pool label3: reintegration is still being prepared. No pool map update was committed by this request. Data preparation may already be in progress. Rank 2 not ready yet. Run the same command again later.
`,
		},
		"reintegrate; still being prepared and nothing else reported": {
			resps: []*control.PoolRanksResp{
				{
					ID: "label1",
					Results: []*control.PoolRankResult{
						{Rank: 3, Errored: true, Msg: "preparing"},
					},
					Preparing: true,
				},
			},
			expOut: `
Pool   Ranks Result    Reason    
----   ----- ------    ------    
label1 3     PREPARING preparing 

Pool label1: reintegration is still being prepared. No pool map update was committed by this request. Data preparation may already be in progress. The pool cannot start it yet, it may be waiting for an earlier rebuild to be taken over. Run the same command again later.
`,
		},
		"multiple responses for the same pool": {
			resps: []*control.PoolRanksResp{
				{
					ID: test.MockUUID(1),
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 2},
					},
				},
				{
					ID: test.MockUUID(1),
					Results: []*control.PoolRankResult{
						{Rank: 0},
						{Rank: 1, Errored: true, Msg: "fail1"},
					},
				},
			},
			expErr: errors.New("multiple PoolRanksResps for the same pool"),
		},
		"multiple results for the same rank": {
			resps: []*control.PoolRanksResp{
				{
					ID: test.MockUUID(1),
					Results: []*control.PoolRankResult{
						{Rank: 1}, {Rank: 1},
					},
				},
			},
			expErr: errors.New("multiple PoolRankResults for rank 1"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			var out strings.Builder
			gotErr := PrintPoolRanksResps(&out, tc.resps...)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(strings.TrimLeft(tc.expOut, "\n"), out.String()); diff != "" {
				t.Fatalf("unexpected stdout (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestPretty_PrintPoolDiscardResp(t *testing.T) {
	hint := "Submission results describe this attempt, not completion; " +
		"use 'dmg pool query-discard' to inspect history and progress\n"
	writeErr := errors.New("write failed")
	for name, tc := range map[string]struct {
		resp     *control.PoolDiscardResp
		writeErr error
		expErr   error
		expOut   string
	}{
		"nil response": {
			expErr: errors.New("nil *control.PoolDiscardResp"),
		},
		"empty results": {
			resp:   &control.PoolDiscardResp{},
			expOut: hint,
		},
		"mixed outcomes": {
			resp: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 2, Outcome: control.PoolDiscardOutcomeAccepted},
				{Rank: 1, Outcome: control.PoolDiscardOutcomeReused},
				{Rank: 3, Outcome: control.PoolDiscardOutcomeRejected, Status: int32(daos.NoPermission)},
				{Rank: 4, Outcome: control.PoolDiscardOutcomeNotSent},
				{Rank: 5, Outcome: control.PoolDiscardOutcomeUnknown, Status: int32(daos.ProtocolError)},
				{Rank: 6, Outcome: 99},
			}},
			expOut: fmt.Sprintf("rank 2: accepted\n"+
				"rank 1: reused active manual discard\n"+
				"rank 3: rejected: %s\n"+
				"rank 4: not sent\n"+
				"rank 5: acceptance unknown: %s\n"+
				"rank 6: unknown outcome 99\n", daos.NoPermission, daos.ProtocolError) + hint,
		},
		"nil result preserves preceding output": {
			resp: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 1, Outcome: control.PoolDiscardOutcomeAccepted}, nil,
			}},
			expErr: errors.New("nil pool discard submission result"),
			expOut: "rank 1: accepted\n",
		},
		"rank write error": {
			resp: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 1, Outcome: control.PoolDiscardOutcomeAccepted},
			}},
			writeErr: writeErr,
			expErr:   writeErr,
		},
		"hint write error": {
			resp:     &control.PoolDiscardResp{},
			writeErr: writeErr,
			expErr:   writeErr,
		},
	} {
		t.Run(name, func(t *testing.T) {
			out := &test.MockWriter{WriteErr: tc.writeErr}
			test.CmpErr(t, tc.expErr, PrintPoolDiscardResp(out, tc.resp))
			if diff := cmp.Diff(tc.expOut, out.GetWritten()); diff != "" {
				t.Fatalf("unexpected stdout (-want, +got):\n%s", diff)
			}
		})
	}
}

func TestPretty_PrintPoolDiscardQueryResp(t *testing.T) {
	writeErr := errors.New("write failed")
	for name, tc := range map[string]struct {
		resp     *control.PoolDiscardQueryResp
		writeErr error
		expErr   error
		expOut   string
	}{
		"nil response": {
			expErr: errors.New("nil *control.PoolDiscardQueryResp"),
		},
		"empty states": {
			resp: &control.PoolDiscardQueryResp{},
		},
		"phases and sources": {
			resp: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, Phase: control.PoolDiscardNever},
				{Rank: 2, Phase: control.PoolDiscardDiscarding,
					Source: control.PoolDiscardSourceAutomatic, MapVersion: 8},
				{Rank: 3, Phase: control.PoolDiscardQuiescing, Source: control.PoolDiscardSourceManual},
				{Rank: 4, Phase: control.PoolDiscardDone, DoneAgeSec: 42,
					Source: control.PoolDiscardSourceManual, MapVersion: 7, Status: int32(daos.MiscError)},
				{Rank: 5, Phase: control.PoolDiscardFailed, Status: int32(daos.MiscError), DoneAgeSec: 999},
				{Rank: 6, Phase: 99, Source: 99},
			}},
			expOut: fmt.Sprintf("rank 1: no discard since engine start; "+
				"source unknown, map version unknown\n"+
				"rank 2: discarding; source automatic, local map version 8\n"+
				"rank 3: quiescing (waiting for NVMe GC); source manual, leader map version unknown\n"+
				"rank 4: done (42 sec ago); source manual, leader map version 7\n"+
				"rank 5: discard failed: %s; source unknown, map version unknown\n"+
				"rank 6: unknown phase 99; source unknown (99), map version unknown\n", daos.MiscError),
		},
		"query failure ignores discard metadata": {
			resp: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, QueryStatus: int32(daos.ProtocolError), Phase: control.PoolDiscardDone,
					DoneAgeSec: 999, Status: int32(daos.MiscError),
					Source: control.PoolDiscardSourceManual, MapVersion: 99},
				{Rank: 2, Phase: control.PoolDiscardFailed, Status: int32(daos.MiscError)},
			}},
			expOut: fmt.Sprintf("rank 1: query failed: %s; discard state unknown\n"+
				"rank 2: discard failed: %s; source unknown, map version unknown\n",
				daos.ProtocolError, daos.MiscError),
		},
		"nil state preserves preceding output": {
			resp: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, Phase: control.PoolDiscardNever}, nil,
			}},
			expErr: errors.New("nil pool discard query state"),
			expOut: "rank 1: no discard since engine start; source unknown, map version unknown\n",
		},
		"state write error": {
			resp: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, Phase: control.PoolDiscardNever},
			}},
			writeErr: writeErr,
			expErr:   writeErr,
		},
		"query failure write error": {
			resp: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, QueryStatus: int32(daos.ProtocolError)},
			}},
			writeErr: writeErr,
			expErr:   writeErr,
		},
	} {
		t.Run(name, func(t *testing.T) {
			out := &test.MockWriter{WriteErr: tc.writeErr}
			test.CmpErr(t, tc.expErr, PrintPoolDiscardQueryResp(out, tc.resp))
			if diff := cmp.Diff(tc.expOut, out.GetWritten()); diff != "" {
				t.Fatalf("unexpected stdout (-want, +got):\n%s", diff)
			}
		})
	}
}
