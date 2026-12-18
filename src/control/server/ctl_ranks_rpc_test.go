//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"
	"os"
	"path/filepath"
	"sync"
	"syscall"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/testing/protocmp"

	"github.com/daos-stack/daos/src/control/common"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	sharedpb "github.com/daos-stack/daos/src/control/common/proto/shared"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/events"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/server/config"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/server/storage"
	"github.com/daos-stack/daos/src/control/system"
)

var (
	// test aliases for member states
	msReady      = stateString(system.MemberStateReady)
	msStarting   = stateString(system.MemberStateStarting)
	msWaitFormat = stateString(system.MemberStateAwaitFormat)
	msStopping   = stateString(system.MemberStateStopping)
	msStopped    = stateString(system.MemberStateStopped)
	msErrored    = stateString(system.MemberStateErrored)

	defRankCmpOpts = append(test.DefaultCmpOpts(),
		protocmp.IgnoreFields(&sharedpb.RankResult{}, "msg"),
	)
)

func mockEvtEngineDied(t *testing.T) *events.RASEvent {
	t.Helper()
	return events.NewEngineDiedEvent("foo", 0, 0, 0, common.NormalExit, 1234)
}

// checkUnorderedRankResults fails if results slices contain any differing results,
// regardless of order. Ignore result "Msg" field as RankResult.Msg generation
// is tested separately in TestServer_CtlSvc_DrespToRankResult unit tests.
func checkUnorderedRankResults(t *testing.T, expResults, gotResults []*sharedpb.RankResult) {
	t.Helper()

	test.AssertEqual(t, len(gotResults), len(expResults), "number of rank results")
	for _, exp := range expResults {
		rank := exp.Rank
		match := false
		for _, got := range gotResults {
			if got.Rank == exp.Rank {
				if diff := cmp.Diff(exp, got, defRankCmpOpts...); diff != "" {
					t.Fatalf("unexpected result: %s", diff)
				}
				match = true
			}
		}
		if !match {
			t.Fatalf("unmatched result for rank %d", rank)
		}
	}
}

func TestServer_CtlSvc_PrepShutdownRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		missingSB        bool
		instancesStopped bool
		req              *ctlpb.RanksReq
		drpcRet          error
		junkResp         bool
		drpcResps        []proto.Message
		responseDelay    time.Duration
		ctxTimeout       time.Duration
		ctxCancel        time.Duration
		expResults       []*sharedpb.RankResult
		expErr           error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"no ranks specified": {
			req:    &ctlpb.RanksReq{},
			expErr: errors.New("no ranks specified in request"),
		},
		"missing superblock": {
			req:       &ctlpb.RanksReq{Ranks: "0-3"},
			missingSB: true,
			// no results as rank cannot be read from superblock
			expResults: []*sharedpb.RankResult{},
		},
		"instances stopped already": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: -1},
				&mgmtpb.DaosResp{Status: -1},
			},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopped},
			},
		},
		"dRPC resp fails": {
			req:     &ctlpb.RanksReq{Ranks: "0-3"},
			drpcRet: errors.New("call failed"),
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: 0},
				&mgmtpb.DaosResp{Status: 0},
			},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msErrored, Errored: true},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"dRPC resp junk": {
			req:      &ctlpb.RanksReq{Ranks: "0-3"},
			junkResp: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msErrored, Errored: true},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"context timeout": { // dRPC req-resp duration > parent context timeout
			req:           &ctlpb.RanksReq{Ranks: "0-3"},
			responseDelay: 40 * time.Millisecond,
			ctxTimeout:    10 * time.Millisecond,
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: 0},
				&mgmtpb.DaosResp{Status: 0},
			},
			expErr: context.DeadlineExceeded,
		},
		"context cancel": { // dRPC req-resp duration > when parent context is canceled
			req:           &ctlpb.RanksReq{Ranks: "0-3"},
			responseDelay: 40 * time.Millisecond,
			ctxCancel:     10 * time.Millisecond,
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: 0},
				&mgmtpb.DaosResp{Status: 0},
			},
			expErr: context.Canceled,
		},
		"unsuccessful call": {
			req: &ctlpb.RanksReq{Ranks: "0-3"},
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: -1},
				&mgmtpb.DaosResp{Status: -1},
			},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msErrored, Errored: true},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"successful call": {
			req: &ctlpb.RanksReq{Ranks: "0-3"},
			drpcResps: []proto.Message{
				&mgmtpb.DaosResp{Status: 0},
				&mgmtpb.DaosResp{Status: 0},
			},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: stateString(system.MemberStateStopping)},
				{Rank: 2, State: stateString(system.MemberStateStopping)},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(1),
				engine.MockConfig().WithTargetCount(1),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)
			for i, e := range svc.harness.instances {
				srv := e.(*EngineInstance)
				if tc.missingSB {
					srv._superblock = nil
					continue
				}

				setupTestEngine(t, srv, uint32(i+1), tc.instancesStopped)

				cfg := new(mockDrpcClientConfig)
				if tc.drpcRet != nil {
					cfg.setSendMsgResponse(drpc.Status_FAILURE, nil, nil)
				} else if tc.junkResp {
					cfg.setSendMsgResponse(drpc.Status_SUCCESS, makeBadBytes(42), nil)
				} else if len(tc.drpcResps) > i {
					rb, _ := proto.Marshal(tc.drpcResps[i])
					cfg.setSendMsgResponse(drpc.Status_SUCCESS, rb, tc.expErr)

					if tc.responseDelay != time.Duration(0) {
						cfg.setResponseDelay(tc.responseDelay)
					}
				}
				srv.getDrpcClientFn = func(s string) drpc.DomainSocketClient {
					return newMockDrpcClient(cfg)
				}
			}

			var cancel context.CancelFunc
			ctx := test.Context(t)
			if tc.ctxTimeout != 0 {
				ctx, cancel = context.WithTimeout(ctx, tc.ctxTimeout)
				defer cancel()
			} else if tc.ctxCancel != 0 {
				ctx, cancel = context.WithCancel(ctx)
				go func() {
					<-time.After(tc.ctxCancel)
					cancel()
				}()
			}

			gotResp, gotErr := svc.PrepShutdownRanks(ctx, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			// order of results nondeterministic as dPrepShutdown run async
			checkUnorderedRankResults(t, tc.expResults, gotResp.Results)
		})
	}
}

