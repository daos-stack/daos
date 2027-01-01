//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"os/user"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/dustin/go-humanize"
	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/cmd/dmg/pretty"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/system"
)

func Test_Dmg_PoolTierRatioFlag(t *testing.T) {
	for name, tc := range map[string]struct {
		input     string
		expRatios []float64
		expString string
		expErr    error
	}{
		"empty": {
			expErr: errors.New("no tier ratio specified"),
		},
		"invalid": {
			input:  "ABCD",
			expErr: errors.New("invalid tier ratio \"ABCD\""),
		},
		"less than 100%": {
			input:  "10,80",
			expErr: errors.New("must add up to"),
		},
		"total more than 100%": {
			input:  "30,90",
			expErr: errors.New("must add up to"),
		},
		"non-numeric": {
			input:  "0.3,foo",
			expErr: errors.New("invalid"),
		},
		"negative adds up to 100": {
			input:  "-30,130",
			expErr: errors.New("0-100"),
		},
		"0,0": {
			input:  "0,0",
			expErr: errors.New("must add up to"),
		},
		"%,%": {
			input:  "%,%",
			expErr: errors.New("invalid"),
		},
		"defaults": {
			input:     "defaults",
			expRatios: defaultTierRatios,
			expString: func() string {
				rStrs := make([]string, len(defaultTierRatios))
				for i, ratio := range defaultTierRatios {
					rStrs[i] = pretty.PrintTierRatio(ratio)
				}
				return strings.Join(rStrs, ",")
			}(),
		},
		"0": {
			input:     "0",
			expRatios: []float64{0, 1},
			expString: "0.00%,100.00%",
		},
		"100": {
			input:     "100",
			expRatios: []float64{1},
			expString: "100.00%",
		},
		"single tier padded": {
			input:     "45.3",
			expRatios: []float64{0.453, 0.547},
			expString: "45.30%,54.70%",
		},
		"valid two tiers": {
			input:     "0.3,99.7",
			expRatios: []float64{0.003, 0.997},
			expString: "0.30%,99.70%",
		},
		"valid three tiers": {
			input:     "0.3,69.7,30.0",
			expRatios: []float64{0.003, 0.697, 0.3},
			expString: "0.30%,69.70%,30.00%",
		},
		"valid with %": {
			input:     "7 %,93%",
			expRatios: []float64{0.07, 0.93},
			expString: "7.00%,93.00%",
		},
	} {
		t.Run(name, func(t *testing.T) {
			var trf tierRatioFlag
			if tc.input != "defaults" {
				err := trf.UnmarshalFlag(tc.input)
				test.CmpErr(t, tc.expErr, err)
				if err != nil {
					return
				}
			}
			cmpOpts := []cmp.Option{
				cmpopts.EquateApprox(0.01, 0),
			}
			if diff := cmp.Diff(tc.expRatios, trf.Ratios(), cmpOpts...); diff != "" {
				t.Fatalf("unexpected tier ratio (-want, +got):\n%s\n", diff)
			}
			if diff := cmp.Diff(tc.expString, trf.String()); diff != "" {
				t.Fatalf("unexpected string (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func createACLFile(t *testing.T, dir string, acl *control.AccessControlList) string {
	t.Helper()

	return test.CreateTestFile(t, dir, control.FormatACLDefault(acl))
}

func TestDmg_PoolCommands(t *testing.T) {
	testSizeStr := "512GiB"
	testSize := 549755813888
	eUsr, err := user.Current()
	if err != nil {
		t.Fatal(err)
	}
	eGrp, err := user.LookupGroupId(eUsr.Gid)
	if err != nil {
		t.Fatal(err)
	}

	tmpDir, tmpCleanup := test.CreateTestDir(t)
	defer tmpCleanup()

	// Some tests need a valid ACL file
	testACL := &control.AccessControlList{
		Entries: []string{"A::OWNER@:rw", "A:G:GROUP@:rw"},
	}
	testACLFile := createACLFile(t, tmpDir, testACL)

	// An existing file with contents for tests that need to verify overwrite
	testExistingFile := createACLFile(t, tmpDir, testACL)

	// An existing file with write-only perms
	testWriteOnlyFile := createACLFile(t, tmpDir, testACL)
	err = os.Chmod(testWriteOnlyFile, 0222)
	if err != nil {
		t.Fatalf("Couldn't set file writable only")
	}

	testEmptyFile := test.CreateTestFile(t, tmpDir, "")

	// Subdirectory with no write perms
	testNoPermDir := filepath.Join(tmpDir, "badpermsdir")
	if err := os.Mkdir(testNoPermDir, 0444); err != nil {
		t.Fatal(err)
	}

	propWithVal := func(key, val string) *daos.PoolProperty {
		hdlr := daos.PoolProperties()[key]
		prop := hdlr.GetProperty(key)
		if val != "" {
			if err := prop.SetValue(val); err != nil {
				panic(err)
			}
		}
		return prop
	}

	setQueryMask := func(xfrm func(qm *daos.PoolQueryMask)) daos.PoolQueryMask {
		qm := daos.DefaultPoolQueryMask
		xfrm(&qm)
		return qm
	}

	runCmdTests(t, []cmdTest{
		{
			"Pool create with extra argument",
			fmt.Sprintf("pool create --size %s foo bar", testSizeStr),
			"",
			errors.New("unexpected"),
		},
		{
			"Create pool with label prop and argument",
			fmt.Sprintf("pool create --size %s --properties label:foo foo", testSizeStr),
			"",
			errors.New("can't set label property"),
		},
		{
			"Create pool with invalid label",
			fmt.Sprintf("pool create --size %s alfalfa!", testSizeStr),
			"",
			errors.New("invalid label"),
		},
		{
			"Create pool with label argument",
			fmt.Sprintf("pool create --size %s foo", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.06, 0.94},
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "foo"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with missing size",
			"pool create label",
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with missing label",
			fmt.Sprintf("pool create --size %s", testSizeStr),
			"",
			errors.New("required argument"),
		},
		{
			"Create pool with incompatible arguments (auto nvme-size)",
			fmt.Sprintf("pool create label --size %s --nvme-size %s", testSizeStr, testSizeStr),
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with incompatible arguments (auto scm-size)",
			fmt.Sprintf("pool create label --size %s --scm-size %s", testSizeStr, testSizeStr),
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with incompatible arguments (% size nranks)",
			"pool create label --size 100% --nranks 16",
			"",
			errors.New("--size=% may not be mixed with --nranks"),
		},
		{
			"Create pool with incompatible arguments (% size tier-ratio)",
			"pool create label --size 100% --tier-ratio 16",
			"",
			errors.New("--size=% may not be mixed with --tier-ratio"),
		},
		{
			"Create pool with invalid arguments (too small ratio)",
			"pool create label --size=0%",
			"",
			errors.New("Creating DAOS pool with invalid full size ratio"),
		},
		{
			"Create pool with invalid arguments (too big ratio)",
			"pool create label --size=101%",
			"",
			errors.New("Creating DAOS pool with invalid full size ratio"),
		},
		{
			"Create pool with incompatible rank arguments (auto)",
			fmt.Sprintf("pool create label --size %s --nranks 16 --ranks 1,2,3", testSizeStr),
			"",
			errors.New("may not be mixed"),
		},
		{
			"Create pool with incompatible arguments (auto with meta-size)",
			fmt.Sprintf("pool create label --size %s --meta-size 32G", testSizeStr),
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with incompatible arguments (scm-size with meta-size)",
			fmt.Sprintf("pool create label --scm-size %s --meta-size 32G", testSizeStr),
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with incompatible arguments (scm-size with data-size)",
			fmt.Sprintf("pool create label --scm-size %s --data-size 32G", testSizeStr),
			"",
			errPoolCreateIncompatOpts,
		},
		{
			"Create pool with too-large tier-ratio (auto)",
			fmt.Sprintf("pool create label --size %s --tier-ratio 200", testSizeStr),
			"",
			errors.New("0-100"),
		},
		{
			"Create pool with too-small tier-ratio (auto)",
			fmt.Sprintf("pool create label --size %s --tier-ratio 30,30", testSizeStr),
			"",
			errors.New("100"),
		},
		{
			"Create pool with single tier-ratio (auto)",
			fmt.Sprintf("pool create label --size %s --tier-ratio 10", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.1, 0.9},
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with fine-grained tier-ratios (auto)",
			fmt.Sprintf("pool create label --size %s --tier-ratio 3.23,96.77", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.0323, 0.9677},
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with really fine-grained tier-ratios (auto; rounded)",
			fmt.Sprintf("pool create label --size %s --tier-ratio 23.725738953,76.274261047", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.2373, 0.7626999999999999},
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with incompatible arguments (manual)",
			fmt.Sprintf("pool create label --scm-size %s --nranks 42", testSizeStr),
			"",
			errors.New("may not be mixed"),
		},
		{
			"Create pool with incompatible arguments (-s -t)",
			fmt.Sprintf("pool create label --scm-size %s --tier-ratio 6", testSizeStr),
			"",
			errors.New("may not be mixed"),
		},
		{
			"Create pool with incompatible arguments (-n without -s)",
			fmt.Sprintf("pool create label --nvme-size %s", testSizeStr),
			"",
			errors.New("cannot be set without --scm-size"),
		},
		{
			"Create pool with minimal arguments",
			fmt.Sprintf("pool create label --scm-size %s --nsvc 3", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					NumSvcReps: 3,
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					TierBytes:  []uint64{uint64(testSize), 0},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with manual memory file ratio; legacy syntax",
			fmt.Sprintf("pool create label --scm-size %s --mem-ratio 0.25",
				testSizeStr),
			"",
			errors.New("may not be mixed"),
		},
		{
			"Create pool with default memory file ratio; MD-on-SSD syntax",
			fmt.Sprintf("pool create label --meta-size %s --data-size 1024G",
				testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{
						uint64(testSize),
						1024 * humanize.GByte,
					},
					MemRatio: 1,
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with manual memory file ratio; MD-on-SSD syntax; single value",
			fmt.Sprintf("pool create label --meta-size %s --data-size 1024G --mem-ratio 25.5",
				testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{
						uint64(testSize),
						1024 * humanize.GByte,
					},
					MemRatio: 0.255,
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with manual memory file ratio; MD-on-SSD syntax; both tiers",
			fmt.Sprintf("pool create label --meta-size %s --data-size 1024G --mem-ratio 25.5,74.5",
				testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{
						uint64(testSize),
						1024 * humanize.GByte,
					},
					MemRatio: 0.255,
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with manual memory file ratio; MD-on-SSD syntax; three tiers",
			fmt.Sprintf("pool create label --meta-size %s --data-size 1024G --mem-ratio 25.5,25.5,49",
				testSizeStr),
			"",
			errors.New("unexpected mem-ratio"),
		},
		{
			"Create pool with manual memory file ratio; MD-on-SSD syntax; 100% tier",
			fmt.Sprintf("pool create label --meta-size %s --data-size 1024G --mem-ratio 100",
				testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{
						uint64(testSize),
						1024 * humanize.GByte,
					},
					MemRatio: 1,
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with manual ranks",
			fmt.Sprintf("pool create label --size %s --ranks 1,2", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{1, 2},
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.06, 0.94},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with auto storage parameters",
			fmt.Sprintf("pool create label --size %s --tier-ratio 2,98 --nranks 8", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					TotalBytes: uint64(testSize),
					TierRatio:  []float64{0.02, 0.98},
					NumRanks:   8,
					User:       eUsr.Username + "@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with user and group domains",
			fmt.Sprintf("pool create label --scm-size %s --nsvc 3 --user foo@home --group bar@home", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					NumSvcReps: 3,
					User:       "foo@home",
					UserGroup:  "bar@home",
					Ranks:      []ranklist.Rank{},
					TierBytes:  []uint64{uint64(testSize), 0},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with user but no group",
			fmt.Sprintf("pool create label --scm-size %s --nsvc 3 --user foo", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					NumSvcReps: 3,
					User:       "foo@",
					UserGroup:  eGrp.Name + "@",
					Ranks:      []ranklist.Rank{},
					TierBytes:  []uint64{uint64(testSize), 0},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with group but no user",
			fmt.Sprintf("pool create label --scm-size %s --nsvc 3 --group foo", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					NumSvcReps: 3,
					User:       eUsr.Username + "@",
					UserGroup:  "foo@",
					Ranks:      []ranklist.Rank{},
					TierBytes:  []uint64{uint64(testSize), 0},
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with invalid ACL file",
			fmt.Sprintf("pool create label --scm-size %s --acl-file /not/a/real/file", testSizeStr),
			"",
			dmgTestErr("opening ACL file: open /not/a/real/file: no such file or directory"),
		},
		{
			"Create pool with empty ACL file",
			fmt.Sprintf("pool create label --scm-size %s --acl-file %s", testSizeStr, testEmptyFile),
			"",
			dmgTestErr(fmt.Sprintf("ACL file '%s' contains no entries", testEmptyFile)),
		},
		{
			"Create pool with scrubbing",
			fmt.Sprintf("pool create label --scm-size %s --properties=scrub:timed,scrub_freq:1", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
						propWithVal("scrub", "timed"),
						propWithVal("scrub_freq", "1"),
					},
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{uint64(testSize), 0},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with properties specified separately",
			fmt.Sprintf("pool create label --scm-size %s --properties scrub:timed --properties scrub_freq:1", testSizeStr),
			strings.Join([]string{
				printRequest(t, &control.PoolCreateReq{
					Properties: []*daos.PoolProperty{
						propWithVal("label", "label"),
						propWithVal("scrub", "timed"),
						propWithVal("scrub_freq", "1"),
					},
					User:      eUsr.Username + "@",
					UserGroup: eGrp.Name + "@",
					Ranks:     []ranklist.Rank{},
					TierBytes: []uint64{uint64(testSize), 0},
				}),
			}, " "),
			nil,
		},
		{
			"Create pool with duplicate properties specified separately",
			fmt.Sprintf("pool create label --scm-size %s --properties scrub:timed --properties scrub:timed,scrub_freq:1", testSizeStr),
			"",
			errors.New("more than once"),
		},
		// Exclude testing with multiple ranks is verified at the control API layer.
		{
			"Exclude a target with single target idx",
			"pool exclude 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1},
					Force:     false,
				}),
			}, " "),
			nil,
		},
		{
			"Exclude a target with multiple idx",
			"pool exclude -f 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1,2,3",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1, 2, 3},
					Force:     true,
				}),
			}, " "),
			nil,
		},
		{
			"Exclude a target with no idx given",
			"pool exclude -f 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
					Force:     true,
				}),
			}, " "),
			nil,
		},
		// Drain testing with multiple ranks is verified at the control API layer.
		{
			"Drain a target with single target idx",
			"pool drain 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1},
				}),
			}, " "),
			nil,
		},
		{
			"Drain a target with multiple idx",
			"pool drain 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1,2,3",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1, 2, 3},
				}),
			}, " "),
			nil,
		},
		{
			"Drain a target with no idx given",
			"pool drain 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
			}, " "),
			nil,
		},
		/* TODO: Tests need to be fixed after pull pool info */
		{
			"Extend pool with missing arguments",
			"pool extend",
			"",
			errMissingFlag,
		},
		{
			"Extend a pool with a single rank",
			fmt.Sprintf("pool extend 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks=1"),
			strings.Join([]string{
				printRequest(t, &control.PoolExtendReq{
					ID:    "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks: []ranklist.Rank{1},
				}),
			}, " "),
			nil,
		},
		{
			"Extend a pool with multiple ranks",
			fmt.Sprintf("pool extend 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks=1,2,3"),
			strings.Join([]string{
				printRequest(t, &control.PoolExtendReq{
					ID:    "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks: []ranklist.Rank{1, 2, 3},
				}),
			}, " "),
			nil,
		},
		// Reintegrate testing with multiple ranks is verified at the control API layer.
		{
			"Reintegrate a target with single target idx",
			"pool reintegrate 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1},
				}),
			}, " "),
			nil,
		},
		{
			"Reintegrate a target with multiple idx",
			"pool reintegrate 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --target-idx 1,2,3",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{1, 2, 3},
				}),
			}, " "),
			nil,
		},
		{
			"Reintegrate multiple ranks with multiple idx in a single request",
			"pool reintegrate 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0,1 --target-idx 1,2",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0, 1},
					TargetIdx: []uint32{1, 2},
				}),
			}, " "),
			nil,
		},
		{
			"Reintegrate a target with no idx given",
			"pool reintegrate 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
			}, " "),
			nil,
		},
		{
			"Exclude with --wait issues a follow-up pool query",
			"pool exclude 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --wait",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
				printRequest(t, &control.PoolQueryReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Exclude with --wait=TIMEOUT issues a follow-up pool query",
			"pool exclude 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --wait=30m",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
				printRequest(t, &control.PoolQueryReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Exclude with invalid --wait timeout",
			"pool exclude 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --wait=soon",
			"",
			errors.New("invalid wait timeout"),
		},
		{
			"Drain with --wait issues a follow-up pool query",
			"pool drain 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --wait",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
				printRequest(t, &control.PoolQueryReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Extend with --wait issues a follow-up pool query",
			"pool extend 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks=1 --wait",
			strings.Join([]string{
				printRequest(t, &control.PoolExtendReq{
					ID:    "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks: []ranklist.Rank{1},
				}),
				printRequest(t, &control.PoolQueryReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Reintegrate with --wait issues a follow-up pool query",
			"pool reintegrate 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0 --wait",
			strings.Join([]string{
				printRequest(t, &control.PoolRanksReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:     []ranklist.Rank{0},
					TargetIdx: []uint32{},
				}),
				printRequest(t, &control.PoolQueryReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Discard ranks with default quiesce",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0,2",
			strings.Join([]string{
				printRequest(t, &control.PoolDiscardReq{
					ID:         "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:      []ranklist.Rank{0, 2},
					QuiesceSec: 180,
				}),
			}, " "),
			nil,
		},
		{
			"Discard ranks with no quiesce",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --quiesce-sec 0",
			strings.Join([]string{
				printRequest(t, &control.PoolDiscardReq{
					ID:         "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:      []ranklist.Rank{1},
					QuiesceSec: 0,
				}),
			}, " "),
			nil,
		},
		{
			"Discard ranks with maximum quiesce",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --quiesce-sec 1800",
			strings.Join([]string{
				printRequest(t, &control.PoolDiscardReq{
					ID:         "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks:      []ranklist.Rank{1},
					QuiesceSec: daos.PoolDiscardMaxQuiesceSec,
				}),
			}, " "),
			nil,
		},
		{
			"Discard rejects excessive quiesce",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --quiesce-sec 1801",
			"",
			errors.New("quiesce-sec must not exceed 1800"),
		},
		{
			"Discard rejects target idx",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --target-idx 1,2",
			"",
			errors.New("unknown flag `target-idx'"),
		},
		{
			"Discard rejects --wait",
			"pool discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --wait",
			"",
			errors.New("unknown flag `wait'"),
		},
		{
			"Query the discard progress of ranks",
			"pool query-discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 0,1",
			strings.Join([]string{
				printRequest(t, &control.PoolDiscardQueryReq{
					ID:    "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Ranks: []ranklist.Rank{0, 1},
				}),
			}, " "),
			nil,
		},
		{
			"Query-discard rejects --wait",
			"pool query-discard 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --ranks 1 --wait",
			"",
			errors.New("unknown flag `wait'"),
		},
		{
			"Destroy pool with force",
			"pool destroy 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --force",
			strings.Join([]string{
				printRequest(t, &control.PoolDestroyReq{
					ID:    "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Force: true,
				}),
			}, " "),
			nil,
		},
		{
			"Destroy pool with recursive",
			"pool destroy 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --recursive",
			strings.Join([]string{
				printRequest(t, &control.PoolDestroyReq{
					ID:        "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Recursive: true,
				}),
			}, " "),
			nil,
		},
		{
			"Evict pool",
			"pool evict 031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
			strings.Join([]string{
				printRequest(t, &control.PoolEvictReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"List pools",
			"pool list",
			strings.Join([]string{
				printRequest(t, &control.ListPoolsReq{}),
			}, " "),
			nil,
		},
		{
			"List pools with verbose flag",
			"pool list --verbose",
			strings.Join([]string{
				printRequest(t, &control.ListPoolsReq{}),
			}, " "),
			nil,
		},
		{
			"Set pool properties",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb label:foo,space_rb:42",
			strings.Join([]string{
				printRequest(t, &control.PoolSetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("label", "foo"),
						propWithVal("space_rb", "42"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Set pool properties with semi-colon separated self_heal value",
			`pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb self_heal:exclude;rebuild,space_rb:42`,
			strings.Join([]string{
				printRequest(t, &control.PoolSetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", "exclude;rebuild"),
						propWithVal("space_rb", "42"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Set pool properties with self_heal value 'none'",
			`pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb self_heal:none,space_rb:42`,
			strings.Join([]string{
				printRequest(t, &control.PoolSetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", "none"),
						propWithVal("space_rb", "42"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Set pool properties with pool flag",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb label:foo,space_rb:42",
			strings.Join([]string{
				printRequest(t, &control.PoolSetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("label", "foo"),
						propWithVal("space_rb", "42"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Set pool rd_fac property",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb rd_fac:1",
			strings.Join([]string{
				printRequest(t, &control.PoolSetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("rd_fac", "1"),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Set pool property invalid property",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb whoops:foo",
			"",
			errors.New("not a settable property"),
		},
		{
			"Set pool property missing value",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb label:",
			"",
			errors.New("invalid property"),
		},
		{
			"Set pool property bad value",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb reclaim:all",
			"",
			errors.New("invalid value"),
		},
		{
			"Set pool perf_domain property is not allowed",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb perf_domain:root",
			"",
			errors.New("can't set perf_domain on existing pool."),
		},
		{
			"Set pool ec_pda property is not allowed",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb ec_pda:1",
			"",
			errors.New("can't set EC performance domain affinity on existing pool."),
		},
		{
			"Set pool rp_pda property is not allowed",
			"pool set-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb rp_pda:1",
			"",
			errors.New("can't set RP performance domain affinity on existing pool"),
		},
		{
			"Get pool property",
			"pool get-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb label",
			strings.Join([]string{
				printRequest(t, &control.PoolGetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("label", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Get pool properties",
			"pool get-prop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb label,self_heal",
			strings.Join([]string{
				printRequest(t, &control.PoolGetPropReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					Properties: []*daos.PoolProperty{
						propWithVal("label", ""),
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Get pool ACL",
			"pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Get pool ACL with verbose flag",
			"pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --verbose",
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Get pool ACL with output to bad file",
			"pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile /foo/bar/acl.txt",
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			errors.New("open /foo/bar/acl.txt: no such file or directory"),
		},
		{
			"Get pool ACL with output to existing file",
			fmt.Sprintf("pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile %s", testExistingFile),
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			errors.New(fmt.Sprintf("file already exists: %s", testExistingFile)),
		},
		{
			"Get pool ACL with output to existing file with write-only perms",
			fmt.Sprintf("pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile %s", testWriteOnlyFile),
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			errors.New(fmt.Sprintf("file already exists: %s", testWriteOnlyFile)),
		},
		{
			"Get pool ACL with output to existing file with force",
			fmt.Sprintf("pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile %s --force", testExistingFile),
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Get pool ACL with output to directory with no write perms",
			fmt.Sprintf("pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile %s", filepath.Join(testNoPermDir, "out.txt")),
			strings.Join([]string{
				printRequest(t, &control.PoolGetACLReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			errors.New(fmt.Sprintf("open %s: permission denied", filepath.Join(testNoPermDir, "out.txt"))),
		},
		{
			"Overwrite pool ACL with invalid ACL file",
			"pool overwrite-acl 12345678-1234-1234-1234-1234567890ab --acl-file /not/a/real/file",
			"",
			dmgTestErr("opening ACL file: open /not/a/real/file: no such file or directory"),
		},
		{
			"Overwrite pool ACL with empty ACL file",
			fmt.Sprintf("pool overwrite-acl 12345678-1234-1234-1234-1234567890ab --acl-file %s", testEmptyFile),
			"",
			dmgTestErr(fmt.Sprintf("ACL file '%s' contains no entries", testEmptyFile)),
		},
		{
			"Overwrite pool ACL",
			fmt.Sprintf("pool overwrite-acl 12345678-1234-1234-1234-1234567890ab --acl-file %s", testACLFile),
			strings.Join([]string{
				printRequest(t, &control.PoolOverwriteACLReq{
					ID:  "12345678-1234-1234-1234-1234567890ab",
					ACL: testACL,
				}),
			}, " "),
			nil,
		},
		{
			"Update pool ACL with invalid ACL file",
			"pool update-acl 12345678-1234-1234-1234-1234567890ab --acl-file /not/a/real/file",
			"",
			dmgTestErr("opening ACL file: open /not/a/real/file: no such file or directory"),
		},
		{
			"Update pool ACL with empty ACL file",
			fmt.Sprintf("pool update-acl 12345678-1234-1234-1234-1234567890ab --acl-file %s", testEmptyFile),
			"",
			dmgTestErr(fmt.Sprintf("ACL file '%s' contains no entries", testEmptyFile)),
		},
		{
			"Update pool ACL without file or entry",
			"pool update-acl 12345678-1234-1234-1234-1234567890ab",
			"",
			dmgTestErr("either ACL file or entry parameter is required"),
		},
		{
			"Update pool ACL with both file and entry",
			fmt.Sprintf("pool update-acl 12345678-1234-1234-1234-1234567890ab --acl-file %s --entry A::user@:rw", testACLFile),
			"",
			dmgTestErr("either ACL file or entry parameter is required"),
		},
		{
			"Update pool ACL with ACL file",
			fmt.Sprintf("pool update-acl 12345678-1234-1234-1234-1234567890ab --acl-file %s", testACLFile),
			strings.Join([]string{
				printRequest(t, &control.PoolUpdateACLReq{
					ID:  "12345678-1234-1234-1234-1234567890ab",
					ACL: testACL,
				}),
			}, " "),
			nil,
		},
		{
			"Update pool ACL with entry",
			"pool update-acl 12345678-1234-1234-1234-1234567890ab --entry A::user@:rw",
			strings.Join([]string{
				printRequest(t, &control.PoolUpdateACLReq{
					ID:  "12345678-1234-1234-1234-1234567890ab",
					ACL: &control.AccessControlList{Entries: []string{"A::user@:rw"}},
				}),
			}, " "),
			nil,
		},
		{
			"Delete pool ACL without principal flag",
			"pool delete-acl 12345678-1234-1234-1234-1234567890ab",
			"",
			dmgTestErr("the required flag `-p, --principal' was not specified"),
		},
		{
			"Delete pool ACL",
			"pool delete-acl 12345678-1234-1234-1234-1234567890ab --principal OWNER@",
			strings.Join([]string{
				printRequest(t, &control.PoolDeleteACLReq{
					ID:        "12345678-1234-1234-1234-1234567890ab",
					Principal: "OWNER@",
				}),
			}, " "),
			nil,
		},
		{
			"Query pool targets no arguments",
			"pool query-targets mypool",
			"",
			errMissingFlag,
		},
		{
			"Query pool targets no rank argument",
			"pool query-targets mypool --target-idx=1",
			"",
			errMissingFlag,
		},
		{
			"Query pool targets specific indices",
			"pool query-targets mypool --rank=1 --target-idx=1,3",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryTargetReq{
					ID:      "mypool",
					Rank:    1,
					Targets: []uint32{1, 3},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool targets all indices; pool query fails",
			"pool query-targets mypool --rank=1",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID:        "mypool",
					QueryMask: daos.DefaultPoolQueryMask,
				}),
			}, " "),
			errors.New("pool query"),
		},
		{
			"Query pool with UUID",
			"pool query 12345678-1234-1234-1234-1234567890ab",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "12345678-1234-1234-1234-1234567890ab",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						qm.SetOptions(daos.PoolQueryOptionSelfHealPolicy)
					}),
				}),
				printRequest(t, &control.PoolGetPropReq{
					ID: test.MockUUID(0),
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool with UUID and enabled ranks",
			"pool query --show-enabled 12345678-1234-1234-1234-1234567890ab",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "12345678-1234-1234-1234-1234567890ab",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						qm.SetOptions(daos.PoolQueryOptionEnabledEngines)
						qm.SetOptions(daos.PoolQueryOptionSelfHealPolicy)
					}),
				}),
				printRequest(t, &control.PoolGetPropReq{
					ID: test.MockUUID(0),
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool with UUID and enabled ranks",
			"pool query -e 12345678-1234-1234-1234-1234567890ab",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "12345678-1234-1234-1234-1234567890ab",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						qm.SetOptions(daos.PoolQueryOptionEnabledEngines)
						qm.SetOptions(daos.PoolQueryOptionSelfHealPolicy)
					}),
				}),
				printRequest(t, &control.PoolGetPropReq{
					ID: test.MockUUID(0),
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool for health only",
			"pool query --health-only 12345678-1234-1234-1234-1234567890ab",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "12345678-1234-1234-1234-1234567890ab",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						*qm = daos.HealthOnlyPoolQueryMask
						qm.SetOptions(daos.PoolQueryOptionSelfHealPolicy)
					}),
				}),
				printRequest(t, &control.PoolGetPropReq{
					ID: test.MockUUID(0),
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool for health only; skip self_heal fetch",
			"pool query --health-only 12345678-1234-1234-1234-1234567890ab --no-self-heal-check",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "12345678-1234-1234-1234-1234567890ab",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						*qm = daos.HealthOnlyPoolQueryMask
					}),
				}),
			}, " "),
			nil,
		},
		{
			"Query pool with Label",
			"pool query test_label",
			strings.Join([]string{
				printRequest(t, &control.PoolQueryReq{
					ID: "test_label",
					QueryMask: setQueryMask(func(qm *daos.PoolQueryMask) {
						qm.SetOptions(daos.PoolQueryOptionSelfHealPolicy)
					}),
				}),
				printRequest(t, &control.PoolGetPropReq{
					ID: test.MockUUID(0),
					Properties: []*daos.PoolProperty{
						propWithVal("self_heal", ""),
					},
				}),
			}, " "),
			nil,
		},
		{
			"Query pool with empty ID",
			"pool query \"\"",
			"",
			errors.New("invalid label"),
		},
		{
			"Upgrade pool with pool ID",
			"pool upgrade 031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
			strings.Join([]string{
				printRequest(t, &control.PoolUpgradeReq{
					ID: "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
				}),
			}, " "),
			nil,
		},
		{
			"Interactive rebuild with no operation specified",
			"pool rebuild",
			"",
			errors.New("specify one command"),
		},
		{
			"Interactive rebuild with no operation specified but label",
			"pool rebuild test_label",
			"",
			errors.New("specify one command"),
		},
		{
			"Start interactive rebuild on pool with no ID or label",
			"pool rebuild start",
			"",
			errors.New("not provided"),
		},
		{
			"Start interactive rebuild on pool with empty ID or label",
			"pool rebuild start \"\"",
			"",
			errors.New("invalid label"),
		},
		{
			"Start interactive rebuild on pool with ID",
			"pool rebuild start 031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
			strings.Join([]string{
				printRequest(t, &control.PoolRebuildManageReq{
					ID:     "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					OpCode: control.PoolRebuildOpCodeStart,
				}),
			}, " "),
			nil,
		},
		{
			"Start interactive rebuild on pool with label",
			"pool rebuild start test_label",
			strings.Join([]string{
				printRequest(t, &control.PoolRebuildManageReq{
					ID:     "test_label",
					OpCode: control.PoolRebuildOpCodeStart,
				}),
			}, " "),
			nil,
		},
		{
			"Stop interactive rebuild on pool with no ID or label",
			"pool rebuild stop",
			"",
			errors.New("not provided"),
		},
		{
			"Stop interactive rebuild on pool with empty ID or label",
			"pool rebuild stop \"\"",
			"",
			errors.New("invalid label"),
		},
		{
			"Stop interactive rebuild on pool with ID",
			"pool rebuild stop 031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
			strings.Join([]string{
				printRequest(t, &control.PoolRebuildManageReq{
					ID:     "031bcaf8-f0f5-42ef-b3c5-ee048676dceb",
					OpCode: control.PoolRebuildOpCodeStop,
				}),
			}, " "),
			nil,
		},
		{
			"Stop interactive rebuild on pool with label",
			"pool rebuild stop test_label",
			strings.Join([]string{
				printRequest(t, &control.PoolRebuildManageReq{
					ID:     "test_label",
					OpCode: control.PoolRebuildOpCodeStop,
				}),
			}, " "),
			nil,
		},
		{
			"Nonexistent subcommand",
			"pool quack",
			"",
			errors.New("Unknown command"),
		},
	})
}

func TestDmg_PoolDiscardCmd_Results(t *testing.T) {
	for name, tc := range map[string]struct {
		results  []*mgmtpb.PoolDiscardResp_RankResult
		expected *control.PoolDiscardResp
		expErr   error
		lines    []string
	}{
		"partial rejection": {
			results: []*mgmtpb.PoolDiscardResp_RankResult{
				{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
				{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_REJECTED, Status: int32(daos.MiscError)},
			},
			expected: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 1, Outcome: control.PoolDiscardOutcomeAccepted},
				{Rank: 2, Outcome: control.PoolDiscardOutcomeRejected, Status: int32(daos.MiscError)},
			}},
			expErr: errors.New("pool discard acceptance not confirmed on rank(s) 2"),
			lines: []string{
				"rank 1: accepted",
				fmt.Sprintf("rank 2: rejected: %s", daos.MiscError),
			},
		},
		"invalid outcome": {
			results: []*mgmtpb.PoolDiscardResp_RankResult{
				{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
				{Rank: 2, Outcome: 99},
			},
			expected: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 1, Outcome: control.PoolDiscardOutcomeAccepted},
				{Rank: 2, Outcome: control.PoolDiscardOutcomeUnknown, Status: int32(daos.ProtocolError)},
			}},
			expErr: errors.New("invalid discard outcome 99 for rank 2"),
			lines: []string{
				"rank 1: accepted",
				fmt.Sprintf("rank 2: acceptance unknown: %s", daos.ProtocolError),
			},
		},
		"extra result": {
			results: []*mgmtpb.PoolDiscardResp_RankResult{
				{Rank: 2, Outcome: mgmtpb.PoolDiscardResp_RankResult_REUSED},
				{Rank: 1, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
				{Rank: 99, Outcome: mgmtpb.PoolDiscardResp_RankResult_ACCEPTED},
			},
			expected: &control.PoolDiscardResp{Results: []*control.PoolDiscardRankResult{
				{Rank: 1, Outcome: control.PoolDiscardOutcomeAccepted},
				{Rank: 2, Outcome: control.PoolDiscardOutcomeReused},
			}},
			expErr: errors.New("expected 2 discard results, got 3"),
			lines: []string{
				"rank 1: accepted",
				"rank 2: reused active manual discard",
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			for name, jsonOutput := range map[string]bool{"text": false, "JSON": true} {
				t.Run(name, func(t *testing.T) {
					log, buf := logging.NewTestCommandLineLogger()
					log.WithLogLevel(logging.LogLevelInfo)
					defer test.ShowBufferOnFailure(t, buf)
					cmd := new(poolDiscardCmd)
					cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
						UnaryResponse: control.MockMSResponse("host1", nil, &mgmtpb.PoolDiscardResp{
							Results: tc.results,
						}),
					}))
					cmd.SetLog(log)
					if err := cmd.Args.Pool.UnmarshalFlag(test.MockUUID()); err != nil {
						t.Fatal(err)
					}
					if err := cmd.RankList.UnmarshalFlag("1-2"); err != nil {
						t.Fatal(err)
					}
					var out bytes.Buffer
					if jsonOutput {
						cmd.EnableJSONOutput(&out, nil)
					}
					test.CmpErr(t, tc.expErr, cmd.Execute(nil))
					if !jsonOutput {
						for _, line := range tc.lines {
							if strings.Count(buf.String(), line) != 1 {
								t.Fatalf("missing or duplicated discard result %q in %q", line, buf.String())
							}
						}
						if strings.Contains(buf.String(), "rank 99:") {
							t.Fatalf("unexpected rank in discard output: %q", buf.String())
						}
						return
					}
					var got struct {
						Response *control.PoolDiscardResp `json:"response"`
						Error    *string                  `json:"error"`
						Status   int                      `json:"status"`
					}
					if err := json.Unmarshal(out.Bytes(), &got); err != nil {
						t.Fatal(err)
					}
					if diff := cmp.Diff(tc.expected, got.Response); diff != "" {
						t.Fatalf("unexpected JSON response (-want, +got):\n%s", diff)
					}
					var wire struct {
						Response struct {
							Results []struct {
								Outcome string `json:"outcome"`
							} `json:"results"`
						} `json:"response"`
					}
					if err := json.Unmarshal(out.Bytes(), &wire); err != nil {
						t.Fatalf("discard JSON must contain string outcomes: %s", err)
					}
					for i, result := range wire.Response.Results {
						if want := tc.expected.Results[i].Outcome.String(); result.Outcome != want {
							t.Fatalf("expected outcome %q, got %q", want, result.Outcome)
						}
					}
					if got.Error == nil || !strings.Contains(*got.Error, tc.expErr.Error()) || got.Status == 0 {
						t.Fatalf("submission lost error/status: %+v", got)
					}
				})
			}
		})
	}
}

func TestDmg_PoolQueryDiscardCmd_InvalidStates(t *testing.T) {
	for name, tc := range map[string]struct {
		states   []*mgmtpb.PoolDiscardQueryResp_RankState
		expected *control.PoolDiscardQueryResp
		expErr   error
		lines    []string
	}{
		"duplicate state": {
			states: []*mgmtpb.PoolDiscardQueryResp_RankState{
				{
					Rank: 2, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 999,
					Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 99,
				},
				{Rank: 2, Phase: mgmtpb.PoolDiscardQueryResp_RankState_QUIESCING},
				{
					Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42,
					Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 7,
				},
			},
			expected: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, Phase: control.PoolDiscardDone, DoneAgeSec: 42,
					Source: control.PoolDiscardSourceManual, MapVersion: 7},
				{Rank: 2, QueryStatus: int32(daos.ProtocolError)},
				{Rank: 3, QueryStatus: int32(daos.ProtocolError)},
			}},
			expErr: errors.New("duplicate discard query state for rank 2"),
			lines: []string{
				"rank 1: done (42 sec ago); source manual, leader map version 7",
				fmt.Sprintf("rank 2: query failed: %s; discard state unknown", daos.ProtocolError),
				fmt.Sprintf("rank 3: query failed: %s; discard state unknown", daos.ProtocolError),
			},
		},
		"extra state": {
			states: []*mgmtpb.PoolDiscardQueryResp_RankState{
				{Rank: 2, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING},
				{Rank: 3, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING},
				{
					Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42,
					Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 7,
				},
				{
					Rank: 99, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 999,
					Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 99,
				},
			},
			expected: &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
				{Rank: 1, Phase: control.PoolDiscardDone, DoneAgeSec: 42,
					Source: control.PoolDiscardSourceManual, MapVersion: 7},
				{Rank: 2, Phase: control.PoolDiscardDiscarding},
				{Rank: 3, Phase: control.PoolDiscardDiscarding},
			}},
			expErr: errors.New("expected 3 discard query states, got 4"),
			lines: []string{
				"rank 1: done (42 sec ago); source manual, leader map version 7",
				"rank 2: discarding; source unknown, map version unknown",
				"rank 3: discarding; source unknown, map version unknown",
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			for name, jsonOutput := range map[string]bool{"text": false, "JSON": true} {
				t.Run(name, func(t *testing.T) {
					log, buf := logging.NewTestCommandLineLogger()
					log.WithLogLevel(logging.LogLevelInfo)
					defer test.ShowBufferOnFailure(t, buf)
					cmd := new(poolQueryDiscardCmd)
					cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
						UnaryResponse: control.MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
							States: tc.states,
						}),
					}))
					cmd.SetLog(log)
					if err := cmd.Args.Pool.UnmarshalFlag(test.MockUUID()); err != nil {
						t.Fatal(err)
					}
					if err := cmd.RankList.UnmarshalFlag("1-3"); err != nil {
						t.Fatal(err)
					}
					var out bytes.Buffer
					if jsonOutput {
						cmd.EnableJSONOutput(&out, nil)
					}
					test.CmpErr(t, tc.expErr, cmd.Execute(nil))
					if !jsonOutput {
						for _, line := range tc.lines {
							if strings.Count(buf.String(), line) != 1 {
								t.Fatalf("missing or duplicated query result %q in %q", line, buf.String())
							}
						}
						for _, stale := range []string{"999", "version 99", "no discard since engine start", "quiescing", "rank 99:"} {
							if strings.Contains(buf.String(), stale) {
								t.Fatalf("invalid query state interpreted metadata %q in %q", stale, buf.String())
							}
						}
						return
					}
					var got struct {
						Response *control.PoolDiscardQueryResp `json:"response"`
						Error    *string                       `json:"error"`
						Status   int                           `json:"status"`
					}
					if err := json.Unmarshal(out.Bytes(), &got); err != nil {
						t.Fatal(err)
					}
					if diff := cmp.Diff(tc.expected, got.Response); diff != "" {
						t.Fatalf("unexpected JSON response (-want, +got):\n%s", diff)
					}
					if got.Error == nil || !strings.Contains(*got.Error, tc.expErr.Error()) || got.Status == 0 {
						t.Fatalf("invalid query lost error/status: %+v", got)
					}
				})
			}
		})
	}
}

func TestDmg_PoolQueryDiscardCmd_QueryStatus(t *testing.T) {
	for name, queryStatus := range map[string]int32{"query failure": int32(daos.MiscError), "retrieved phases": 0} {
		t.Run(name, func(t *testing.T) {
			for name, jsonOutput := range map[string]bool{"text": false, "JSON": true} {
				t.Run(name, func(t *testing.T) {
					log, buf := logging.NewTestCommandLineLogger()
					log.WithLogLevel(logging.LogLevelInfo)
					defer test.ShowBufferOnFailure(t, buf)
					pbResp := &mgmtpb.PoolDiscardQueryResp{States: []*mgmtpb.PoolDiscardQueryResp_RankState{
						{
							Rank: 1, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DONE, DoneAgeSec: 42,
							Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 7,
						},
						{
							Rank: 2, QueryStatus: queryStatus,
							Phase: mgmtpb.PoolDiscardQueryResp_RankState_FAILED, Status: int32(daos.MiscError),
							DoneAgeSec: 999, Source: mgmtpb.PoolDiscardQueryResp_RankState_MANUAL, MapVersion: 99,
						},
						{Rank: 3, Phase: mgmtpb.PoolDiscardQueryResp_RankState_NEVER},
						{Rank: 4, Phase: mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING,
							Source: mgmtpb.PoolDiscardQueryResp_RankState_AUTOMATIC, MapVersion: 8},
						{Rank: 5, Phase: mgmtpb.PoolDiscardQueryResp_RankState_QUIESCING},
					}}
					cmd := new(poolQueryDiscardCmd)
					cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
						UnaryResponse: control.MockMSResponse("host1", nil, pbResp),
					}))
					cmd.SetLog(log)
					if err := cmd.Args.Pool.UnmarshalFlag(test.MockUUID()); err != nil {
						t.Fatal(err)
					}
					if err := cmd.RankList.UnmarshalFlag("1-5"); err != nil {
						t.Fatal(err)
					}
					var out bytes.Buffer
					if jsonOutput {
						cmd.EnableJSONOutput(&out, nil)
					}
					var expErr error
					rank2Line := fmt.Sprintf("rank 2: discard failed: %s; source manual, leader map version 99", daos.MiscError)
					if queryStatus != 0 {
						expErr = errors.New("pool discard query failed on rank(s) 2")
						rank2Line = fmt.Sprintf("rank 2: query failed: %s; discard state unknown", daos.MiscError)
					}
					test.CmpErr(t, expErr, cmd.Execute(nil))
					if !jsonOutput {
						for _, line := range []string{
							"rank 1: done (42 sec ago); source manual, leader map version 7",
							rank2Line,
							"rank 3: no discard since engine start; source unknown, map version unknown",
							"rank 4: discarding; source automatic, local map version 8",
							"rank 5: quiescing (waiting for NVMe GC); source unknown, map version unknown",
						} {
							if strings.Count(buf.String(), line) != 1 {
								t.Fatalf("missing or duplicated query result %q in %q", line, buf.String())
							}
						}
						if strings.Contains(buf.String(), "999") || (queryStatus != 0 && strings.Contains(buf.String(), "version 99")) {
							t.Fatalf("query interpreted invalid discard metadata: %q", buf.String())
						}
						return
					}
					var got struct {
						Response *control.PoolDiscardQueryResp `json:"response"`
						Error    *string                       `json:"error"`
						Status   int                           `json:"status"`
					}
					if err := json.Unmarshal(out.Bytes(), &got); err != nil {
						t.Fatal(err)
					}
					expected := &control.PoolDiscardQueryResp{States: []*control.PoolDiscardRankState{
						{Rank: 1, Phase: control.PoolDiscardDone, DoneAgeSec: 42,
							Source: control.PoolDiscardSourceManual, MapVersion: 7},
						{Rank: 2, QueryStatus: queryStatus, Phase: control.PoolDiscardFailed, Status: int32(daos.MiscError),
							DoneAgeSec: 999, Source: control.PoolDiscardSourceManual, MapVersion: 99},
						{Rank: 3, Phase: control.PoolDiscardNever},
						{Rank: 4, Phase: control.PoolDiscardDiscarding,
							Source: control.PoolDiscardSourceAutomatic, MapVersion: 8},
						{Rank: 5, Phase: control.PoolDiscardQuiescing},
					}}
					if diff := cmp.Diff(expected, got.Response); diff != "" {
						t.Fatalf("unexpected JSON response (-want, +got):\n%s", diff)
					}
					var wire struct {
						Response struct {
							States []struct {
								Phase  string `json:"phase"`
								Source string `json:"source"`
							} `json:"states"`
						} `json:"response"`
					}
					if err := json.Unmarshal(out.Bytes(), &wire); err != nil {
						t.Fatalf("query JSON must contain string phases and sources: %s", err)
					}
					for i, state := range wire.Response.States {
						want := expected.States[i]
						if state.Phase != want.Phase.String() || state.Source != want.Source.String() {
							t.Fatalf("unexpected JSON enums for rank %d: %+v", want.Rank, state)
						}
					}
					if expErr == nil {
						if got.Error != nil || got.Status != 0 {
							t.Fatalf("retrieved discard state reported query failure: %+v", got)
						}
					} else if got.Error == nil || !strings.Contains(*got.Error, expErr.Error()) || got.Status == 0 {
						t.Fatalf("partial query lost error/status: %+v", got)
					}
				})
			}
		})
	}
}

func TestDmg_PoolQueryDiscardCmd_InvalidEnums(t *testing.T) {
	log, buf := logging.NewTestCommandLineLogger()
	defer test.ShowBufferOnFailure(t, buf)
	cmd := new(poolQueryDiscardCmd)
	cmd.setInvoker(control.NewMockInvoker(log, &control.MockInvokerConfig{
		UnaryResponse: control.MockMSResponse("host1", nil, &mgmtpb.PoolDiscardQueryResp{
			States: []*mgmtpb.PoolDiscardQueryResp_RankState{{Rank: 1, Phase: 99, Source: 99}},
		}),
	}))
	cmd.SetLog(log)
	if err := cmd.Args.Pool.UnmarshalFlag(test.MockUUID()); err != nil {
		t.Fatal(err)
	}
	if err := cmd.RankList.UnmarshalFlag("1"); err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	cmd.EnableJSONOutput(&out, nil)
	test.CmpErr(t, nil, cmd.Execute(nil))
	var got struct {
		Response struct {
			States []struct {
				Rank        ranklist.Rank `json:"rank"`
				QueryStatus int32         `json:"query_status"`
				Phase       string        `json:"phase"`
				Source      string        `json:"source"`
			} `json:"states"`
		} `json:"response"`
		Error  *string `json:"error"`
		Status int     `json:"status"`
	}
	if err := json.Unmarshal(out.Bytes(), &got); err != nil {
		t.Fatal(err)
	}
	if got.Error != nil || got.Status != 0 || len(got.Response.States) != 1 {
		t.Fatalf("invalid server enums changed query result: %+v", got)
	}
	state := got.Response.States[0]
	if state.Rank != 1 || state.QueryStatus != 0 || state.Phase != "invalid" || state.Source != "invalid" {
		t.Fatalf("unexpected JSON state: %+v", state)
	}
}

func TestPoolGetACLToFile_Success(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	tmpDir, tmpCleanup := test.CreateTestDir(t)
	defer tmpCleanup()

	aclFile := filepath.Join(tmpDir, "out.txt")

	err := runCmd(t,
		fmt.Sprintf("pool get-acl 031bcaf8-f0f5-42ef-b3c5-ee048676dceb --outfile %s", aclFile),
		log, control.DefaultMockInvoker(log),
	)

	if err != nil {
		t.Fatalf("Expected no error, got: %+v", err)
	}

	expResult := []string{
		"# Entries:",
		"#   None",
	}

	// Verify the contents of the file
	f, err := os.Open(aclFile)
	if err != nil {
		t.Fatalf("File '%s' not written", aclFile)
	}
	defer f.Close()

	result := make([]string, 0)
	scanner := bufio.NewScanner(f)
	for scanner.Scan() {
		if err := scanner.Err(); err != nil {
			t.Fatalf("Error reading from file: %s", err)
		}
		result = append(result, scanner.Text())
	}

	if diff := cmp.Diff(expResult, result); diff != "" {
		t.Fatalf("Unexpected response (-want, +got):\n%s\n", diff)
	}
}

// TestDmg_PoolRanksCmds_WaitFailure covers the --wait error path for the
// rank-op commands that return a populated response: in JSON mode the
// response must still be emitted alongside the wait error rather than
// falling through to the top-level null-response fallback.
func TestDmg_PoolRanksCmds_WaitFailure(t *testing.T) {
	poolUUID := test.MockUUID(1)
	ranksResp := &mgmtpb.PoolRanksResp{}
	failedQuery := &mgmtpb.PoolQueryResp{
		Uuid: poolUUID,
		Rebuild: &mgmtpb.PoolRebuildStatus{
			State:  mgmtpb.PoolRebuildStatus_DONE,
			Status: int32(daos.IOError),
		},
	}
	busyQuery := &mgmtpb.PoolQueryResp{
		Uuid: poolUUID,
		Rebuild: &mgmtpb.PoolRebuildStatus{
			State: mgmtpb.PoolRebuildStatus_BUSY,
		},
	}

	mkCmd := func(t *testing.T, name string) (*poolRanksCmd, func() error) {
		t.Helper()
		var base *poolRanksCmd
		var exec func() error
		switch name {
		case "exclude":
			c := new(poolExcludeCmd)
			base, exec = &c.poolRanksCmd, func() error { return c.Execute(nil) }
		case "drain":
			c := new(poolDrainCmd)
			base, exec = &c.poolRanksCmd, func() error { return c.Execute(nil) }
		case "reintegrate":
			c := new(poolReintegrateCmd)
			base, exec = &c.poolRanksCmd, func() error { return c.Execute(nil) }
		default:
			t.Fatalf("unknown command %q", name)
		}
		if err := base.Args.Pool.UnmarshalFlag(poolUUID); err != nil {
			t.Fatal(err)
		}
		if err := base.RankList.UnmarshalFlag("0"); err != nil {
			t.Fatal(err)
		}
		return base, exec
	}

	for name, tc := range map[string]struct {
		cmdName   string
		wait      waitFlag
		json      bool
		queryResp *mgmtpb.PoolQueryResp
		expErr    error
		expJSON   bool
	}{
		"exclude: rebuild failed, json": {
			cmdName:   "exclude",
			wait:      waitFlag{Set: true},
			json:      true,
			queryResp: failedQuery,
			expErr:    errors.New("rebuild failed"),
			expJSON:   true,
		},
		"drain: rebuild failed, json": {
			cmdName:   "drain",
			wait:      waitFlag{Set: true},
			json:      true,
			queryResp: failedQuery,
			expErr:    errors.New("rebuild failed"),
			expJSON:   true,
		},
		"reintegrate: rebuild failed, json": {
			cmdName:   "reintegrate",
			wait:      waitFlag{Set: true},
			json:      true,
			queryResp: failedQuery,
			expErr:    errors.New("rebuild failed"),
			expJSON:   true,
		},
		"exclude: rebuild failed, text": {
			cmdName:   "exclude",
			wait:      waitFlag{Set: true},
			queryResp: failedQuery,
			expErr:    errors.New("rebuild failed"),
		},
		"exclude: timeout expires, json": {
			cmdName:   "exclude",
			wait:      waitFlag{Set: true, Timeout: 10 * time.Millisecond},
			json:      true,
			queryResp: busyQuery,
			expErr:    errors.New("did not complete within 10ms"),
			expJSON:   true,
		},
		"exclude: timeout expires, text": {
			cmdName:   "exclude",
			wait:      waitFlag{Set: true, Timeout: 10 * time.Millisecond},
			queryResp: busyQuery,
			expErr:    errors.New("did not complete within 10ms"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponseSet: []*control.UnaryResponse{
					control.MockMSResponse("10.0.0.1:10001", nil, ranksResp),
					control.MockMSResponse("10.0.0.1:10001", nil, tc.queryResp),
				},
			})

			cmd, exec := mkCmd(t, tc.cmdName)
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cmd.Wait = tc.wait
			var out bytes.Buffer
			if tc.json {
				cmd.EnableJSONOutput(&out, nil)
			}

			gotErr := exec()
			test.CmpErr(t, tc.expErr, gotErr)

			if !tc.expJSON {
				if out.Len() != 0 {
					t.Fatalf("unexpected JSON output: %s", out.String())
				}
				return
			}

			var got struct {
				Response *control.PoolRanksResp `json:"response"`
				Error    *string                `json:"error"`
			}
			if err := json.Unmarshal(out.Bytes(), &got); err != nil {
				t.Fatalf("unmarshal JSON output %q: %s", out.String(), err)
			}
			if got.Response == nil {
				t.Fatalf("JSON response is null: %s", out.String())
			}
			if got.Error == nil || !strings.Contains(*got.Error, tc.expErr.Error()) {
				t.Fatalf("JSON error %v does not contain %q", got.Error, tc.expErr)
			}
		})
	}
}

