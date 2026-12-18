//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bytes"
	"fmt"
	"strings"
	"testing"
	"time"

	"github.com/pkg/errors"

	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	sharedpb "github.com/daos-stack/daos/src/control/common/proto/shared"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/hostlist"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/system"
)

// extractInfoMessages extracts INFO level messages from a log buffer, returning just
// the message content without timestamps or prefixes. Returns a single string with
// messages joined by newlines, terminated with a newline if any messages were found.
// Continuation lines (lines that don't contain log level markers) are appended to
// the previous INFO message.
func extractInfoMessages(logOutput string) string {
	var infoLines []string
	lines := strings.Split(logOutput, "\n")

	for i := 0; i < len(lines); i++ {
		line := lines[i]
		if strings.Contains(line, " INFO ") {
			// Extract just the message part after the timestamp
			// Format: "prefix INFO YYYY/MM/DD HH:MM:SS message"
			parts := strings.SplitN(line, " INFO ", 2)
			if len(parts) == 2 {
				// Skip the date and time to get just the message
				// After " INFO ", we have "YYYY/MM/DD HH:MM:SS message"
				remainder := parts[1]

				// Find the message by skipping two space-separated fields (date and time)
				fields := strings.SplitN(remainder, " ", 3)
				if len(fields) == 3 {
					// fields[0] = date, fields[1] = time, fields[2] = message
					msg := fields[2]

					// Collect continuation lines (lines that don't have log level markers)
					for i+1 < len(lines) {
						nextLine := lines[i+1]
						// Check if it's a continuation line (no log level marker)
						if len(nextLine) > 0 &&
							!strings.Contains(nextLine, " INFO ") &&
							!strings.Contains(nextLine, " DEBUG ") &&
							!strings.Contains(nextLine, " WARN ") &&
							!strings.Contains(nextLine, " ERROR ") &&
							nextLine != "captured log output:" &&
							!strings.HasPrefix(nextLine, "---") &&
							!strings.HasPrefix(nextLine, "===") {
							msg += "\n" + nextLine
							i++
						} else {
							break
						}
					}

					infoLines = append(infoLines, msg)
				}
			}
		}
	}
	if len(infoLines) == 0 {
		return ""
	}
	return strings.Join(infoLines, "\n") + "\n"
}