func TestServer_CtlSvc_StopRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		missingSB         bool
		engineCount       int
		instancesStopped  bool
		instancesHeld     bool
		instancesDontStop bool
		stuckInstances    map[uint32]bool
		req               *ctlpb.RanksReq
		signal            os.Signal
		expSignalsSent    map[uint32]os.Signal
		expResults        []*sharedpb.RankResult
		expErr            error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"no ranks specified": {
			req:    &ctlpb.RanksReq{},
			expErr: errors.New("no ranks specified in request"),
		},
		"missing superblock": {
			req:       &ctlpb.RanksReq{Ranks: "0-3"},
			missingSB: true,
			// no results as rank cannot be read from superblock
			expResults: []*sharedpb.RankResult{},
		},
		"missing ranks": {
			req:        &ctlpb.RanksReq{Ranks: "0,3"},
			expResults: []*sharedpb.RankResult{},
		},
		"instances successfully stopped": {
			req:            &ctlpb.RanksReq{Ranks: "0-3"},
			expSignalsSent: map[uint32]os.Signal{0: syscall.SIGINT, 1: syscall.SIGINT},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopped},
			},
		},
		"instances successfully stopped with force": {
			req:            &ctlpb.RanksReq{Ranks: "0-3", Force: true},
			expSignalsSent: map[uint32]os.Signal{0: syscall.SIGKILL, 1: syscall.SIGKILL},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopped},
			},
		},
		"instances still running": {
			req:               &ctlpb.RanksReq{Ranks: "0-3"},
			expSignalsSent:    map[uint32]os.Signal{0: syscall.SIGINT, 1: syscall.SIGINT},
			instancesDontStop: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopping},
				{Rank: 2, State: msStopping},
			},
		},
		"one instance still running": {
			req:            &ctlpb.RanksReq{Ranks: "0-3"},
			expSignalsSent: map[uint32]os.Signal{0: syscall.SIGINT, 1: syscall.SIGINT},
			stuckInstances: map[uint32]bool{1: true},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopping},
			},
		},
		"instances already stopped": { // successful result for kill
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopped},
			},
		},
		"single instance already stopped": {
			req:              &ctlpb.RanksReq{Ranks: "1"},
			instancesStopped: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
			},
		},
		"instances held": {
			req:           &ctlpb.RanksReq{Ranks: "0-3"},
			instancesHeld: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStopped},
				{Rank: 2, State: msStopped},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			var signalsSent sync.Map

			if tc.engineCount == 0 {
				tc.engineCount = maxEngines
			}

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(1),
				engine.MockConfig().WithTargetCount(1),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)

			ctx, outerCancel := context.WithCancel(test.Context(t))
			t.Cleanup(outerCancel)

			ps := events.NewPubSub(ctx, log)
			defer ps.Close()
			svc.events = ps

			subscriber := newMockSubscriber(1)
			svc.events.Subscribe(events.RASTypeStateChange, subscriber)

			for i, e := range svc.harness.instances {
				ei := e.(*EngineInstance)
				if tc.missingSB {
					ei._superblock = nil
					continue
				}

				trc := &engine.TestRunnerConfig{}
				if !tc.instancesStopped && !tc.instancesHeld {
					trc.Running.SetTrue()
					ei.ready.SetTrue()
				}
				if tc.instancesHeld {
					ei.onAwaitStart = func() {}
					ei.waitStart.SetTrue()
				}
				trc.SignalCb = func(idx uint32, sig os.Signal) {
					signalsSent.Store(idx, sig)
					if tc.instancesDontStop || tc.stuckInstances[idx] {
						return
					}
					// simulate process exit which will call onInstanceExit handlers
					ei.handleExit(ctx, 0, common.NormalExit)
					// set false on test runner so IsStarted on engine returns false
					ei.runner.(*engine.TestRunner).GetRunnerConfig().Running.SetFalse()
					log.Debugf("mock handling signal %v on engine %d", sig, idx)
				}
				ei.runner = engine.NewTestRunner(trc, engine.MockConfig())
				ei.setIndex(uint32(i))

				ei._superblock.Rank = new(ranklist.Rank)
				*ei._superblock.Rank = ranklist.Rank(i + 1)

				ei.OnInstanceExit(createPublishInstanceExitFunc(ei, svc.events.Publish, "foo"))
			}

			gotResp, gotErr := svc.StopRanks(ctx, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, 0, len(subscriber.getRx()), "number of events published")

			if diff := cmp.Diff(tc.expResults, gotResp.Results, defRankCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got)\n%s\n", diff)
			}

			var numSignalsSent int
			signalsSent.Range(func(_, _ interface{}) bool {
				numSignalsSent++
				return true
			})
			test.AssertEqual(t, len(tc.expSignalsSent), numSignalsSent, "number of signals sent")

			for expKey, expValue := range tc.expSignalsSent {
				value, found := signalsSent.Load(expKey)
				if !found {
					t.Fatalf("rank %d was not sent %s signal", expKey, expValue)
				}
				if diff := cmp.Diff(expValue, value); diff != "" {
					t.Fatalf("unexpected signals sent (-want, +got):\n%s\n", diff)
				}
			}
		})
	}
}

