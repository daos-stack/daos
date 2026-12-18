//
// (C) Copyright 2020-2023 Intel Corporation.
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

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/build"
	"github.com/daos-stack/daos/src/control/common"
	srvpb "github.com/daos-stack/daos/src/control/common/proto/srv"
	"github.com/daos-stack/daos/src/control/events"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/server/engine"
)

// EngineRunner defines an interface for starting and stopping the
// daos_engine.
type EngineRunner interface {
	Start(context.Context) (engine.RunnerExitChan, error)
	IsRunning() bool
	Signal(os.Signal)
	GetConfig() *engine.Config
}

func (ei *EngineInstance) format(ctx context.Context) error {
	idx := ei.Index()

	ei.log.Debugf("instance %d: checking if storage is formatted", idx)
	if err := ei.awaitStorageReady(ctx); err != nil {
		return errors.Wrap(err, "awaitStorageReady")
	}
	if err := ei.createSuperblock(); err != nil {
		return errors.Wrap(err, "createSuperblock")
	}

	if !ei.hasSuperblock() {
		return errors.Errorf("instance %d: no superblock after format", idx)
	}

	// After we know that the instance storage is ready, fire off
	// any callbacks that were waiting for this state.
	for _, readyFn := range ei.onStorageReady {
		if err := readyFn(ctx); err != nil {
			return errors.Wrap(err, "onStorageReady readyFn")
		}
	}

	return nil
}

var errStartAborted = errors.New("engine start aborted")

// awaitStart blocks a held engine start until NotifyStartReady() releases it
// or abortStart() sends it back to format.
func (ei *EngineInstance) awaitStart(ctx context.Context) error {
	if !ei.waitStart.Load() {
		return nil
	}

	released := func(start bool) error {
		if !start {
			return errStartAborted
		}
		ei.waitStart.SetFalse()
		return nil
	}

	// A format with --replace releases the engine before it gets here.
	select {
	case start := <-ei.startReady:
		return released(start)
	default:
	}

	ei.log.Infof("%s instance %d awaiting start", build.DataPlaneName, ei.Index())
	ei.onAwaitStart()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case start := <-ei.startReady:
		return released(start)
	}
}

// NotifyStartReady releases a held engine start, allowing it to proceed.
func (ei *EngineInstance) NotifyStartReady() {
	ei.Lock()
	defer ei.Unlock()

	// A parked abort wins; see abortStart.
	select {
	case ei.startReady <- true:
	default:
	}
}

// abortStart sends a held engine back to format.
func (ei *EngineInstance) abortStart() {
	ei.Lock()
	defer ei.Unlock()

	// Drain any previous release so that the next awaitStart() will block.
	select {
	case <-ei.startReady:
	default:
	}
	ei.startReady <- false
}

func (ei *EngineInstance) initIncarnationFromSuperblock() error {
	if ei.incarnation > 0 {
		return nil
	}

	sb := ei.getSuperblock()
	if sb == nil {
		return errors.New("no superblock found")
	}

	ei.incarnation = sb.Incarnation

	ei.log.Debugf("engine %d initialized with incarnation %d", ei.Index(), ei.incarnation)
	return nil
}

// start checks to make sure that the instance has a valid superblock before
// performing any required NVMe preparation steps and launching a managed
// daos_engine instance.
func (ei *EngineInstance) start(ctx context.Context) (chan *engine.RunnerExitInfo, error) {
	if err := ei.logScmStorage(); err != nil {
		ei.log.Errorf("instance %d: unable to log SCM storage stats: %s", ei.Index(), err)
	}

	if err := ei.initIncarnationFromSuperblock(); err != nil {
		return nil, errors.Wrap(err, "initIncarnationFromSuperblock")
	}

	ch, err := ei.runner.Start(ctx)
	return ch, errors.Wrap(err, "runner Start")
}

// exitBeforeReadyError is returned by waitReady when the engine process exits before sending its
// ready notification.
type exitBeforeReadyError struct {
	pid int
	err error
}

func (e *exitBeforeReadyError) Error() string {
	return fmt.Sprintf("pid %d exited before ready: %s", e.pid, e.err)
}

