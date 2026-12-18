//
// (C) Copyright 2021-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"
	"fmt"
	"os"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/events"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	sysprov "github.com/daos-stack/daos/src/control/provider/system"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/server/storage"
	"github.com/daos-stack/daos/src/control/server/storage/scm"
)

// TestIOEngineInstance_exit establishes that event is published on exit.
func TestIOEngineInstance_exit(t *testing.T) {
	var (
		rxEvts      []*events.RASEvent
		fakePublish = func(evt *events.RASEvent) {
			rxEvts = append(rxEvts, evt)
		}
		exitErr = errors.New("killed")
		exitMsg = "DAOS engine %d exited unexpectedly: killed"
	)

	for name, tc := range map[string]struct {
		trc              *engine.TestRunnerConfig
		rankInSuperblock bool
		instanceIdx      uint32
		cleanExit        bool
		stopRequested    bool
		expNoEvent       bool
		expLastErr       error
		expShouldForward bool
		expEvtMsg        string
		expExPid         int
	}{
		"without rank": {
			expEvtMsg: fmt.Sprintf(exitMsg, 0),
		},
		"clean exit after a stop request": {
			cleanExit:     true,
			stopRequested: true,
			expNoEvent:    true,
		},
		"killed after a stop request": {
			stopRequested: true,
			expNoEvent:    true,
			expLastErr:    exitErr,
		},
		"clean exit without a stop request": {
			cleanExit: true,
			expEvtMsg: "DAOS engine 0 exited unexpectedly: exited without a stop request",
		},
		"with rank": {
			rankInSuperblock: true,
			expShouldForward: true,
			expEvtMsg:        fmt.Sprintf(exitMsg, 0),
		},
		"instance 1": {
			instanceIdx: 1,
			expEvtMsg:   fmt.Sprintf(exitMsg, 1),
		},
		"with pid": {
			trc:       &engine.TestRunnerConfig{LastPid: 1234},
			expEvtMsg: fmt.Sprintf(exitMsg, 0),
			expExPid:  1234,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			rxEvts = []*events.RASEvent{}

			runner := engine.NewTestRunner(tc.trc, &engine.Config{})

			engine := NewEngineInstance(log, nil, nil, runner, nil)
			engine.setIndex(tc.instanceIdx)

			if tc.rankInSuperblock {
				engine.setSuperblock(&Superblock{
					Rank: ranklist.NewRankPtr(0), ValidRank: true,
				})
			}
			if tc.expExPid == 0 {
				tc.expExPid = os.Getpid()
			}

			hn, _ := os.Hostname()
			engine.OnInstanceExit(createPublishInstanceExitFunc(engine, fakePublish, hn))
			engine.stopRequested.Store(tc.stopRequested)

			err := exitErr
			if tc.cleanExit {
				err = nil
			}
			engine.handleExit(test.Context(t), tc.expExPid, err)

			if tc.expNoEvent {
				test.AssertEqual(t, 0, len(rxEvts), "unexpected event published")
				test.CmpErr(t, tc.expLastErr, engine.lastErr())
				return
			}
			test.AssertEqual(t, 1, len(rxEvts),
				"unexpected number of events published")
			test.AssertEqual(t, rxEvts[0].ShouldForward(),
				tc.expShouldForward, "unexpected forwarding state")
			if diff := cmp.Diff(tc.expEvtMsg, rxEvts[0].Msg); diff != "" {
				t.Fatalf("unexpected message (-want, +got):\n%s\n", diff)
			}
			if tc.expExPid != rxEvts[0].ProcID {
				t.Fatalf("unexpected PID in event (%d != %d)", tc.expExPid, rxEvts[0].ProcID)
			}
		})
	}
}