// TestDmg_PoolReintegrateCmd_Results covers what the command prints and returns for each kind
// of reply to a reintegrate request: text, JSON, exit status and whether --wait waits.
func TestDmg_PoolReintegrateCmd_Results(t *testing.T) {
	poolUUID := test.MockUUID(1)
	msAddr := "10.0.0.1:10001"
	prepMsg := daos.ReintPreparing.Error()
	prepErr := errors.Wrapf(daos.ReintPreparing, "nothing reintegrated on pool %s", poolUUID)
	doneQuery := control.MockMSResponse(msAddr, nil, &mgmtpb.PoolQueryResp{
		Uuid:    poolUUID,
		Rebuild: &mgmtpb.PoolRebuildStatus{State: mgmtpb.PoolRebuildStatus_DONE},
	})

	for name, tc := range map[string]struct {
		ranks      string
		msErr      error
		msResp     *mgmtpb.PoolReintResp
		wait       bool
		json       bool
		expErr     error
		expInvokes int
		expOut     []string
		expNotOut  []string
		expJSON    *control.PoolRanksResp
		expStatus  daos.Status
	}{
		"nothing reported; output unchanged": {
			ranks:      "0-1",
			msResp:     &mgmtpb.PoolReintResp{},
			expInvokes: 1,
			expOut:     []string{"Result Reason \n", "0-1   OK     -"},
			expNotOut:  []string{"Mode", "rebuild scheduled", "PREPARING", "preparing_ranks"},
		},
		"nothing reported; wait for rebuild as before": {
			ranks:      "0",
			msResp:     &mgmtpb.PoolReintResp{},
			wait:       true,
			expInvokes: 2,
		},
		"modes reported": {
			ranks: "0-2",
			msResp: &mgmtpb.PoolReintResp{
				RankInfo: []*mgmtpb.PoolReintRankInfo{
					{
						Rank:   0,
						Mode:   mgmtpb.PoolReintRankInfo_INCREMENTAL,
						Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
					},
					{
						Rank:   1,
						Mode:   mgmtpb.PoolReintRankInfo_INCR_PARTIAL_FULL,
						Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
					},
					{Rank: 2, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
				},
				Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
			},
			wait:       true,
			expInvokes: 2,
			expOut: []string{
				"0     OK     -      incremental ",
				"1     OK     -      incremental, partial full",
				"2     OK     -      skipped",
				"rebuild scheduled",
			},
		},
		"modes reported; json": {
			ranks: "0-1",
			msResp: &mgmtpb.PoolReintResp{
				RankInfo: []*mgmtpb.PoolReintRankInfo{
					{
						Rank:   0,
						Mode:   mgmtpb.PoolReintRankInfo_FULL,
						Reason: mgmtpb.PoolReintRankInfo_NOT_ALIGNED,
					},
					{
						Rank:   1,
						Mode:   mgmtpb.PoolReintRankInfo_FULL,
						Reason: mgmtpb.PoolReintRankInfo_NOT_ALIGNED,
					},
				},
				Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
			},
			json:       true,
			expInvokes: 1,
			expOut: []string{
				`"mode": "full"`, `"reason": "not_aligned"`, `"rebuild": "scheduled"`,
			},
			expJSON: &control.PoolRanksResp{
				ID:      poolUUID,
				Results: []*control.PoolRankResult{{Rank: 0}, {Rank: 1}},
				RankInfo: []*control.PoolReintRankInfo{
					{
						Rank:   0,
						Mode:   control.PoolReintModeFull,
						Reason: control.PoolReintReasonNotAligned,
					},
					{
						Rank:   1,
						Mode:   control.PoolReintModeFull,
						Reason: control.PoolReintReasonNotAligned,
					},
				},
				Rebuild: control.PoolReintRebuildScheduled,
			},
		},
		"nothing done; no rebuild to wait for": {
			ranks: "0-1",
			msResp: &mgmtpb.PoolReintResp{
				RankInfo: []*mgmtpb.PoolReintRankInfo{
					{Rank: 0, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
					{Rank: 1, Mode: mgmtpb.PoolReintRankInfo_SKIPPED},
				},
				Rebuild: mgmtpb.PoolReintResp_NOT_SCHEDULED,
			},
			wait:       true,
			expInvokes: 1,
			expOut:     []string{"0-1   OK     -      skipped", "nothing to reintegrate"},
			expNotOut:  []string{"rebuild scheduled"},
		},
		"no data sync; no rebuild to wait for": {
			ranks: "0",
			msResp: &mgmtpb.PoolReintResp{
				RankInfo: []*mgmtpb.PoolReintRankInfo{
					{Rank: 0, Mode: mgmtpb.PoolReintRankInfo_NOT_APPLICABLE},
				},
				Rebuild: mgmtpb.PoolReintResp_NOT_SCHEDULED,
			},
			wait:       true,
			expInvokes: 1,
			expOut:     []string{"0     OK     -      not applicable"},
			expNotOut:  []string{"rebuild scheduled", "nothing to reintegrate"},
		},
		"still being prepared; multiple ranks; ranks not ready named": {
			ranks:      "0-2",
			msErr:      &system.ErrPoolReintPreparing{Ranks: []ranklist.Rank{1, 2}},
			wait:       true,
			expErr:     prepErr,
			expInvokes: 1,
			expOut: []string{
				"0-2   PREPARING " + prepMsg,
				"reintegration is still being prepared. No pool map update was " +
					"committed by this request. Data preparation may already " +
					"be in progress. Ranks [1-2] not ready yet. Run the same " +
					"command again later.",
			},
			expNotOut: []string{"FAIL", " OK ", "nothing was changed"},
		},
		"still being prepared; multiple ranks; no rank named": {
			ranks:      "0-2",
			msErr:      &system.ErrPoolReintPreparing{},
			expErr:     prepErr,
			expInvokes: 1,
			expOut: []string{
				"0-2   PREPARING " + prepMsg,
				"The pool cannot start it yet",
				"Run the same command again later.",
			},
			expNotOut: []string{"FAIL", " OK ", "not ready yet"},
		},
		"still being prepared; single rank; no rank named": {
			ranks:      "3",
			msErr:      daos.ReintPreparing,
			wait:       true,
			expErr:     prepErr,
			expInvokes: 1,
			expOut: []string{
				"3     PREPARING " + prepMsg,
				"The pool cannot start it yet",
			},
			expNotOut: []string{"FAIL", " OK ", "not ready yet"},
		},
		"still being prepared; multiple ranks; ranks not ready named; json": {
			ranks:      "0-1",
			msErr:      &system.ErrPoolReintPreparing{Ranks: []ranklist.Rank{1}},
			json:       true,
			expErr:     prepErr,
			expInvokes: 1,
			expOut:     []string{`"preparing": true`, `"preparing_ranks": [`},
			expJSON: &control.PoolRanksResp{
				ID: poolUUID,
				Results: []*control.PoolRankResult{
					{Rank: 0, Errored: true, Msg: prepMsg},
					{Rank: 1, Errored: true, Msg: prepMsg},
				},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{1},
			},
			expStatus: daos.ReintPreparing,
		},
		"still being prepared; single rank; no rank named; json": {
			ranks:      "3",
			msErr:      daos.ReintPreparing,
			json:       true,
			expErr:     prepErr,
			expInvokes: 1,
			// The list is there, and empty.
			expOut: []string{`"preparing": true`, `"preparing_ranks": []`},
			expJSON: &control.PoolRanksResp{
				ID: poolUUID,
				Results: []*control.PoolRankResult{
					{Rank: 3, Errored: true, Msg: prepMsg},
				},
				Preparing:      true,
				PreparingRanks: []ranklist.Rank{},
			},
			expStatus: daos.ReintPreparing,
		},
		"failure is not taken for a preparation": {
			ranks:      "0-1",
			msErr:      daos.Busy,
			expErr:     errors.Errorf("ranks [0-1] failed on pool %s", poolUUID),
			expInvokes: 1,
			expOut:     []string{"0-1   FAIL   " + daos.Busy.Error()},
			expNotOut:  []string{"PREPARING", "still being prepared"},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponseSet: []*control.UnaryResponse{
					control.MockMSResponse(msAddr, tc.msErr, tc.msResp),
					doneQuery,
				},
			})

			cmd := new(poolReintegrateCmd)
			if err := cmd.Args.Pool.UnmarshalFlag(poolUUID); err != nil {
				t.Fatal(err)
			}
			if err := cmd.RankList.UnmarshalFlag(tc.ranks); err != nil {
				t.Fatal(err)
			}
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cmd.Wait = waitFlag{Set: tc.wait}
			var out bytes.Buffer
			if tc.json {
				cmd.EnableJSONOutput(&out, nil)
			}

			gotErr := cmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)
			test.AssertEqual(t, tc.expInvokes, mi.GetInvokeCount(),
				"unexpected number of requests")

			gotOut := buf.String()
			if tc.json {
				gotOut = out.String()
			}
			for _, exp := range tc.expOut {
				if !strings.Contains(gotOut, exp) {
					t.Fatalf("expected output to contain %q:\n%s", exp, gotOut)
				}
			}
			for _, notExp := range tc.expNotOut {
				if strings.Contains(gotOut, notExp) {
					t.Fatalf("expected output not to contain %q:\n%s", notExp, gotOut)
				}
			}

			if !tc.json {
				return
			}
			var got struct {
				Response *control.PoolRanksResp `json:"response"`
				Error    *string                `json:"error"`
				Status   int                    `json:"status"`
			}
			if err := json.Unmarshal(out.Bytes(), &got); err != nil {
				t.Fatalf("unmarshal JSON output %q: %s", out.String(), err)
			}
			if diff := cmp.Diff(tc.expJSON, got.Response); diff != "" {
				t.Fatalf("unexpected JSON response (-want, +got):\n%s\n", diff)
			}
			test.AssertEqual(t, int(tc.expStatus), got.Status, "unexpected JSON status")
			test.AssertEqual(t, tc.expErr != nil, got.Error != nil, "unexpected JSON error")
		})
	}
}