func (e *exitBeforeReadyError) Unwrap() error {
	return e.err
}

// waitReady awaits ready signal from I/O Engine, or its exit if that comes first, before starting
// management service on MS replicas immediately so other instances can join.
// I/O Engine modules are then loaded.
func (ei *EngineInstance) waitReady(ctx context.Context, runnerExitCh engine.RunnerExitChan) error {
	select {
	case <-ctx.Done(): // propagated harness exit
		return ctx.Err()
	case runnerExit := <-runnerExitCh:
		return &exitBeforeReadyError{pid: runnerExit.PID, err: runnerExit.Error}
	case ready := <-ei.awaitDrpcReady():
		if err := ei.finishStartup(ctx, ready); err != nil {
			return err
		}
		return nil
	}
}

// finishStartup sets up instance once dRPC comms are ready, this includes setting the instance
// rank, starting management service and loading I/O Engine modules.
//
// Instance ready state is set to indicate that all setup is complete.
func (ei *EngineInstance) finishStartup(ctx context.Context, ready *srvpb.NotifyReadyReq) error {
	if err := ei.handleReady(ctx, ready); err != nil {
		return err
	}

	ei.ready.SetTrue()

	for _, fn := range ei.onReady {
		if err := fn(ctx); err != nil {
			return err
		}
	}

	return nil
}

// createPublishInstanceExitFunc returns onInstanceExitFn which will publish an exit
// event using the provided publish function, unless the engine was asked to stop.
func createPublishInstanceExitFunc(ei *EngineInstance, publish func(*events.RASEvent), hostname string) onInstanceExitFn {
	return func(_ context.Context, engineIdx uint32, rank ranklist.Rank, incarnation uint64, exitErr error, exPid int) error {
		if ei.stopRequested.Load() {
			return nil
		}
		if exitErr == nil {
			return errors.New("expected non-nil exit error")
		}

		evt := events.NewEngineDiedEvent(hostname, engineIdx, rank.Uint32(), incarnation,
			common.ExitStatus(exitErr.Error()), exPid)

		// set forwardable if there is a rank for the MS to operate on
		publish(evt.WithForwardable(!rank.Equals(ranklist.NilRank)))

		return nil
	}
}

func (ei *EngineInstance) handleExit(ctx context.Context, exitPid int, exitErr error) {
	engineIdx := ei.Index()
	rank, err := ei.GetRank()
	if err != nil {
		ei.log.Debugf("instance %d: no rank (%s)", engineIdx, err)
	}

	// Only a requested stop reports a clean exit as stopped.
	if exitErr == nil && !ei.stopRequested.Load() {
		exitErr = errors.New("exited without a stop request")
	}
	// Don't overwrite an existing error, as we want to return the actual error to the admin.
	ei.Lock()
	if ei._lastErr == nil {
		ei._lastErr = exitErr
	}
	ei.Unlock()

	details := []string{fmt.Sprintf("instance %d", engineIdx)}
	if exitPid != 0 {
		details = append(details, fmt.Sprintf("pid %d", exitPid))
	}
	if !rank.Equals(ranklist.NilRank) {
		details = append(details, fmt.Sprintf("rank %d", rank))
	}
	strDetails := strings.Join(details, ", ")

	ei.log.Infof("%s exited with status: %s", strDetails, common.GetExitStatus(exitErr))

	// After we know that the instance has exited, fire off
	// any callbacks that were waiting for this state.
	for _, exitFn := range ei.onInstanceExit {
		err := exitFn(ctx, engineIdx, rank, ei.incarnation, exitErr, exitPid)
		if err != nil {
			ei.log.Errorf("onExit: %s", err)
		}
	}

	if err := ei.removeSocket(); err != nil && !os.IsNotExist(errors.Cause(err)) {
		ei.log.Errorf("removing socket file: %s", err)
	}
}