func TestServer_CtlSvc_ResetFormatRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		missingSB        bool
		engineCount      int
		instancesStarted bool
		instancesHeld    bool
		startFails       bool
		req              *ctlpb.RanksReq
		timeout          time.Duration
		expResults       []*sharedpb.RankResult
		expErr           error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"no ranks specified": {
			req:    &ctlpb.RanksReq{},
			expErr: errors.New("no ranks specified in request"),
		},
		"missing superblock": {
			req:       &ctlpb.RanksReq{Ranks: "0-3"},
			missingSB: true,
			// no results as rank can't be read from superblock
			expResults: []*sharedpb.RankResult{},
		},
		"instances already started": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStarted: true,
			expErr:           FaultInstancesNotStopped("reset format", 1),
		},
		"instances awaiting start go back to wait format": {
			req:           &ctlpb.RanksReq{Ranks: "0-3"},
			instancesHeld: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msWaitFormat},
				{Rank: 2, State: msWaitFormat},
			},
		},
		"instances reach wait format": {
			req: &ctlpb.RanksReq{Ranks: "0-3"},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msWaitFormat},
				{Rank: 2, State: msWaitFormat},
			},
		},
		"instances stay stopped": {
			req:        &ctlpb.RanksReq{Ranks: "0-3"},
			startFails: true,
			timeout:    time.Second,
			expErr:     errors.New("deadline exceeded"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.engineCount == 0 {
				tc.engineCount = maxEngines
			}

			ctx, outerCancel := context.WithCancel(test.Context(t))
			t.Cleanup(outerCancel)
			if tc.timeout != time.Duration(0) {
				t.Logf("timeout of %s being applied", tc.timeout)
				inner, cancel := context.WithTimeout(ctx, tc.timeout)
				defer cancel()
				ctx = inner
			}

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().
					WithTargetCount(1).
					WithStorage(
						storage.NewTierConfig().
							WithStorageClass("ram"),
					),
				engine.MockConfig().
					WithTargetCount(1).
					WithStorage(
						storage.NewTierConfig().
							WithStorageClass("ram"),
					),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)

			for i, e := range svc.harness.instances {
				ei := e.(*EngineInstance)
				if tc.missingSB {
					ei._superblock = nil
					continue
				}

				engineCfg := cfg.Engines[i]

				testDir, cleanup := test.CreateTestDir(t)
				defer cleanup()
				engineCfg.Storage.Tiers[0].Scm.MountPoint = testDir

				trc := &engine.TestRunnerConfig{}
				if tc.instancesStarted {
					trc.Running.SetTrue()
					ei.ready.SetTrue()
				}
				ei.onAwaitStart = func() {}
				ei.waitStart.Store(tc.instancesHeld)
				if !tc.startFails {
					ei.waitFormat.SetTrue()
				}

				ei.runner = engine.NewTestRunner(trc, engineCfg)
				ei.setIndex(uint32(i))

				cfg, err := ei.storage.GetScmConfig()
				if err != nil {
					t.Fatal(err)
				}
				t.Logf("scm dir: %s", cfg.Scm.MountPoint)
				superblock := &Superblock{
					Version: superblockVersion,
					UUID:    test.MockUUID(),
					System:  "test",
				}
				superblock.Rank = new(ranklist.Rank)
				*superblock.Rank = ranklist.Rank(i + 1)
				ei.setSuperblock(superblock)
				if err := ei.WriteSuperblock(); err != nil {
					t.Fatal(err)
				}

				// Unblock requestStart() called from ResetFormatRanks() by reading
				// from startRequested channel.
				go func(s *EngineInstance, startFails bool) {
					select {
					case <-ctx.Done():
					case <-s.startRequested:
					}
				}(ei, tc.startFails)
			}

			gotResp, gotErr := svc.ResetFormatRanks(ctx, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResults, gotResp.Results, defRankCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got)\n%s\n", diff)
			}
		})
	}
}