func TestDmg_PoolListCmd_Errors(t *testing.T) {
	for name, tc := range map[string]struct {
		ctlCfg    *control.Config
		listResp  *mgmtpb.ListPoolsResp
		queryResp *mgmtpb.PoolQueryResp
		msErr     error
		expErr    error
	}{
		"list pools no config": {
			listResp: &mgmtpb.ListPoolsResp{},
			expErr:   errors.New("list pools failed: no configuration loaded"),
		},
		"list pools no queries": {
			ctlCfg:   &control.Config{},
			listResp: &mgmtpb.ListPoolsResp{},
		},
		"list pools ms failures": {
			ctlCfg:   &control.Config{},
			listResp: &mgmtpb.ListPoolsResp{},
			msErr:    errors.New("remote failed"),
			expErr:   errors.New("remote failed"),
		},
		"list pools query success": {
			ctlCfg: &control.Config{},
			listResp: &mgmtpb.ListPoolsResp{
				Pools: []*mgmtpb.ListPoolsResp_Pool{
					{
						Uuid:    test.MockUUID(1),
						SvcReps: []uint32{1, 3, 5, 8},
					},
				},
			},
			queryResp: &mgmtpb.PoolQueryResp{
				Uuid:      test.MockUUID(1),
				TierStats: []*mgmtpb.StorageUsageStats{{}},
			},
		},
		"list pools query failure": {
			ctlCfg: &control.Config{},
			listResp: &mgmtpb.ListPoolsResp{
				Pools: []*mgmtpb.ListPoolsResp_Pool{
					{
						Uuid:    test.MockUUID(1),
						SvcReps: []uint32{1, 3, 5, 8},
						State:   daos.PoolServiceStateReady.String(),
					},
				},
			},
			queryResp: &mgmtpb.PoolQueryResp{
				Status: int32(daos.NotInit),
			},
			expErr: errors.New("Query on pool \"00000001\" unsuccessful, status: \"DER_UNINIT"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			responses := []*control.UnaryResponse{
				control.MockMSResponse("10.0.0.1:10001", tc.msErr, tc.listResp),
			}
			if tc.queryResp != nil {
				responses = append(responses,
					control.MockMSResponse("10.0.0.1:10001", tc.msErr, tc.queryResp))
			}

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponseSet: responses,
			})

			cmd := new(poolListCmd)
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cmd.setConfig(tc.ctlCfg)

			gotErr := cmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

func Test_checkPoolCreateTierRatioWarning(t *testing.T) {
	for name, tc := range map[string]struct {
		resp       *control.PoolCreateResp
		expWarning string
	}{
		"PMem mode with low tier ratio - warning expected": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{100 * humanize.GiByte, 10 * humanize.TiByte}, // 0.98% ratio
				MdOnSsdActive: false,
			},
			expWarning: "storage tier ratio is less than 1.00%, DAOS performance may suffer!",
		},
		"PMem mode with acceptable tier ratio - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{600 * humanize.GiByte, 9400 * humanize.GiByte}, // 6% ratio
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"PMem mode at minimum threshold - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{100 * humanize.GiByte, 9900 * humanize.GiByte}, // 1.0% ratio
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"PMem mode just below threshold - warning expected": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{99 * humanize.GiByte, 9901 * humanize.GiByte}, // 0.99% ratio
				MdOnSsdActive: false,
			},
			expWarning: "storage tier ratio is less than 1.00%, DAOS performance may suffer!",
		},
		"MD-on-SSD mode with low tier ratio - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{142 * humanize.GiByte, 20 * humanize.TiByte}, // ~0.7% ratio
				MdOnSsdActive: true,
			},
			expWarning: "",
		},
		"MD-on-SSD mode with very low tier ratio - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{10 * humanize.GiByte, 10 * humanize.TiByte}, // ~0.1% ratio
				MdOnSsdActive: true,
			},
			expWarning: "",
		},
		"MD-on-SSD mode with normal tier ratio - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{1200 * humanize.GiByte, 18800 * humanize.GiByte}, // 6% ratio
				MdOnSsdActive: true,
			},
			expWarning: "",
		},
		"single tier configuration - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{1000 * humanize.GiByte},
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"no second tier - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{1000 * humanize.GiByte, 0},
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"three tier configuration - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{100 * humanize.GiByte, 1000 * humanize.GiByte, 10000 * humanize.GiByte},
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"empty response - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     []uint64{},
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
		"nil tier bytes - no warning": {
			resp: &control.PoolCreateResp{
				TierBytes:     nil,
				MdOnSsdActive: false,
			},
			expWarning: "",
		},
	} {
		t.Run(name, func(t *testing.T) {
			gotWarning := checkPoolCreateTierRatioWarning(tc.resp)

			if diff := cmp.Diff(tc.expWarning, gotWarning); diff != "" {
				t.Fatalf("unexpected warning (-want, +got):\n%s", diff)
			}
		})
	}
}