func TestDmg_SystemCommands(t *testing.T) {
	withRanks := func(req control.UnaryRequest, ranks ...ranklist.Rank) control.UnaryRequest {
		if rs, ok := req.(interface{ SetRanks(*ranklist.RankSet) }); ok {
			rs.SetRanks(ranklist.RankSetFromRanks(ranks))
		}

		return req
	}

	withHosts := func(req control.UnaryRequest, hosts ...string) control.UnaryRequest {
		if rs, ok := req.(interface{ SetHosts(*hostlist.HostSet) }); ok {
			rs.SetHosts(hostlist.MustCreateSet(strings.Join(hosts, ",")))
		}

		return req
	}

	withSystem := func(req control.UnaryRequest, sys string) control.UnaryRequest {
		if rs, ok := req.(interface{ SetSystem(string) }); ok {
			rs.SetSystem(sys)
		}

		return req
	}

	runCmdTests(t, []cmdTest{
		{
			"system query with no arguments",
			"system query",
			strings.Join([]string{
				printRequest(t, &control.SystemQueryReq{}),
			}, " "),
			nil,
		},
		{
			"system query with single rank",
			"system query --ranks 0",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemQueryReq{}, 0)),
			}, " "),
			nil,
		},
		{
			"system query with multiple ranks",
			"system query --ranks 0,2,4-8",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemQueryReq{}, 0, 2, 4, 5, 6, 7, 8)),
			}, " "),
			nil,
		},
		{
			"system query with bad ranklist",
			"system query --ranks 0,2,four,,4-8",
			"",
			errors.Errorf("creating numeric set from "),
		},
		{
			"system query with single host",
			"system query --rank-hosts foo-0",
			strings.Join([]string{
				printRequest(t, withHosts(&control.SystemQueryReq{}, "foo-0")),
			}, " "),
			nil,
		},
		{
			"system query with multiple hosts",
			"system query --rank-hosts bar9,foo-[0-100]",
			strings.Join([]string{
				printRequest(t, withHosts(&control.SystemQueryReq{}, "foo-[0-100]", "bar9")),
			}, " "),
			nil,
		},
		{
			"system query with bad hostlist",
			"system query --rank-hosts bar9,foo-[0-100],123",
			"",
			errors.New(`invalid hostname "123"`),
		},
		{
			"system query with both hosts and ranks specified",
			"system query --rank-hosts bar9,foo-[0-100] --ranks 0,2,4-8",
			"",
			errors.New("--ranks and --rank-hosts options cannot be set together"),
		},
		{
			"system query with not-ok specified",
			"system query --not-ok",
			strings.Join([]string{
				printRequest(t, &control.SystemQueryReq{
					NotOK: true,
				}),
			}, " "),
			nil,
		},
		{
			"system query with states specified",
			"system query --with-states joined,Excluded",
			strings.Join([]string{
				printRequest(t, &control.SystemQueryReq{
					WantedStates: system.MemberStateJoined | system.MemberStateExcluded,
				}),
			}, " "),
			nil,
		},
		{
			"system query with invalid state specified",
			"system query --with-states Joined,Exclud",
			"",
			errors.New("invalid state name"),
		},
		{
			"system query with both not-ok and with-states specified",
			"system query --not-ok --with-states Joined",
			"",
			errors.New("--not-ok and --with-states options cannot be set together"),
		},
		{
			"system query verbose",
			"system query --verbose",
			strings.Join([]string{
				printRequest(t, &control.SystemQueryReq{}),
			}, " "),
			nil,
		},
		{
			"system stop with no arguments",
			"system stop",
			strings.Join([]string{
				printRequest(t, &control.SystemStopReq{}),
			}, " "),
			nil,
		},
		{
			"system stop with force",
			"system stop --force",
			strings.Join([]string{
				printRequest(t, &control.SystemStopReq{Force: true}),
			}, " "),
			nil,
		},
		{
			"system stop with single rank",
			"system stop --ranks 0",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemStopReq{}, 0)),
			}, " "),
			nil,
		},
		{
			"system stop with multiple ranks",
			"system stop --ranks 0,1,4",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemStopReq{}, 0, 1, 4)),
			}, " "),
			nil,
		},
		{
			"system stop with multiple hosts",
			"system stop --rank-hosts bar9,foo-[0-100]",
			strings.Join([]string{
				printRequest(t, withHosts(&control.SystemStopReq{}, "foo-[0-100]", "bar9")),
			}, " "),
			nil,
		},
		{
			"system stop with bad hostlist",
			"system stop --rank-hosts bar9,foo-[0-100],123",
			"",
			errors.New(`invalid hostname "123"`),
		},
		{
			"system stop with both hosts and ranks specified",
			"system stop --rank-hosts bar9,foo-[0-100] --ranks 0,2,4-8",
			"",
			errors.New("--ranks and --rank-hosts options cannot be set together"),
		},
		{
			"system stop with full option",
			"system stop --full",
			strings.Join([]string{
				printRequest(t, &control.SystemStopReq{Full: true}),
			}, " "),
			nil,
		},
		{
			"system stop with full and force options",
			"system stop --full --force",
			"",
			errors.New(`may not be mixed`),
		},
		{
			"system stop with full and rank-hosts options",
			"system stop --full --rank-hosts foo-[0-2]",
			"",
			errors.New(`may not be mixed`),
		},
		{
			"system stop with full and ranks options",
			"system stop --full --ranks 0-2",
			"",
			errors.New(`may not be mixed`),
		},
		{
			"system stop with ignore-admin-excluded option",
			"system stop --ignore-admin-excluded",
			strings.Join([]string{
				printRequest(t, &control.SystemStopReq{
					IgnoreAdminExcluded: true,
				}),
			}, " "),
			nil,
		},
		{
			"system initialize from config hostlist",
			"system initialize",
			strings.Join([]string{
				printRequest(t, &control.SystemInitializeReq{
					Hosts: *hostlist.MustCreateSet("localhost:10001"),
				}),
			}, " "),
			nil,
		},
		{
			"system initialize with hosts and timeout",
			"system initialize -l foo-[1-4] --timeout 90s",
			strings.Join([]string{
				printRequest(t, &control.SystemInitializeReq{
					Hosts:       *hostlist.MustCreateSet("foo-[1-4]"),
					JoinTimeout: 90 * time.Second,
				}),
			}, " "),
			nil,
		},
		{
			"system extend with hosts",
			"system extend -l foo-[5-6]",
			strings.Join([]string{
				printRequest(t, &control.SystemExtendReq{
					Hosts: *hostlist.MustCreateSet("foo-[5-6]"),
				}),
			}, " "),
			nil,
		},
		{
			"system start with no arguments",
			"system start",
			strings.Join([]string{
				printRequest(t, &control.SystemStartReq{}),
			}, " "),
			nil,
		},
		{
			"system start with single rank",
			"system start --ranks 0",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemStartReq{}, 0)),
			}, " "),
			nil,
		},
		{
			"system start with multiple ranks",
			"system start --ranks 0,1,4",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemStartReq{}, 0, 1, 4)),
			}, " "),
			nil,
		},
		{
			"system start with multiple hosts",
			"system start --rank-hosts bar9,foo-[0-100]",
			strings.Join([]string{
				printRequest(t, withHosts(&control.SystemStartReq{}, "foo-[0-100]", "bar9")),
			}, " "),
			nil,
		},
		{
			"system start with bad hostlist",
			"system start --rank-hosts bar9,foo-[0-100],123",
			"",
			errors.New(`invalid hostname "123"`),
		},
		{
			"system start with both hosts and ranks specified",
			"system start --rank-hosts bar9,foo-[0-100] --ranks 0,2,4-8",
			"",
			errors.New("--ranks and --rank-hosts options cannot be set together"),
		},
		{
			"system start with ranks and ignore-admin-excluded",
			"system start --ranks 0-3 --ignore-admin-excluded",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemStartReq{IgnoreAdminExcluded: true}, 0, 1, 2, 3)),
			}, " "),
			nil,
		},
		{
			"system start with hosts and ignore-admin-excluded",
			"system start --rank-hosts foo-1 --ignore-admin-excluded",
			strings.Join([]string{
				printRequest(t, withHosts(&control.SystemStartReq{IgnoreAdminExcluded: true}, "foo-1")),
			}, " "),
			nil,
		},
		{
			"system start all with ignore-admin-excluded",
			"system start --ignore-admin-excluded",
			strings.Join([]string{
				printRequest(t, &control.SystemStartReq{IgnoreAdminExcluded: true}),
			}, " "),
			nil,
		},
		{
			"system exclude with multiple ranks",
			"system exclude --ranks 0,1,4",
			strings.Join([]string{
				printRequest(t, withRanks(&control.SystemExcludeReq{}, 0, 1, 4)),
			}, " "),
			nil,
		},
		{
			"system exclude with no ranks",
			"system exclude",
			"",
			errNoRanks,
		},
		{
			"system drain with multiple hosts",
			"system drain --rank-hosts foo-[0,1,4]",
			strings.Join([]string{
				printRequest(t, withSystem(
					withHosts(&control.SystemDrainReq{}, "foo-[0-1,4]"),
					"daos_server")),
			}, " "),
			nil,
		},
		{
			"system drain with multiple ranks",
			"system drain --ranks 0,1,4",
			strings.Join([]string{
				printRequest(t, withSystem(
					withRanks(&control.SystemDrainReq{}, 0, 1, 4),
					"daos_server")),
			}, " "),
			nil,
		},
		{
			"system drain without ranks",
			"system drain",
			"",
			errNoRanks,
		},
		{
			"system reintegrate with multiple hosts",
			"system reintegrate --rank-hosts foo-[0,1,4]",
			strings.Join([]string{
				printRequest(t, withSystem(
					withHosts(&control.SystemDrainReq{Reint: true}, "foo-[0-1,4]"),
					"daos_server")),
			}, " "),
			nil,
		},
		{
			"system reintegrate with multiple ranks",
			"system reintegrate --ranks 0,1,4",
			strings.Join([]string{
				printRequest(t, withSystem(
					withRanks(&control.SystemDrainReq{Reint: true}, 0, 1, 4),
					"daos_server")),
			}, " "),
			nil,
		},
		{
			"system reintegrate without ranks",
			"system reint", // Verify alias is accepted.
			"",
			errNoRanks,
		},
		{
			"system cleanup with machine name",
			"system cleanup foo1",
			strings.Join([]string{
				printRequest(t, withSystem(&control.SystemCleanupReq{
					Machine: "foo1",
				}, "daos_server")),
			}, " "),
			nil,
		},
		{
			"system cleanup without machine name",
			"system cleanup -v",
			"",
			errors.New("not provided"),
		},
		{
			"system rebuild start",
			"system rebuild start",
			strings.Join([]string{
				printRequest(t, &control.SystemRebuildManageReq{
					OpCode: control.PoolRebuildOpCodeStart,
				}),
			}, " "),
			nil,
		},
		{
			"system rebuild start with force",
			"system rebuild start --force",
			"",
			errors.New("unknown flag"),
		},
		{
			"system rebuild stop",
			"system rebuild stop",
			strings.Join([]string{
				printRequest(t, &control.SystemRebuildManageReq{
					OpCode: control.PoolRebuildOpCodeStop,
				}),
			}, " "),
			nil,
		},
		{
			"system rebuild stop with force",
			"system rebuild stop --force",
			strings.Join([]string{
				printRequest(t, &control.SystemRebuildManageReq{
					OpCode: control.PoolRebuildOpCodeStop,
					Force:  true,
				}),
			}, " "),
			nil,
		},
		{
			"system self-heal evaluate",
			"system self-heal eval",
			strings.Join([]string{
				printRequest(t, &control.SystemSelfHealEvalReq{}),
			}, " "),
			nil,
		},
		{
			"leader query",
			"system leader-query",
			strings.Join([]string{
				printRequest(t, &control.LeaderQueryReq{}),
				printRequest(t, &control.LeaderQueryReq{}),
			}, " "),
			nil,
		},
		{
			"system list-pools with default config",
			"system list-pools",
			strings.Join([]string{
				printRequest(t, &control.ListPoolsReq{}),
			}, " "),
			nil,
		},
		{
			"system set-attr multi attributes",
			"system set-attr foo:bar,baz:qux",
			strings.Join([]string{
				printRequest(t, &control.SystemSetAttrReq{
					Attributes: map[string]string{
						"foo": "bar",
						"baz": "qux",
					},
				}),
			}, " "),
			nil,
		},
		{
			"system get-attr multi attributes",
			"system get-attr foo,baz",
			strings.Join([]string{
				printRequest(t, &control.SystemGetAttrReq{
					Keys: []string{"baz", "foo"},
				}),
			}, " "),
			nil,
		},
		{
			"system del-attr multi attributes",
			"system del-attr foo,baz",
			strings.Join([]string{
				printRequest(t, &control.SystemSetAttrReq{
					Attributes: map[string]string{
						"foo": "",
						"baz": "",
					},
				}),
			}, " "),
			nil,
		},
		{
			"system get-prop multi props",
			"system get-prop daos_system,daos_version",
			strings.Join([]string{
				printRequest(t, &control.SystemGetPropReq{
					Keys: []daos.SystemPropertyKey{
						daos.SystemPropertyDaosSystem,
						daos.SystemPropertyDaosVersion,
					},
				}),
			}, " "),
			nil,
		},
		{
			"Non-existent subcommand",
			"system quack",
			"",
			fmt.Errorf("Unknown command"),
		},
		{
			"Non-existent option",
			"system start --rank 0",
			"",
			errors.New("unknown flag `rank'"),
		},
	})
}