// TestServer_CtlSvc_ResetFormatRanks_ControlMetadata verifies ResetFormatRanks()'s
// per-engine control-metadata scoping.
func TestServer_CtlSvc_ResetFormatRanks_ControlMetadata(t *testing.T) {
	for name, tc := range map[string]struct {
		ranks             string
		expEngine0Removed bool
		expEngine1Removed bool
	}{
		"partial rank set only removes the targeted engine's subdirectory": {
			ranks:             "2",
			expEngine0Removed: false,
			expEngine1Removed: true,
		},
		"full rank set removes both engines' subdirectories": {
			ranks:             "1-2",
			expEngine0Removed: true,
			expEngine1Removed: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			testDir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			mdCfg := storage.ControlMetadata{Path: filepath.Join(testDir, "md")}

			// Pre-create the shared control_raft directory (as used by the MS
			// replica's raft DB, see cfgGetRaftDir()) and each engine's own
			// metadata subdirectory, each with a marker file so that removal
			// can be detected precisely.
			raftDir := filepath.Join(mdCfg.Directory(), "control_raft")
			engineDirs := []string{mdCfg.EngineDirectory(0), mdCfg.EngineDirectory(1)}
			for _, dir := range append([]string{raftDir}, engineDirs...) {
				if err := os.MkdirAll(dir, 0755); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(filepath.Join(dir, "marker"), []byte("x"), 0644); err != nil {
					t.Fatal(err)
				}
			}

			ctx, cancel := context.WithCancel(test.Context(t))
			defer cancel()

			cs := &ControlService{
				StorageControlService: StorageControlService{
					log:     log,
					storage: storage.MockProvider(log, 0, &storage.Config{ControlMetadata: mdCfg}, nil, nil, nil, nil),
				},
				harness: NewEngineHarness(log),
				events:  events.NewPubSub(ctx, log),
			}
			t.Cleanup(cs.Close)

			for i := 0; i < 2; i++ {
				storProv := storage.MockProvider(log, i,
					&storage.Config{ControlMetadata: mdCfg},
					nil, nil, nil, nil)
				ei := NewEngineInstance(log, storProv, nil, engine.NewTestRunner(&engine.TestRunnerConfig{}, engine.MockConfig()), nil)

				superblock := &Superblock{
					Version: superblockVersion,
					UUID:    test.MockUUID(),
					System:  "test",
				}
				superblock.Rank = new(ranklist.Rank)
				*superblock.Rank = ranklist.Rank(i + 1)
				ei.setSuperblock(superblock)
				ei.waitFormat.SetTrue()

				// Unblock requestStart() called from ResetFormatRanks() by
				// reading from the startRequested channel.
				go func(s *EngineInstance) {
					select {
					case <-ctx.Done():
					case <-s.startRequested:
					}
				}(ei)

				if err := cs.harness.AddInstance(ei); err != nil {
					t.Fatal(err)
				}
			}

			req := &ctlpb.RanksReq{Ranks: tc.ranks}
			if _, err := cs.ResetFormatRanks(ctx, req); err != nil {
				t.Fatalf("unexpected error: %s", err)
			}

			checkDir := func(dir string, expRemoved bool) {
				t.Helper()
				_, err := os.Stat(dir)
				removed := os.IsNotExist(err)
				if err != nil && !os.IsNotExist(err) {
					t.Fatalf("unexpected stat error for %q: %s", dir, err)
				}
				if removed != expRemoved {
					t.Fatalf("dir %q: expected removed=%v, got removed=%v", dir, expRemoved, removed)
				}
			}
			checkDir(engineDirs[0], tc.expEngine0Removed)
			checkDir(engineDirs[1], tc.expEngine1Removed)
			checkDir(raftDir, false) // control_raft must never be touched by this RPC
		})
	}
}