func TestServer_EngineInstance_awaitStart(t *testing.T) {
	for name, tc := range map[string]struct {
		held        bool
		notify      bool
		abort       bool
		notifyAfter bool // release attempted after the abort
		expHold     bool // the hold callback (preflight) runs
		expErr      error
		expWaiting  bool // still held afterwards
	}{
		"not held": {},
		"released by format --replace before the gate": {
			held:   true,
			notify: true,
		},
		"held then aborted stays held": {
			held:       true,
			abort:      true,
			expErr:     errStartAborted,
			expWaiting: true,
		},
		"abort replaces a parked release": {
			held:       true,
			notify:     true,
			abort:      true,
			expErr:     errStartAborted,
			expWaiting: true,
		},
		"release does not replace a parked abort": {
			held:        true,
			abort:       true,
			notifyAfter: true,
			expErr:      errStartAborted,
			expWaiting:  true,
		},
		"held until timeout": {
			held:       true,
			expHold:    true,
			expErr:     context.DeadlineExceeded,
			expWaiting: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			runner := engine.NewTestRunner(nil, engine.MockConfig())
			ei := NewEngineInstance(log, nil, nil, runner, nil)
			held := false
			ei.holdStart(func() { held = true })
			ei.waitStart.Store(tc.held)
			if tc.notify {
				ei.NotifyStartReady()
			}
			if tc.abort {
				ei.abortStart()
			}
			if tc.notifyAfter {
				ei.NotifyStartReady()
			}

			ctx, cancel := context.WithTimeout(test.Context(t), 100*time.Millisecond)
			defer cancel()

			test.CmpErr(t, tc.expErr, ei.awaitStart(ctx))
			test.AssertEqual(t, tc.expWaiting, ei.isAwaitingStart(), "still held")
			test.AssertEqual(t, tc.expHold, held, "hold callback")
		})
	}
}

// runnableEngineConfig returns an engine config whose storage needs no format.
func runnableEngineConfig(mnt string) *engine.Config {
	return engine.MockConfig().WithStorage(
		storage.NewTierConfig().
			WithStorageClass(storage.ClassDcpm.String()).
			WithScmMountPoint(mnt).
			WithScmDeviceList("/dev/foo"),
	)
}

// newRunnableTestInstance returns an instance whose format() completes without waiting (storage
// mounted, no format needed, superblock set) so Run() proceeds straight to the runner.
func newRunnableTestInstance(t *testing.T, log logging.Logger, runner EngineRunner, joinFn systemJoinFn) *EngineInstance {
	t.Helper()

	msc := &sysprov.MockSysConfig{IsMountedBool: true, GetfsStr: "ext4"}
	mp := storage.NewProvider(log, 0, &runner.GetConfig().Storage,
		sysprov.NewMockSysProvider(log, msc),
		scm.NewMockProvider(log, &scm.MockBackendConfig{}, msc),
		nil, &storage.MockMetadataProvider{})

	ei := NewEngineInstance(log, mp, joinFn, runner, nil)
	ei.setSuperblock(&Superblock{Rank: ranklist.NewRankPtr(0), ValidRank: true})

	return ei
}

// killedOnCancelRunner delivers its exit the way the real runner does once its context is
// cancelled: unconditionally, closing the channel afterwards.
type killedOnCancelRunner struct {
	*engine.TestRunner
	exit   *engine.RunnerExitInfo
	starts uint32
	stop   chan struct{} // closed at test end to release an exit nobody read
}

func (r *killedOnCancelRunner) Start(ctx context.Context) (engine.RunnerExitChan, error) {
	atomic.AddUint32(&r.starts, 1)

	exitCh := make(engine.RunnerExitChan)
	go func() {
		<-ctx.Done()
		select {
		case exitCh <- r.exit:
			close(exitCh)
		case <-r.stop:
		}
	}()

	return exitCh, nil
}