func TestDmg_leaderQueryCmd(t *testing.T) {
	for name, tc := range map[string]struct {
		ctlCfg *control.Config
		resp   *mgmtpb.LeaderQueryResp
		msErr  error
		expErr error
	}{
		"no config": {
			resp:   &mgmtpb.LeaderQueryResp{},
			expErr: errors.New("leader query failed: no configuration loaded"),
		},
		"success": {
			ctlCfg: &control.Config{},
			resp:   &mgmtpb.LeaderQueryResp{},
		},
		"ms failures": {
			ctlCfg: &control.Config{},
			resp:   &mgmtpb.LeaderQueryResp{},
			msErr:  errors.New("failed"),
			expErr: errors.New("failed"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					tc.msErr, tc.resp),
			})

			leaderQueryCmd := new(leaderQueryCmd)
			leaderQueryCmd.setInvoker(mi)
			leaderQueryCmd.SetLog(log)
			leaderQueryCmd.setConfig(tc.ctlCfg)

			gotErr := leaderQueryCmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

// TestDmg_systemStartCmd covers case where duplicate rank result is detected when constructing
// rank groups, this applies across start stop exclude and any other commands that receive rank
// results in response but the test case isn't run individually for all those commands that share
// the behavior.
func TestDmg_systemStartCmd(t *testing.T) {
	for name, tc := range map[string]struct {
		resp   *mgmtpb.SystemStartResp
		msErr  error
		expErr error
	}{
		"system start duplicate rank results": {
			resp: &mgmtpb.SystemStartResp{
				Results: []*sharedpb.RankResult{
					{
						Rank: 2, Action: "start",
						State: system.MemberStateReady.String(),
					},
					{
						Rank: 2, Action: "start",
						Errored: true, Msg: "uh oh",
						State: system.MemberStateErrored.String(),
					},
				},
			},
			expErr: errors.New("duplicate result for rank"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					tc.msErr, tc.resp),
			})

			startCmd := new(systemStartCmd)
			startCmd.setInvoker(mi)
			startCmd.SetLog(log)

			gotErr := startCmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

func TestDmg_systemRebuildOpCmd_execute(t *testing.T) {
	for name, tc := range map[string]struct {
		ctlCfg  *control.Config
		opCode  control.PoolRebuildOpCode
		force   bool
		verbose bool
		resp    *mgmtpb.SystemRebuildManageResp
		msErr   error
		expErr  error
		expInfo string
	}{
		"no config": {
			opCode: control.PoolRebuildOpCodeStop,
			expErr: errors.New("system rebuild stop failed: no configuration loaded"),
		},
		"ms failures": {
			ctlCfg: &control.Config{},
			resp:   &mgmtpb.SystemRebuildManageResp{},
			msErr:  errors.New("failed"),
			expErr: errors.New("failed"),
		},
		"no pools": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp:   &mgmtpb.SystemRebuildManageResp{},
			expInfo: `No pools in system.
Command completed successfully.
`,
		},
		"rebuild stop with DER_NONEXIST and real errors": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:     "pool_success",
						OpCode: uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_NONEXIST(-1005): The specified entity does not exist",
						Id:      "pool_notrebuilding",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "real error happened",
						Id:      "pool_failed",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expErr: errors.New("pool-rebuild stop failed on pool pool_failed: real error happened"),
			expInfo: `System-rebuild stop requested for 3 pools
- With active or finishing rebuild:  1 pool
- Without active rebuild:            1 pool
- Errors:                            1 pool
`,
		},
		"rebuild stop failed": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Errored: true,
						Msg:     "failed",
						Id:      "foo",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "failed",
						Id:      "bar",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Id:     "baz",
						OpCode: uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expErr: errors.New("pool-rebuild stop failed on pool foo: failed, pool-rebuild stop failed on pool bar: failed"),
			expInfo: `System-rebuild stop requested for 3 pools
- With active or finishing rebuild:  1 pool
- Errors:                            2 pools
`,
		},
		"rebuild start succeeded; verbose": {
			ctlCfg:  &control.Config{},
			opCode:  control.PoolRebuildOpCodeStart,
			verbose: true,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:     "foo",
						OpCode: uint32(control.PoolRebuildOpCodeStart),
					},
					{
						Id:     "bar",
						OpCode: uint32(control.PoolRebuildOpCodeStart),
					},
					{
						Id:     "baz",
						OpCode: uint32(control.PoolRebuildOpCodeStart),
					},
				},
			},
			expInfo: `System-rebuild start requested for 3 pools
- Successfully requested:            3 pools (foo, bar, baz)
Command completed successfully.
`,
		},
		"rebuild stop with only DER_NONEXIST; verbose": {
			ctlCfg:  &control.Config{},
			opCode:  control.PoolRebuildOpCodeStop,
			verbose: true,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Errored: true,
						Msg:     "DER_NONEXIST(-1005): The specified entity does not exist",
						Id:      "uuid1",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_NONEXIST(-1005): The specified entity does not exist",
						Id:      "uuid2",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_NONEXIST(-1005): The specified entity does not exist",
						Id:      "uuid3",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expInfo: `System-rebuild stop requested for 3 pools
- Without active rebuild:            3 pools (uuid1, uuid2, uuid3)
Command completed successfully.
`,
		},
		"rebuild stop with DER_BUSY - treated as success": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:     "pool1",
						OpCode: uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_BUSY(-1012): Device or resource busy",
						Id:      "pool2",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_BUSY(-1012): Device or resource busy",
						Id:      "pool3",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expInfo: `System-rebuild stop requested for 3 pools
- With active or finishing rebuild:  3 pools
Command completed successfully.
`,
		},
		"rebuild stop mixed DER_BUSY DER_NONEXIST and success": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Id:     "pool_success",
						OpCode: uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_BUSY(-1012): Device or resource busy",
						Id:      "pool_busy",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "DER_NONEXIST(-1005): The specified entity does not exist",
						Id:      "pool_norebuild",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expInfo: `System-rebuild stop requested for 3 pools
- With active or finishing rebuild:  2 pools
- Without active rebuild:            1 pool
Command completed successfully.
`,
		},
		"rebuild stop with DER_BUSY and real errors": {
			ctlCfg: &control.Config{},
			opCode: control.PoolRebuildOpCodeStop,
			resp: &mgmtpb.SystemRebuildManageResp{
				Results: []*mgmtpb.PoolRebuildManageResult{
					{
						Errored: true,
						Msg:     "DER_BUSY(-1012): Device or resource busy",
						Id:      "pool_busy",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
					{
						Errored: true,
						Msg:     "real error",
						Id:      "pool_error",
						OpCode:  uint32(control.PoolRebuildOpCodeStop),
					},
				},
			},
			expErr: errors.New("pool-rebuild stop failed on pool pool_error: real error"),
			expInfo: `System-rebuild stop requested for 2 pools
- With active or finishing rebuild:  1 pool
- Errors:                            1 pool
`,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					tc.msErr, tc.resp),
			})

			rbldCmd := new(systemRebuildOpCmd)
			rbldCmd.setInvoker(mi)
			rbldCmd.SetLog(log)
			rbldCmd.setConfig(tc.ctlCfg)
			rbldCmd.Verbose = tc.verbose

			gotErr := rbldCmd.execute(tc.opCode, tc.force)
			test.CmpErr(t, tc.expErr, gotErr)

			if tc.expInfo == "" {
				if strings.Contains(buf.String(), "INFO") {
					t.Fatalf("unexpected INFO log output printed, got:\n%s", buf.String())
				}
				return
			}

			gotInfo := extractInfoMessages(buf.String())
			if gotInfo != tc.expInfo {
				t.Fatalf("INFO output mismatch:\nexpected:\n%s\ngot:\n%s\nfull buffer:\n%s",
					tc.expInfo, gotInfo, buf.String())
			}
		})
	}
}