func TestServer_withAnswerGrace(t *testing.T) {
	for name, tc := range map[string]struct {
		callerTimeout time.Duration
		callerGone    bool
		expDeadline   bool
		expTimedOut   bool
		expGone       error
	}{
		"no deadline": {},
		"deadline": {
			callerTimeout: control.AnswerGrace + time.Hour,
			expDeadline:   true,
		},
		"time has run out": {
			callerTimeout: control.AnswerGrace,
			expDeadline:   true,
			expTimedOut:   true,
		},
		"caller gone": {
			callerTimeout: control.AnswerGrace + time.Hour,
			callerGone:    true,
			expDeadline:   true,
			expGone:       context.Canceled,
		},
	} {
		t.Run(name, func(t *testing.T) {
			parent, cancelParent := context.WithCancel(test.Context(t))
			defer cancelParent()
			if tc.callerTimeout != 0 {
				var cancel context.CancelFunc
				parent, cancel = context.WithTimeout(parent, tc.callerTimeout)
				defer cancel()
			}

			ctx, cancel := withAnswerGrace(parent)
			defer cancel()
			if tc.callerGone {
				cancelParent()
			}
			if tc.expTimedOut || tc.callerGone {
				<-ctx.Done()
			}

			deadline, hasDeadline := ctx.Deadline()
			test.AssertEqual(t, tc.expDeadline, hasDeadline, "deadline")
			if hasDeadline {
				callerDeadline, _ := parent.Deadline()
				test.AssertEqual(t, control.AnswerGrace, callerDeadline.Sub(deadline), "grace")
			}
			test.AssertEqual(t, tc.expTimedOut, timedOut(ctx), "timed out")
			test.CmpErr(t, tc.expGone, callerGone(ctx))
		})
	}
}

func TestServer_CtlSvc_StartRanks(t *testing.T) {
	for name, tc := range map[string]struct {
		missingSB        bool
		engineCount      int
		instancesStopped bool
		instancesHeld    bool
		startFails       bool
		notReady         bool
		exitAfterLaunch  bool
		failsRunning     bool
		failingInstances map[uint32]bool
		callerGivesUp    bool
		req              *ctlpb.RanksReq
		timeout          time.Duration
		expResults       []*sharedpb.RankResult
		expErr           error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"no ranks specified": {
			req:    &ctlpb.RanksReq{},
			expErr: errors.New("no ranks specified in request"),
		},
		"missing superblock": {
			req:       &ctlpb.RanksReq{Ranks: "0-3"},
			missingSB: true,
			// no results as rank cannot be read from superblock
			expResults: []*sharedpb.RankResult{},
		},
		"missing ranks": {
			req:        &ctlpb.RanksReq{Ranks: "0,3"},
			expResults: []*sharedpb.RankResult{},
		},
		"one instance fails to start": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			failingInstances: map[uint32]bool{1: true},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msReady},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"instances already started": {
			req: &ctlpb.RanksReq{Ranks: "0-3"},
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msReady},
				{Rank: 2, State: msReady},
			},
		},
		"instances get started": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msReady},
				{Rank: 2, State: msReady},
			},
		},
		"instances not started in time": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			timeout:          time.Second,
			instancesStopped: true,
			startFails:       true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStarting},
				{Rank: 2, State: msStarting},
			},
		},
		"instances fail while their process still runs": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			failsRunning:     true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msErrored, Errored: true},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"caller gives up": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			notReady:         true,
			callerGivesUp:    true,
			expErr:           context.Canceled,
		},
		"instances exit after launch": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			exitAfterLaunch:  true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msErrored, Errored: true},
				{Rank: 2, State: msErrored, Errored: true},
			},
		},
		"instances not ready by the deadline": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			timeout:          time.Second,
			instancesStopped: true,
			notReady:         true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msStarting},
				{Rank: 2, State: msStarting},
			},
		},
		"held instances get released": {
			req:              &ctlpb.RanksReq{Ranks: "0-3"},
			instancesStopped: true,
			instancesHeld:    true,
			expResults: []*sharedpb.RankResult{
				{Rank: 1, State: msReady},
				{Rank: 2, State: msReady},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.engineCount == 0 {
				tc.engineCount = maxEngines
			}

			ctx, outerCancel := context.WithCancel(test.Context(t))
			t.Cleanup(outerCancel)
			if tc.timeout != time.Duration(0) {
				t.Logf("timeout of %s being applied", tc.timeout)
				inner, cancel := withCallerTimeout(ctx, tc.timeout)
				defer cancel()
				ctx = inner
			}

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(1),
				engine.MockConfig().WithTargetCount(1),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)
			// The goroutines below can outlive the subtest, so they do not read tc.
			failing, exits, notReady := tc.failingInstances, tc.exitAfterLaunch, tc.notReady
			failsRunning := tc.failsRunning
			stopped := tc.instancesStopped

			for i, e := range svc.harness.instances {
				srv := e.(*EngineInstance)
				if tc.missingSB {
					srv._superblock = nil
					continue
				}

				trc := &engine.TestRunnerConfig{}
				trc.Running.Store(!tc.instancesStopped)
				srv.ready.Store(!tc.instancesStopped)
				srv.runner = engine.NewTestRunner(trc, engine.MockConfig())
				srv.setIndex(uint32(i))

				srv._superblock.Rank = new(ranklist.Rank)
				*srv._superblock.Rank = ranklist.Rank(i + 1)

				srv.onAwaitStart = func() {}
				srv.waitStart.Store(tc.instancesHeld)

				// mimic srv.run, launch on startLoop rx
				go func(ctx context.Context, s *EngineInstance, held, startFails bool) {
					if held {
						if err := s.awaitStart(ctx); err != nil {
							return
						}
					} else {
						select {
						case <-ctx.Done():
							return
						case <-s.startRequested:
							s.beginRun()
						}
					}
					t.Logf("instance %d: start signal received", s.Index())
					if failing[s.Index()] {
						s.handleExit(ctx, 0, errors.New("exit status 1"))
						return
					}
					if startFails || !stopped {
						return
					}

					if _, err := s.runner.Start(ctx); err != nil {
						t.Logf("failed to start runner: %s", err)
					}
					if exits {
						time.Sleep(instanceUpdateDelay)
						s.runner.(*engine.TestRunner).GetRunnerConfig().Running.SetFalse()
						s.handleExit(ctx, 0, errors.New("exit status 1"))
						return
					}
					if failsRunning {
						// A refused join is recorded before the engine is gone.
						s.handleExit(ctx, 0, errors.New("join refused"))
						return
					}
					s.ready.Store(!notReady)
				}(ctx, srv, tc.instancesHeld, tc.startFails)
			}

			if tc.callerGivesUp {
				time.AfterFunc(instanceUpdateDelay, outerCancel)
			}
			gotResp, gotErr := svc.StartRanks(ctx, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResults, gotResp.Results, defRankCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got)\n%s\n", diff)
			}
		})
	}
}