// startRunner performs setup of and starts process runner for I/O Engine instance and
// will only return (if no errors are returned during setup) on I/O Engine
// process exit (triggered by harness shutdown through context cancellation
// or abnormal I/O Engine process termination).
func (ei *EngineInstance) startRunner(parent context.Context) (_ chan *engine.RunnerExitInfo, err error) {
	ctx, cancel := context.WithCancel(parent)
	defer func() {
		if err != nil {
			// If there was an error, cancel the context to signal the
			// cleanup handlers.
			cancel()
		}
	}()

	for {
		// Reinitialize the storageReady channel (and its closed-guard) for this engine start
		// attempt. The channel may have been closed by a previous format operation and immediately
		// returning when reading from closed channel would bypass the format wait in
		// awaitStorageReady(). Giving each attempt its own channel object also ensures that a stray
		// NotifyStorageReady() call left over from a previous, already-abandoned attempt (e.g. one
		// that exited via ctx.Done() in awaitStorageReady()) can only ever signal that old channel.
		ei.Lock()
		ei.storageReady = make(chan struct{})
		ei._storageReadyClosed = false
		ei.Unlock()

		if err = ei.format(ctx); err != nil {
			return
		}
		if err = ei.awaitStart(ctx); err != errStartAborted {
			break
		}
	}
	if err != nil {
		return
	}

	ei.stopRequested.SetFalse()

	// A ready notification still queued here came from an engine that has since exited.
	select {
	case <-ei.drpcReady:
		ei.log.Debugf("instance %d: discarding stale ready notification", ei.Index())
	default:
	}

	runnerExitChan, err := ei.start(ctx)
	if err != nil {
		return
	}
	ei.waitDrpc.SetTrue()

	if err = ei.waitReady(ctx, runnerExitChan); err != nil {
		var exitErr *exitBeforeReadyError
		if errors.As(err, &exitErr) {
			// The runner closes the channel after its single send; it must not reach the loop.
			return nil, err
		}
		return runnerExitChan, err
	}

	return runnerExitChan, nil
}

// requestStart makes a request to (re-)start the engine and does not wait for
// the run loop to act on it. Until the run it asks for begins, the engine has
// no outcome to report.
func (ei *EngineInstance) requestStart() {
	ei.Lock()
	ei._startPending = true
	ei.Unlock()

	// One queued request is enough: the run it starts answers them all.
	select {
	case ei.startRequested <- true:
	default:
	}
}

// beginRun marks the start of the run that pending requests asked for. Only
// the run loop clears the last error, so no earlier exit can follow the clear.
func (ei *EngineInstance) beginRun() {
	ei.Lock()
	ei._lastErr = nil
	ei._startPending = false
	ei.Unlock()
}

// Run starts the control loop for an EngineInstance. Engine starts are triggered by
// calling requestStart() on the instance.
func (ei *EngineInstance) Run(ctx context.Context) {
	// Start the instance control loop.
	go func() {
		var runnerExitCh engine.RunnerExitChan
		var err error
		var restartRequested bool
		for {
			select {
			case <-ctx.Done():
				return
			case relaunch := <-ei.startRequested:
				if !relaunch {
					return
				}

				if runnerExitCh != nil {
					restartRequested = true
					continue
				}

				ei.beginRun()
				runnerExitCh, err = ei.startRunner(ctx)
				if err != nil {
					var exitErr *exitBeforeReadyError
					if errors.As(err, &exitErr) {
						ei.log.Errorf("instance %d exited before signalling ready: %s", ei.Index(), exitErr.err)
						ei.handleExit(ctx, exitErr.pid, exitErr.err)
					} else {
						ei.log.Errorf("runner exited without starting process: %+v", err)
						ei.handleExit(ctx, 0, err)
					}
					continue
				}
			case runnerExit := <-runnerExitCh:
				ei.handleExit(ctx, runnerExit.PID, runnerExit.Error)
				runnerExitCh = nil // next runner will reset this
				if restartRequested {
					ei.requestStart()
					restartRequested = false
				}
			}
		}
	}()

	// Start the instance runner.
	ei.requestStart()
}

// Stop sends signal to stop EngineInstance runner (nonblocking).
func (ei *EngineInstance) Stop(signal os.Signal) error {
	ei.stopRequested.SetTrue()
	ei.runner.Signal(signal)
	return nil
}