func TestDmg_systemSelfHealEvalCmd_execute(t *testing.T) {
	for name, tc := range map[string]struct {
		ctlCfg  *control.Config
		resp    *mgmtpb.DaosResp
		msErr   error
		expErr  error
		expInfo string
	}{
		"no config": {
			expErr: errors.New("system self-heal eval failed: no configuration loaded"),
		},
		"ms failures": {
			ctlCfg: &control.Config{},
			msErr:  errors.New("failed"),
			expErr: errors.New("failed"),
		},
		"success": {
			ctlCfg:  &control.Config{},
			resp:    &mgmtpb.DaosResp{},
			expInfo: "System self-heal eval request succeeded",
		},
		"daos error": {
			ctlCfg: &control.Config{},
			resp: &mgmtpb.DaosResp{
				Status: -1,
			},
			expErr: errors.New("DER_UNKNOWN"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					tc.msErr, tc.resp),
			})

			cmd := new(systemSelfHealEvalCmd)
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cmd.setConfig(tc.ctlCfg)

			gotErr := cmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

// TestDmg_systemReintegrateCmd_Results covers the per-pool summary of a system reintegrate, in
// particular that a pool whose reintegration is still being prepared is never reported as a
// success, and that drain is not affected.
func TestDmg_systemReintegrateCmd_Results(t *testing.T) {
	prepErrStr := func(id string) string {
		return fmt.Sprintf("nothing reintegrated on pool %s: %s", id, daos.ReintPreparing)
	}

	for name, tc := range map[string]struct {
		drain     bool
		resp      *mgmtpb.SystemDrainResp
		json      bool
		expErr    error
		expOut    []string
		expNotOut []string
	}{
		"two pools; one reintegrated, one still being prepared with no rank named": {
			resp: &mgmtpb.SystemDrainResp{
				Reint: true,
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      "p1",
						Results: []*sharedpb.RankResult{{Rank: 0}, {Rank: 1}},
						RankInfo: []*mgmtpb.PoolReintRankInfo{
							{
								Rank:   0,
								Mode:   mgmtpb.PoolReintRankInfo_INCREMENTAL,
								Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
							},
							{
								Rank:   1,
								Mode:   mgmtpb.PoolReintRankInfo_INCREMENTAL,
								Reason: mgmtpb.PoolReintRankInfo_SATISFIED,
							},
						},
						Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
					},
					{
						Id: "p2",
						Results: []*sharedpb.RankResult{
							{Rank: 0, Errored: true, Msg: "preparing"},
							{Rank: 1, Errored: true, Msg: "preparing"},
						},
						Preparing: true,
					},
				},
			},
			expErr: errors.New("system reintegrate failed: " + prepErrStr("p2")),
			expOut: []string{
				"p1   0-1   OK        -         incremental",
				"p2   0-1   PREPARING preparing -",
				"Pool p1: rebuild scheduled.",
				"Pool p2: reintegration is still being prepared. No pool map update " +
					"was committed by this request. Data preparation may " +
					"already be in progress. The pool cannot start it yet",
			},
			expNotOut: []string{"FAIL", "not ready yet", "nothing was changed", "started"},
		},
		"two pools; one reintegrated, one still being prepared; json": {
			resp: &mgmtpb.SystemDrainResp{
				Reint: true,
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      "p1",
						Results: []*sharedpb.RankResult{{Rank: 0}},
						RankInfo: []*mgmtpb.PoolReintRankInfo{
							{
								Rank: 0,
								Mode: mgmtpb.PoolReintRankInfo_NOT_APPLICABLE,
							},
						},
						Rebuild: mgmtpb.PoolReintResp_SCHEDULED,
					},
					{
						Id: "p2",
						Results: []*sharedpb.RankResult{
							{Rank: 0, Errored: true, Msg: "preparing"},
						},
						Preparing:      true,
						PreparingRanks: []uint32{0},
					},
				},
			},
			json:   true,
			expErr: errors.New("system reintegrate failed: " + prepErrStr("p2")),
			expOut: []string{
				`"mode": "not_applicable"`, `"rebuild": "scheduled"`,
				`"preparing": true`, `"preparing_ranks": [`,
				fmt.Sprintf(`"status": %d`, daos.MiscError),
			},
		},
		"two pools; one reintegrated, one still being prepared with no rank; json": {
			resp: &mgmtpb.SystemDrainResp{
				Reint: true,
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      "p1",
						Results: []*sharedpb.RankResult{{Rank: 0}},
						RankInfo: []*mgmtpb.PoolReintRankInfo{
							{
								Rank:   0,
								Mode:   mgmtpb.PoolReintRankInfo_FULL,
								Reason: mgmtpb.PoolReintRankInfo_Reason(99),
							},
						},
					},
					{
						Id: "p2",
						Results: []*sharedpb.RankResult{
							{Rank: 0, Errored: true, Msg: "preparing"},
						},
						Preparing: true,
					},
				},
			},
			json:   true,
			expErr: errors.New("system reintegrate failed: " + prepErrStr("p2")),
			// The list is there and empty, as for a pool request; a reason which this
			// version doesn't know is kept and doesn't lose the response.
			expOut: []string{
				`"reason": "99"`, `"preparing": true`, `"preparing_ranks": []`,
			},
		},
		"drain; output unchanged": {
			drain: true,
			resp: &mgmtpb.SystemDrainResp{
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      "p1",
						Results: []*sharedpb.RankResult{{Rank: 0}, {Rank: 1}},
					},
				},
			},
			expOut: []string{"Result Reason \n", "p1   0-1   OK     -"},
			expNotOut: []string{
				"Mode", "rebuild", "PREPARING", "preparing", "rank_info",
			},
		},
		"drain; json unchanged": {
			drain: true,
			resp: &mgmtpb.SystemDrainResp{
				Responses: []*mgmtpb.PoolRanksResp{
					{
						Id:      "p1",
						Results: []*sharedpb.RankResult{{Rank: 0}},
					},
				},
			},
			json:   true,
			expOut: []string{`"id": "p1"`, `"results": [`},
			expNotOut: []string{
				"mode", "rebuild", "preparing", "rank_info",
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001", nil, tc.resp),
			})

			reintCmd := new(systemReintegrateCmd)
			cmd := &reintCmd.systemDrainCmd
			cmd.setInvoker(mi)
			cmd.SetLog(log)
			cmd.setConfig(&control.Config{})
			if err := cmd.Ranks.UnmarshalFlag("0-1"); err != nil {
				t.Fatal(err)
			}
			var out bytes.Buffer
			if tc.json {
				cmd.EnableJSONOutput(&out, nil)
			}

			var gotErr error
			if tc.drain {
				gotErr = cmd.Execute(nil)
			} else {
				gotErr = reintCmd.Execute(nil)
			}
			test.CmpErr(t, tc.expErr, gotErr)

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
		})
	}
}