func TestServer_CtlSvc_StartEngines(t *testing.T) {
	for name, tc := range map[string]struct {
		instancesStopped     bool
		instancesHeld        bool
		instancesAwaitFormat bool
		startFails           bool
		notReady             bool
		exitAfterLaunch      bool
		exitErr              error
		staleExitErr         error
		req                  *ctlpb.StartEnginesReq
		timeout              time.Duration
		expResults           []*ctlpb.EngineResult
		expErr               error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"instances already started": {
			req: &ctlpb.StartEnginesReq{},
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msReady, Uuid: test.MockUUID(0)},
				{Index: 1, State: msReady, Uuid: test.MockUUID(1)},
			},
		},
		"instances get started": {
			req:              &ctlpb.StartEnginesReq{},
			instancesStopped: true,
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msReady, Uuid: test.MockUUID(0)},
				{Index: 1, State: msReady, Uuid: test.MockUUID(1)},
			},
		},
		"held instances get released": {
			req:              &ctlpb.StartEnginesReq{},
			instancesStopped: true,
			instancesHeld:    true,
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msReady, Uuid: test.MockUUID(0)},
				{Index: 1, State: msReady, Uuid: test.MockUUID(1)},
			},
		},
		"instances awaiting format are reported, not started": {
			req:                  &ctlpb.StartEnginesReq{},
			instancesStopped:     true,
			instancesAwaitFormat: true,
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msWaitFormat},
				{Index: 1, State: msWaitFormat},
			},
		},
		"instances not started in time": {
			req:              &ctlpb.StartEnginesReq{},
			timeout:          time.Second,
			instancesStopped: true,
			startFails:       true,
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msStarting, Uuid: test.MockUUID(0)},
				{Index: 1, State: msStarting, Uuid: test.MockUUID(1)},
			},
		},
		"engine that exits is reported without waiting": {
			req:              &ctlpb.StartEnginesReq{},
			timeout:          10 * time.Second,
			instancesStopped: true,
			exitErr:          errors.New("exit status 1"),
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msErrored, Error: "exit status 1", Uuid: test.MockUUID(0)},
				{Index: 1, State: msErrored, Error: "exit status 1", Uuid: test.MockUUID(1)},
			},
		},
		"engine that exits after launch is reported": {
			req:              &ctlpb.StartEnginesReq{},
			instancesStopped: true,
			exitAfterLaunch:  true,
			exitErr:          errors.New("exit status 1"),
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msErrored, Error: "exit status 1", Uuid: test.MockUUID(0)},
				{Index: 1, State: msErrored, Error: "exit status 1", Uuid: test.MockUUID(1)},
			},
		},
		"engines not ready by the deadline": {
			req:              &ctlpb.StartEnginesReq{},
			timeout:          time.Second,
			instancesStopped: true,
			notReady:         true,
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msStarting, Uuid: test.MockUUID(0)},
				{Index: 1, State: msStarting, Uuid: test.MockUUID(1)},
			},
		},
		"earlier exit does not fail a new start": {
			req:              &ctlpb.StartEnginesReq{},
			instancesStopped: true,
			staleExitErr:     errors.New("exit status 1"),
			expResults: []*ctlpb.EngineResult{
				{Index: 0, State: msReady, Uuid: test.MockUUID(0)},
				{Index: 1, State: msReady, Uuid: test.MockUUID(1)},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			ctx, outerCancel := context.WithCancel(test.Context(t))
			t.Cleanup(outerCancel)
			if tc.timeout != time.Duration(0) {
				inner, cancel := withCallerTimeout(ctx, tc.timeout)
				defer cancel()
				ctx = inner
			}

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(1),
				engine.MockConfig().WithTargetCount(1),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)
			// The goroutines below can outlive the subtest, so they do not read tc.
			exits, notReady := tc.exitAfterLaunch, tc.notReady
			stopped := tc.instancesStopped

			for i, e := range svc.harness.instances {
				srv := e.(*EngineInstance)

				trc := &engine.TestRunnerConfig{}
				trc.Running.Store(!tc.instancesStopped)
				srv.ready.Store(!tc.instancesStopped)
				srv.runner = engine.NewTestRunner(trc, engine.MockConfig())
				srv.setIndex(uint32(i))
				srv.onAwaitStart = func() {}
				srv.waitStart.Store(tc.instancesHeld)
				srv.waitFormat.Store(tc.instancesAwaitFormat)
				srv._lastErr = tc.staleExitErr
				if !tc.instancesAwaitFormat {
					srv.setSuperblock(&Superblock{UUID: test.MockUUID(int32(i))})
				}

				go func(ctx context.Context, s *EngineInstance, held, startFails bool, exitErr error) {
					if held {
						if err := s.awaitStart(ctx); err != nil {
							return
						}
					} else {
						select {
						case <-ctx.Done():
							return
						case <-s.startRequested:
							s.beginRun()
						}
					}
					if exitErr != nil && !exits {
						s.handleExit(ctx, 0, exitErr)
						return
					}
					if startFails || !stopped {
						return
					}

					if _, err := s.runner.Start(ctx); err != nil {
						t.Logf("failed to start runner: %s", err)
					}
					if exits {
						time.Sleep(instanceUpdateDelay)
						s.runner.(*engine.TestRunner).GetRunnerConfig().Running.SetFalse()
						s.handleExit(ctx, 0, exitErr)
						return
					}
					s.ready.Store(!notReady)
				}(ctx, srv, tc.instancesHeld, tc.startFails, tc.exitErr)
			}

			gotResp, gotErr := svc.StartEngines(ctx, tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResults, gotResp.Results, defRankCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got)\n%s\n", diff)
			}
		})
	}
}

