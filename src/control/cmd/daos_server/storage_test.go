//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/provider/system"
	"github.com/daos-stack/daos/src/control/server"
	"github.com/daos-stack/daos/src/control/server/config"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/server/storage"
)

// TestDaosServer_StoragePrepareReformat exercises real file removal through the
// local command while mocking only process and mount checks.
func TestDaosServer_StoragePrepareReformat(t *testing.T) {
	for _, mode := range []string{"PMem", "MD-on-SSD", "MD-on-SSD device"} {
		t.Run(mode, func(t *testing.T) {
			for name, tc := range map[string]struct {
				index          uint32
				rank           *ranklist.Rank
				noSuperblock   bool
				allMissing     bool
				duplicateRank  bool
				duplicateUUID  bool
				rankUnset      bool
				corruptSibling bool
				corruptTarget  bool
				unreadable     bool
				noConsent      bool
				changeUUID     bool
				restartServer  bool
				notMounted     bool
				mountErr       error
				processErr     error
				expErr         error
				expLog         string
			}{
				"rank zero": {
					rank: ranklist.NewRankPtr(0),
				},
				"rank differs from engine index": {
					rank:  ranklist.NewRankPtr(7),
					index: 1,
				},
				"rank not found": {
					rank:   ranklist.NewRankPtr(9),
					expErr: errors.New("cannot identify rank 9"),
					expLog: "Examine the listed superblocks manually",
				},
				"duplicate rank": {
					rank:          ranklist.NewRankPtr(0),
					duplicateRank: true,
					expErr:        errors.New("cannot identify rank 0"),
					expLog:        "rank 0 found in 2 superblocks",
				},
				"duplicate UUID with different ranks": {
					rank:          ranklist.NewRankPtr(0),
					duplicateUUID: true,
					expErr:        errors.New("cannot identify rank 0"),
					expLog:        "multiple configured superblocks have the same UUID",
				},
				"missing sibling does not hide a match": {
					rank:         ranklist.NewRankPtr(0),
					noSuperblock: true,
					index:        1,
				},
				"all missing": {
					rank:       ranklist.NewRankPtr(0),
					allMissing: true,
					expErr:     errors.New("cannot identify rank 0"),
					expLog:     "nothing to remove",
				},
				"rank unset": {
					rank:      ranklist.NewRankPtr(0),
					rankUnset: true,
					expErr:    errors.New("cannot identify rank 0"),
					expLog:    "rank unset",
				},
				"corrupt sibling can hide a match": {
					rank:           ranklist.NewRankPtr(0),
					corruptSibling: true,
					expErr:         errors.New("cannot identify rank 0"),
					expLog:         "not every configured superblock could be verified",
				},
				"unreadable sibling can hide a match": {
					rank:       ranklist.NewRankPtr(0),
					unreadable: true,
					expErr:     errors.New("cannot identify rank 0"),
					expLog:     "unreadable",
				},
				"engine index zero": {},
				"engine index one": {
					index: 1,
				},
				"index fallback with rank unset": {
					rankUnset: true,
				},
				"index fallback refuses corrupt file": {
					corruptTarget: true,
					expErr:        errors.New("superblock cannot be verified"),
				},
				"index fallback consent refused": {
					noConsent: true,
					expErr:    errNoConsent,
				},
				"identity changes during confirmation": {
					changeUUID: true,
					expErr:     errors.New("superblock changed during preparation"),
				},
				"server starts before removal": {
					rank:          ranklist.NewRankPtr(0),
					restartServer: true,
					expErr:        errors.New("stop daos_server"),
				},
				"already prepared": {
					index:        1,
					noSuperblock: true,
				},
				"invalid engine index": {
					index:  2,
					expErr: errors.New("engine with index 2 not found"),
				},
				"server running": {
					processErr: errors.New("another daos_server process is already running"),
					expErr:     errors.New("stop daos_server"),
				},
				"storage not mounted": {
					notMounted: true,
					expErr:     errors.New("metadata storage is not mounted"),
				},
				"mount check fails": {
					mountErr: errors.New("mount check failed"),
					expErr:   errors.New("checking metadata mount"),
				},
			} {
				t.Run(name, func(t *testing.T) {
					if mode == "MD-on-SSD" && (tc.notMounted || tc.mountErr != nil) {
						t.Skip("path-only control metadata does not require a dedicated mount")
					}
					log, buf := logging.NewTestLogger(t.Name())
					defer test.ShowBufferOnFailure(t, buf)

					cfg := config.DefaultServer().WithFabricProvider("ofi+tcp").
						WithMgmtSvcReplicas("127.0.0.1")
					preservedPaths := []string{}
					if mode != "PMem" {
						cfg.Metadata.Path = t.TempDir()
						if mode == "MD-on-SSD device" {
							cfg.Metadata.DevicePath = "/dev/test-metadata"
						}
						preservedPaths = append(preservedPaths,
							filepath.Join(cfg.Metadata.Directory(), "control_raft", "state"))
					}

					sbPaths := []string{}
					original := make(map[string]string)
					for idx := 0; idx < 2; idx++ {
						mntPt := t.TempDir()
						scmCfg := storage.NewTierConfig().WithStorageClass("dcpm").
							WithScmMountPoint(mntPt).
							WithScmDeviceList(fmt.Sprintf("/dev/pmem%d", idx))
						tiers := storage.TierConfigs{scmCfg}
						sbDir := mntPt
						if mode != "PMem" {
							scmCfg.WithStorageClass("ram").WithScmDeviceList()
							tiers = append(tiers, storage.NewTierConfig().
								WithStorageClass("nvme").
								WithBdevDeviceList(fmt.Sprintf("0000:%02d:00.0", idx+1)).
								WithBdevDeviceRoles(storage.BdevRoleAll))
							sbDir = filepath.Join(cfg.Metadata.Path, "daos_control",
								fmt.Sprintf("engine%d", idx))
							preservedPaths = append(preservedPaths, filepath.Join(mntPt, "superblock"))
						}
						cfg.Engines = append(cfg.Engines, engine.MockConfig().WithTargetCount(1).
							WithStorage(tiers...).WithFabricInterface("eth0").
							WithFabricInterfacePort(31416+idx))
						if err := os.MkdirAll(sbDir, 0755); err != nil {
							t.Fatal(err)
						}
						preservedPaths = append(preservedPaths, filepath.Join(sbDir, "other-metadata"))
						sbPath := filepath.Join(sbDir, "superblock")
						sbPaths = append(sbPaths, sbPath)
						if tc.allMissing || (tc.noSuperblock && uint32(idx) == tc.index) {
							continue
						}
						rank := uint32(idx * 7)
						if tc.duplicateRank {
							rank = 0
						}
						sb := &server.Superblock{
							Version:   1,
							System:    cfg.SystemName,
							UUID:      test.MockUUID(int32(idx + 1)),
							Rank:      ranklist.NewRankPtr(rank),
							ValidRank: !(tc.rankUnset && uint32(idx) == tc.index),
						}
						if tc.duplicateUUID {
							sb.UUID = test.MockUUID(1)
						}
						data, err := sb.Marshal()
						if err != nil {
							t.Fatal(err)
						}
						if (tc.corruptSibling && idx == 1) || (tc.corruptTarget && uint32(idx) == tc.index) {
							data = []byte("invalid: [")
						}
						if err := os.WriteFile(sbPath, data, 0644); err != nil {
							t.Fatal(err)
						}
						original[sbPath] = string(data)
					}
					for _, path := range preservedPaths {
						if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
							t.Fatal(err)
						}
						if err := os.WriteFile(path, []byte("preserve"), 0644); err != nil {
							t.Fatal(err)
						}
						original[path] = "preserve"
					}

					cfgPath := filepath.Join(t.TempDir(), "daos_server.yml")
					if err := cfg.SaveToFile(cfgPath); err != nil {
						t.Fatal(err)
					}
					var opts mainOpts
					cmd := &opts.Storage.PrepareReformat
					processChecks := 0
					cmd.checkDupeProcess = func() error {
						processChecks++
						if tc.restartServer && processChecks == 2 {
							return errors.New("server started")
						}
						return tc.processErr
					}
					consentCalls := 0
					cmd.getConsent = func() bool {
						consentCalls++
						if tc.changeUUID {
							path := sbPaths[tc.index]
							data := strings.ReplaceAll(original[path], test.MockUUID(int32(tc.index+1)),
								test.MockUUID(99))
							if err := os.WriteFile(path, []byte(data), 0644); err != nil {
								t.Fatal(err)
							}
							original[path] = data
						}
						return !tc.noConsent
					}
					readErrors := make(map[string]error)
					if tc.unreadable {
						readErrors[sbPaths[1]] = os.ErrPermission
					}
					cmd.sys = system.NewMockSysProvider(log, &system.MockSysConfig{
						IsMountedBool: !tc.notMounted,
						IsMountedErr:  tc.mountErr,
						RealReadFile:  !tc.unreadable,
						ReadFileResults: map[string][]byte{
							sbPaths[0]: []byte(original[sbPaths[0]]),
						},
						ReadFileErrors: readErrors,
					})

					args := []string{"storage", "prepare-reformat", "--config", cfgPath}
					if tc.rank == nil {
						args = append(args, "--engine-index", fmt.Sprint(tc.index))
					} else {
						args = append(args, "--rank", fmt.Sprint(*tc.rank))
					}
					err := parseOpts(args, &opts, log)
					test.CmpErr(t, tc.expErr, err)
					if tc.expLog != "" {
						test.AssertStringContains(t, buf.String(), tc.expLog)
					}
					if tc.rank != nil {
						test.AssertEqual(t, consentCalls, 0, "rank selection should not prompt")
					}

					// Only a successful run tells the admin how to trigger the format.
					if tc.expErr == nil && !(tc.noSuperblock && tc.rank == nil) {
						test.AssertStringContains(t, buf.String(),
							"prepared for reformat", "starting daos_server", `"dmg storage format"`)
					} else if strings.Contains(buf.String(), "prepared for reformat") {
						t.Fatalf("unexpected success message after error %q:\n%s", err, buf.String())
					}

					for idx, path := range sbPaths {
						_, statErr := os.Stat(path)
						if statErr != nil && !os.IsNotExist(statErr) {
							t.Fatal(statErr)
						}
						selected := uint32(idx) == tc.index
						if tc.rank != nil {
							selected = uint32(idx*7) == uint32(*tc.rank)
						}
						_, existed := original[path]
						wantRemoved := !existed || (selected && err == nil)
						test.AssertEqual(t, os.IsNotExist(statErr), wantRemoved, path)
						if !wantRemoved {
							preservedPaths = append(preservedPaths, path)
						}
					}
					for _, path := range preservedPaths {
						data, err := os.ReadFile(path)
						if err != nil {
							t.Fatal(err)
						}
						test.AssertEqual(t, string(data), original[path], path)
					}
				})
			}
		})
	}
}