// TestDmg_systemEraseCmd_execute tests the execution behavior of system erase command
func TestDmg_systemEraseCmd_execute(t *testing.T) {
	for name, tc := range map[string]struct {
		resp    *mgmtpb.SystemEraseResp
		msErr   error
		expErr  error
		expInfo string
	}{
		"ms rpc failure": {
			msErr:  errors.New("rpc failed"),
			expErr: errors.New("rpc failed"),
		},
		"success with no errors": {
			resp:    &mgmtpb.SystemEraseResp{},
			expInfo: "System erase successful. System is now uninitialized and ready for 'dmg storage format'",
		},
		"uninitialized error from ms is now a genuine failure": {
			// The server drains its response before restarting (see
			// scheduleControlPlaneRestart()), the RPC is expected to always
			// return a clean response, so an uninitialized error is treated the
			// same as any other unexpected RPC failure.
			resp:   &mgmtpb.SystemEraseResp{},
			msErr:  system.ErrUninitialized,
			expErr: system.ErrUninitialized,
		},
		"success with rank results in await-format state but no ms err": {
			resp: &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:   0,
						Addr:   "10.0.0.1:10001",
						Action: "reset-format",
						State:  system.MemberStateAwaitFormat.String(),
					},
					{
						Rank:   1,
						Addr:   "10.0.0.1:10001",
						Action: "reset-format",
						State:  system.MemberStateAwaitFormat.String(),
					},
				},
			},
			expInfo: "System erase successful. System is now uninitialized and ready for 'dmg storage format'",
		},
		"failure with rank errors": {
			resp: &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:    0,
						Addr:    "10.0.0.1:10001",
						Action:  "reset-format",
						Errored: true,
						Msg:     "failed to reset rank",
						State:   system.MemberStateErrored.String(),
					},
				},
			},
			expErr: errors.New("failed rank 0"),
		},
		"failure with multiple rank errors": {
			resp: &mgmtpb.SystemEraseResp{
				Results: []*sharedpb.RankResult{
					{
						Rank:    0,
						Addr:    "10.0.0.1:10001",
						Action:  "reset-format",
						Errored: true,
						Msg:     "error on rank 0",
						State:   system.MemberStateErrored.String(),
					},
					{
						Rank:    1,
						Addr:    "10.0.0.1:10001",
						Action:  "reset-format",
						Errored: true,
						Msg:     "error on rank 1",
						State:   system.MemberStateErrored.String(),
					},
				},
			},
			expErr: errors.New("failed ranks 0-1"),
		},
		"failure with other error": {
			resp:   &mgmtpb.SystemEraseResp{},
			msErr:  errors.New("some other error"),
			expErr: errors.New("some other error"),
		},
		"nil response": {
			resp:    nil,
			expInfo: "System erase successful. System is now uninitialized and ready for 'dmg storage format'",
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					tc.msErr, tc.resp),
			})

			cmd := new(systemEraseCmd)
			cmd.setInvoker(mi)
			cmd.SetLog(log)

			gotErr := cmd.Execute(nil)
			test.CmpErr(t, tc.expErr, gotErr)

			if tc.expInfo == "" {
				if strings.Contains(buf.String(), "successful") {
					t.Fatalf("unexpected success message printed, got:\n%s", buf.String())
				}
				return
			}

			// Check if the success message is printed
			output := buf.String()
			if !strings.Contains(output, tc.expInfo) {
				t.Fatalf("expected info message not found:\nexpected substring:\n%s\ngot:\n%s",
					tc.expInfo, output)
			}
		})
	}
}