func TestServer_updateSetEngineLogMasksReq(t *testing.T) {
	for name, tc := range map[string]struct {
		req           ctlpb.SetLogMasksReq
		cfgMasks      string
		cfgStreams    string
		cfgSubsystems string
		expMasks      string
		expStreams    string
		expSubsystems string
		expErr        error
	}{
		"empty masks string in request; reset not set in request": {
			expErr: errors.New("empty log masks in request"),
		},
		"empty masks string in request; no configured log mask": {
			req: ctlpb.SetLogMasksReq{
				ResetMasks: true,
			},
			expErr: errors.New("empty log masks in config"),
		},
		"empty masks string in request; configured log mask": {
			req: ctlpb.SetLogMasksReq{
				Masks:      "DEBUG",
				ResetMasks: true,
			},
			cfgMasks: "ERR",
			expMasks: "ERR",
		},
		"masks specified in request": {
			req: ctlpb.SetLogMasksReq{
				Masks: "DEBUG",
			},
			cfgMasks: "ERR",
			expMasks: "DBUG",
		},
		"all values specified in request": {
			req: ctlpb.SetLogMasksReq{
				Masks:      "DEBUG",
				Streams:    "MGMT",
				Subsystems: "MISC",
			},
			expMasks:   "ERR,MISC=DBUG",
			expStreams: "MGMT",
		},
		"reset all masks; simple": {
			req: ctlpb.SetLogMasksReq{
				Masks:           "DEBUG",
				Streams:         "MGMT",
				Subsystems:      "MISC",
				ResetMasks:      true,
				ResetStreams:    true,
				ResetSubsystems: true,
			},
			cfgMasks:      "ERR",
			cfgStreams:    "md",
			cfgSubsystems: "misc",
			expMasks:      "ERR",
			expStreams:    "md",
		},
		"reset all masks; complex": {
			req: ctlpb.SetLogMasksReq{
				ResetMasks:      true,
				ResetStreams:    true,
				ResetSubsystems: true,
			},
			cfgMasks:   "info,dtx=debug,vos=debug,object=debug",
			cfgStreams: "io,epc",
			expMasks:   "INFO,dtx=DBUG,vos=DBUG,object=DBUG",
			expStreams: "io,epc",
		},
	} {
		t.Run(name, func(t *testing.T) {
			cfg := engine.MockConfig().
				WithLogMask(tc.cfgMasks).
				WithLogStreams(tc.cfgStreams).
				WithLogSubsystems(tc.cfgSubsystems)

			gotErr := updateSetLogMasksReq(cfg, &tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expMasks, tc.req.Masks); diff != "" {
				t.Fatalf("unexpected masks: %s", diff)
			}
			if diff := cmp.Diff(tc.expStreams, tc.req.Streams); diff != "" {
				t.Fatalf("unexpected streams: %s", diff)
			}
			if diff := cmp.Diff(tc.expSubsystems, tc.req.Subsystems); diff != "" {
				t.Fatalf("unexpected subsystems: %s", diff)
			}
		})
	}
}