func waitFor(t *testing.T, timeout time.Duration, msg string, cond func() bool) {
	t.Helper()

	deadline := time.Now().Add(timeout)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatal(msg)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

// TestServer_EngineInstance_Run_exitBeforeReady establishes that an engine process exiting
// before it sends its ready notification is handled like any other exit, and that the instance
// can be started again afterwards.
func TestServer_EngineInstance_Run_exitBeforeReady(t *testing.T) {
	type exitInfo struct {
		pid int
		err error
	}
	recordExits := func(ei *EngineInstance) chan exitInfo {
		exits := make(chan exitInfo, 8)
		ei.OnInstanceExit(func(_ context.Context, _ uint32, _ ranklist.Rank, _ uint64, exitErr error, exPid int) error {
			exits <- exitInfo{pid: exPid, err: exitErr}
			return nil
		})
		return exits
	}
	nextExit := func(t *testing.T, exits chan exitInfo, msg string) exitInfo {
		t.Helper()
		select {
		case got := <-exits:
			return got
		case <-time.After(2 * time.Second):
			t.Fatal(msg)
		}
		return exitInfo{}
	}
	failJoin := func(context.Context, *control.SystemJoinReq) (*control.SystemJoinResp, error) {
		return nil, errors.New("join failed")
	}

	t.Run("exit is handled and restart is deliverable", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		var starts uint32
		ei := newRunnableTestInstance(t, log, engine.NewTestRunner(&engine.TestRunnerConfig{
			StartCb:        func() { atomic.AddUint32(&starts, 1) },
			RunnerExitInfo: &engine.RunnerExitInfo{Error: errors.New("boom"), PID: 1234},
		}, runnableEngineConfig("/mnt/test")), nil)
		exits := recordExits(ei)

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		ei.Run(ctx)

		got := nextExit(t, exits, "engine exit was never handled")
		test.AssertEqual(t, 1234, got.pid, "unexpected pid passed to exit callback")
		test.CmpErr(t, errors.New("boom"), got.err)
		test.CmpErr(t, errors.New("boom"), ei.lastErr())
		for _, want := range []string{"pid 1234", "exited with status: boom"} {
			if !strings.Contains(buf.String(), want) {
				t.Fatalf("expected %q in log", want)
			}
		}

		ei.requestStart()
		waitFor(t, 2*time.Second, "engine was not started again", func() bool {
			return atomic.LoadUint32(&starts) == 2
		})
		// The restart is only accepted once the exit has been fully handled.
		if strings.Contains(buf.String(), "removing socket file") {
			t.Fatal("socket removal error logged for an engine that never had a socket")
		}
	})

	t.Run("ready queued by the exited engine is discarded", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		// A real directory, so the superblock write succeeds and a ready reaches the join.
		testDir, cleanup := test.CreateTestDir(t)
		defer cleanup()

		joinReqs := make(chan *control.SystemJoinReq, 4)
		recordJoin := func(_ context.Context, req *control.SystemJoinReq) (*control.SystemJoinResp, error) {
			joinReqs <- req
			return nil, errors.New("join failed")
		}

		var starts uint32
		ei := newRunnableTestInstance(t, log, engine.NewTestRunner(&engine.TestRunnerConfig{
			StartCb: func() { atomic.AddUint32(&starts, 1) },
			RunnerExitInfoCb: func(ctx context.Context) *engine.RunnerExitInfo {
				if atomic.LoadUint32(&starts) > 1 {
					<-ctx.Done() // the second engine stays up
				}
				return &engine.RunnerExitInfo{Error: errors.New("boom"), PID: 1234}
			},
		}, runnableEngineConfig(testDir)), recordJoin)
		exits := recordExits(ei)

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		ei.Run(ctx)
		nextExit(t, exits, "engine exit was never handled")

		// The exited engine sent its ready notification just before it died.
		stale := getTestNotifyReadyReq(t, "/tmp/instance_test.sock", 0)
		stale.Incarnation = 777
		ei.NotifyDrpcReady(stale)
		// A send on an unbuffered channel cannot be observed; give it time to be pending.
		time.Sleep(50 * time.Millisecond)

		ei.requestStart()
		waitFor(t, 2*time.Second, "engine was not started again", func() bool {
			return atomic.LoadUint32(&starts) == 2
		})

		fresh := getTestNotifyReadyReq(t, "/tmp/instance_test.sock", 0)
		fresh.Incarnation = 888
		ei.NotifyDrpcReady(fresh)

		select {
		case req := <-joinReqs:
			test.AssertEqual(t, uint64(888), req.Incarnation, "next start joined with the exited engine's ready")
		case <-time.After(2 * time.Second):
			t.Fatal("no join after the new engine's ready")
		}
	})

	t.Run("engine killed after a failed startup is reaped", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		// A real directory, so the superblock write succeeds and the join is what fails.
		testDir, cleanup := test.CreateTestDir(t)
		defer cleanup()

		stop := make(chan struct{})
		defer close(stop)
		runner := &killedOnCancelRunner{
			TestRunner: engine.NewTestRunner(nil, runnableEngineConfig(testDir)),
			exit:       &engine.RunnerExitInfo{Error: errors.New("killed"), PID: 4321},
			stop:       stop,
		}
		ei := newRunnableTestInstance(t, log, runner, failJoin)
		exits := recordExits(ei)

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		ei.Run(ctx)
		waitFor(t, 2*time.Second, "engine was not started", func() bool {
			return atomic.LoadUint32(&runner.starts) == 1
		})
		ei.NotifyDrpcReady(getTestNotifyReadyReq(t, "/tmp/instance_test.sock", 0))

		got := nextExit(t, exits, "failed startup was never handled")
		test.AssertEqual(t, 0, got.pid, "unexpected pid for the startup failure")
		test.CmpErr(t, errors.New("join failed"), got.err)

		got = nextExit(t, exits, "engine killed after the failed startup was never reaped")
		test.AssertEqual(t, 4321, got.pid, "unexpected pid for the killed engine")
		test.CmpErr(t, errors.New("killed"), got.err)
		test.CmpErr(t, errors.New("join failed"), ei.lastErr())

		ei.requestStart()
		waitFor(t, 2*time.Second, "engine was not started again", func() bool {
			return atomic.LoadUint32(&runner.starts) == 2
		})
	})

	t.Run("exit handled ahead of a pending start", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		var starts uint32
		var runner *engine.TestRunner
		firstExits := make(chan struct{})
		runner = engine.NewTestRunner(&engine.TestRunnerConfig{
			StartCb: func() { atomic.AddUint32(&starts, 1) },
			RunnerExitInfoCb: func(ctx context.Context) *engine.RunnerExitInfo {
				if atomic.LoadUint32(&starts) > 1 {
					return &engine.RunnerExitInfo{Error: errors.New("second"), PID: 2}
				}
				select {
				case <-ctx.Done():
				case <-firstExits:
				}
				// As the real runner: not running before the exit is delivered.
				runner.GetRunnerConfig().Running.SetFalse()
				return &engine.RunnerExitInfo{Error: errors.New("first"), PID: 1}
			},
		}, runnableEngineConfig("/mnt/test"))
		ei := newRunnableTestInstance(t, log, runner, nil)
		exits := recordExits(ei)

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		ei.Run(ctx)
		waitFor(t, 2*time.Second, "engine was not started", func() bool {
			return atomic.LoadUint32(&starts) == 1
		})

		// The run loop is waiting on the first engine, so this request stays pending.
		ei.requestStart()
		close(firstExits)

		got := nextExit(t, exits, "first engine's exit was never handled")
		test.CmpErr(t, errors.New("first"), got.err)
		got = nextExit(t, exits, "second engine's exit was never handled")
		test.CmpErr(t, errors.New("second"), got.err)
		test.CmpErr(t, errors.New("second"), ei.lastErr())
	})

	t.Run("startup fails after asking for a restart", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		// A real directory, so the superblock write succeeds and the join is what fails.
		testDir, cleanup := test.CreateTestDir(t)
		defer cleanup()

		stop := make(chan struct{})
		defer close(stop)
		runner := &killedOnCancelRunner{
			TestRunner: engine.NewTestRunner(nil, runnableEngineConfig(testDir)),
			exit:       &engine.RunnerExitInfo{Error: errors.New("killed"), PID: 4321},
			stop:       stop,
		}

		var ei *EngineInstance
		// As a rank that joins in the wrong mode: ask for another start, then fail this one.
		restartOnJoin := func(context.Context, *control.SystemJoinReq) (*control.SystemJoinResp, error) {
			if atomic.LoadUint32(&runner.starts) == 1 {
				ei.requestStart()
			}
			return nil, errors.New("join failed")
		}
		ei = newRunnableTestInstance(t, log, runner, restartOnJoin)
		lastErrs := make(chan error, 8)
		ei.OnInstanceExit(func(context.Context, uint32, ranklist.Rank, uint64, error, int) error {
			lastErrs <- ei.lastErr()
			return nil
		})
		lastErrAtExit := func(msg string) error {
			t.Helper()
			select {
			case got := <-lastErrs:
				return got
			case <-time.After(2 * time.Second):
				t.Fatal(msg)
			}
			return nil
		}

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		ei.Run(ctx)
		waitFor(t, 2*time.Second, "engine was not started", func() bool {
			return atomic.LoadUint32(&runner.starts) == 1
		})
		ei.NotifyDrpcReady(getTestNotifyReadyReq(t, "/tmp/instance_test.sock", 0))

		// Neither the failed startup nor the engine killed after it is the restart's error.
		test.CmpErr(t, nil, lastErrAtExit("failed startup was never handled"))
		test.CmpErr(t, nil, lastErrAtExit("engine killed after the failed startup was never reaped"))

		waitFor(t, 2*time.Second, "engine was not started again", func() bool {
			return atomic.LoadUint32(&runner.starts) == 2
		})
		ei.NotifyDrpcReady(getTestNotifyReadyReq(t, "/tmp/instance_test.sock", 0))
		test.CmpErr(t, errors.New("join failed"), lastErrAtExit("restart's failed startup was never handled"))
	})

	t.Run("start request does not wait for the run loop", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		ei := NewEngineInstance(log, nil, nil, engine.NewTestRunner(nil, &engine.Config{}), nil)
		ei.handleExit(test.Context(t), 0, errors.New("boom"))
		test.CmpErr(t, errors.New("boom"), ei.lastErr())

		// There is no run loop to take these.
		ei.requestStart()
		ei.requestStart()
		test.CmpErr(t, nil, ei.lastErr())
	})

	t.Run("forced format waits for the killed engine's exit to be handled", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		var starts uint32
		killed := make(chan struct{})
		ei := newRunnableTestInstance(t, log, engine.NewTestRunner(&engine.TestRunnerConfig{
			StartCb:  func() { atomic.AddUint32(&starts, 1) },
			SignalCb: func(uint32, os.Signal) { close(killed) },
			RunnerExitInfoCb: func(ctx context.Context) *engine.RunnerExitInfo {
				if atomic.LoadUint32(&starts) > 1 {
					<-ctx.Done() // the engine launched after the kill stays up
				}
				select {
				case <-ctx.Done():
				case <-killed:
					// A killed engine takes a moment to go.
					time.Sleep(50 * time.Millisecond)
				}
				return &engine.RunnerExitInfo{Error: errors.New("killed"), PID: 1234}
			},
		}, runnableEngineConfig("/mnt/test")), nil)
		var exitsHandled uint32
		ei.OnInstanceExit(func(context.Context, uint32, ranklist.Rank, uint64, error, int) error {
			atomic.AddUint32(&exitsHandled, 1)
			return nil
		})

		ctx, cancel := context.WithTimeout(test.Context(t), 5*time.Second)
		defer cancel()

		// The engine is launched and the run loop awaits its ready notification.
		ei.Run(ctx)
		waitFor(t, 2*time.Second, "engine was not started", ei.IsStarted)

		ei.StorageFormatSCM(ctx, true)
		test.AssertEqual(t, uint32(1), atomic.LoadUint32(&exitsHandled), "exits handled before the format")
	})

	t.Run("shutdown before ready", func(t *testing.T) {
		log, buf := logging.NewTestLogger(t.Name())
		defer test.ShowBufferOnFailure(t, buf)

		var starts uint32
		ei := newRunnableTestInstance(t, log, engine.NewTestRunner(&engine.TestRunnerConfig{
			StartCb: func() { atomic.AddUint32(&starts, 1) },
			RunnerExitInfoCb: func(ctx context.Context) *engine.RunnerExitInfo {
				<-ctx.Done()
				return &engine.RunnerExitInfo{Error: errors.New("ending")}
			},
		}, runnableEngineConfig("/mnt/test")), nil)

		ctx, cancel := context.WithCancel(test.Context(t))
		defer cancel()

		ei.Run(ctx)

		waitFor(t, 2*time.Second, "engine was not started", func() bool {
			return atomic.LoadUint32(&starts) == 1
		})
		cancel()
		waitFor(t, 2*time.Second, "shutdown was not handled", func() bool {
			return ei.lastErr() != nil
		})
		// Cancellation and the runner's exit race; either must be recorded, nothing else.
		if err := ei.lastErr(); !errors.Is(err, context.Canceled) && !strings.Contains(err.Error(), "ending") {
			t.Fatalf("unexpected exit error: %v", err)
		}
	})
}

func TestServer_EngineInstance_initIncarnationFromSuperblock(t *testing.T) {
	for name, tc := range map[string]struct {
		startIncarnation uint64
		superblock       *Superblock
		expIncarnation   uint64
		expErr           error
	}{
		"nil superblock": {
			expErr: errors.New("no superblock found"),
		},
		"incarnation already set": {
			startIncarnation: 1,
			superblock: &Superblock{
				Incarnation: 2,
			},
			expIncarnation: 1,
		},
		"success": {
			superblock: &Superblock{
				Incarnation: 2,
			},
			expIncarnation: 2,
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)

			ei := newTestEngine(logging.FromContext(ctx), false, nil)
			ei.incarnation = tc.startIncarnation
			ei.setSuperblock(tc.superblock)

			err := ei.initIncarnationFromSuperblock()

			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expIncarnation, ei.incarnation, "")
		})
	}
}