func TestDaosServer_StoragePrepareReformat_Options(t *testing.T) {
	u32 := func(v uint32) *uint32 { return &v }
	runCmdTests(t, []cmdTest{
		{
			name: "short options",
			cmd:  "storage prepare-reformat -o /tmp/server.yml -e 1",
			expCmd: printCommand(t, &storagePrepareReformatCmd{
				cfgCmd:      cfgCmd{ConfigPath: "/tmp/server.yml"},
				EngineIndex: u32(1),
			}),
		},
		{
			name: "long options",
			cmd:  "storage prepare-reformat --config /tmp/server.yml --engine-index 0",
			expCmd: printCommand(t, &storagePrepareReformatCmd{
				cfgCmd:      cfgCmd{ConfigPath: "/tmp/server.yml"},
				EngineIndex: u32(0),
			}),
		},
		{
			name: "rank zero",
			cmd:  "storage prepare-reformat --rank 0",
			expCmd: printCommand(t, &storagePrepareReformatCmd{
				Rank: u32(0),
			}),
		},
		{
			name: "rank short option",
			cmd:  "storage prepare-reformat -r 7",
			expCmd: printCommand(t, &storagePrepareReformatCmd{
				Rank: u32(7),
			}),
		},
	})

	for name, tc := range map[string]struct {
		args   []string
		expErr error
	}{
		"neither selector": {
			expErr: errors.New("specify one of --rank or --engine-index"),
		},
		"both selectors": {
			args:   []string{"--rank", "0", "--engine-index", "0"},
			expErr: errors.New("specify only one of --rank or --engine-index"),
		},
		"nil rank sentinel": {
			args:   []string{"--rank", fmt.Sprint(uint32(ranklist.NilRank))},
			expErr: errors.New("invalid rank"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)
			var opts mainOpts
			opts.Storage.PrepareReformat.checkDupeProcess = func() error {
				t.Fatal("invalid selector must fail before process or storage access")
				return nil
			}
			args := append([]string{"storage", "prepare-reformat", "--ignore-config"}, tc.args...)
			test.CmpErr(t, tc.expErr, parseOpts(args, &opts, log))
		})
	}

	t.Run("ignore-config rejected", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)
		var opts mainOpts
		opts.Storage.PrepareReformat.checkDupeProcess = func() error { return nil }
		err := parseOpts([]string{"storage", "prepare-reformat", "--ignore-config",
			"--engine-index", "0"}, &opts, log)
		test.CmpErr(t, errors.New("server config is required"), err)
	})
}