func TestServer_CtlSvc_SetEngineLogMasks(t *testing.T) {
	for name, tc := range map[string]struct {
		missingRank      bool
		instancesStopped bool
		cfgLogMask       string
		req              *ctlpb.SetLogMasksReq
		drpcRet          error
		junkResp         bool
		drpcResps        []proto.Message
		responseDelay    time.Duration
		expResp          *ctlpb.SetLogMasksResp
		expErr           error
	}{
		"nil request": {
			expErr: errors.New("nil request"),
		},
		"empty masks string in request; configured log mask": {
			cfgLogMask: "DEBUG",
			req: &ctlpb.SetLogMasksReq{
				ResetMasks: true,
			},
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{
					"validate response: dRPC returned no response",
					"validate response: dRPC returned no response",
				},
			},
		},
		"instances stopped": {
			req:              &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			instancesStopped: true,
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{
					FaultDataPlaneNotStarted.Error(),
					FaultDataPlaneNotStarted.Error(),
				},
			},
		},
		"dRPC resp fails": {
			req:     &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			drpcRet: errors.New("call failed"),
			drpcResps: []proto.Message{
				&ctlpb.SetLogMasksResp{Status: 0},
				&ctlpb.SetLogMasksResp{Status: 0},
			},
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{
					"validate response: bad dRPC response status: FAILURE",
					"validate response: bad dRPC response status: FAILURE",
				},
			},
		},
		"dRPC resp junk": {
			req:      &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			junkResp: true,
			expErr:   errors.New("invalid wire-format data"),
		},
		"missing superblock": { // shouldn't matter in this case
			req:         &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			missingRank: true,
			drpcResps: []proto.Message{
				&ctlpb.SetLogMasksResp{Status: 0},
				&ctlpb.SetLogMasksResp{Status: 0},
			},
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{"", ""},
			},
		},
		"successful call": {
			req: &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			drpcResps: []proto.Message{
				&ctlpb.SetLogMasksResp{Status: 0},
				&ctlpb.SetLogMasksResp{Status: 0},
			},
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{"", ""},
			},
		},
		"unsuccessful call": {
			req: &ctlpb.SetLogMasksReq{Masks: "ERR,mgmt=DEBUG"},
			drpcResps: []proto.Message{
				&ctlpb.SetLogMasksResp{Status: -1},
				&ctlpb.SetLogMasksResp{Status: -1},
			},
			expResp: &ctlpb.SetLogMasksResp{
				Errors: []string{
					"DER_UNKNOWN(-1): Unknown error code -1",
					"DER_UNKNOWN(-1): Unknown error code -1",
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			cfg := config.DefaultServer().WithEngines(
				engine.MockConfig().WithTargetCount(1).WithLogMask(tc.cfgLogMask),
				engine.MockConfig().WithTargetCount(1).WithLogMask(tc.cfgLogMask),
			)
			svc := mockControlService(t, log, cfg, nil, nil, nil)
			for i, e := range svc.harness.instances {
				srv := e.(*EngineInstance)

				trc := &engine.TestRunnerConfig{}
				if !tc.instancesStopped {
					trc.Running.SetTrue()
					srv.ready.SetTrue()
				}
				srv.runner = engine.NewTestRunner(trc, engine.MockConfig())
				srv.setIndex(uint32(i))

				if !tc.missingRank {
					srv._superblock.Rank = new(ranklist.Rank)
					*srv._superblock.Rank = ranklist.Rank(i + 1)
				}

				cfg := new(mockDrpcClientConfig)
				if tc.drpcRet != nil {
					cfg.setSendMsgResponse(drpc.Status_FAILURE, nil, nil)
				} else if tc.junkResp {
					cfg.setSendMsgResponse(drpc.Status_SUCCESS, makeBadBytes(42), nil)
				} else if len(tc.drpcResps) > i {
					rb, _ := proto.Marshal(tc.drpcResps[i])
					cfg.setSendMsgResponse(drpc.Status_SUCCESS, rb, tc.expErr)

					if tc.responseDelay != time.Duration(0) {
						cfg.setResponseDelay(tc.responseDelay)
					}
				}
				srv.getDrpcClientFn = func(s string) drpc.DomainSocketClient {
					return newMockDrpcClient(cfg)
				}
			}

			gotResp, gotErr := svc.SetEngineLogMasks(test.Context(t), tc.req)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, gotResp, defRankCmpOpts...); diff != "" {
				t.Fatalf("unexpected results: %s", diff)
			}
		})
	}
}