// TestDmg_systemEraseCmd_uninitialized_error_handling verifies that an uninitialized
// (or any other) error from the erase RPC is surfaced as a genuine failure.
// scheduleControlPlaneRestart() drains the response before restarting (see mgmt_system.go), the
// RPC is expected to always return cleanly, so no error from it should ever be treated as success.
// This is a regression test.
func TestDmg_systemEraseCmd_uninitialized_error_handling(t *testing.T) {
	for name, errorMsg := range map[string]string{
		"exact uninitialized error":   system.ErrUninitialized.Error(),
		"uninitialized wrapped error": errors.Wrap(system.ErrUninitialized, "wrapped").Error(),
		"other error":                 "some other error",
		"unavailable error":           "raft service unavailable",
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			testErr := errors.New(errorMsg)

			mi := control.NewMockInvoker(log, &control.MockInvokerConfig{
				UnaryResponse: control.MockMSResponse("10.0.0.1:10001",
					testErr, &mgmtpb.SystemEraseResp{}),
			})

			cmd := new(systemEraseCmd)
			cmd.setInvoker(mi)
			cmd.SetLog(log)

			gotErr := cmd.Execute(nil)
			if gotErr == nil {
				t.Fatalf("expected error for %q, but got success", errorMsg)
			}
		})
	}
}
