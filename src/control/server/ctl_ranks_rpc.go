//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"
	"strings"
	"syscall"
	"time"

	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"

	"github.com/daos-stack/daos/src/control/common/proto/convert"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/system"
)

const (
	// instanceUpdateDelay is the polling time period
	instanceUpdateDelay = 500 * time.Millisecond
)

type pollValidateFn func(Engine) bool

// pollInstanceState waits for either context to be cancelled/timeout or for the
// provided validate function to return true for each of the provided instances.
//
// Returns true if all instances return true from the validate function, false
// if context is cancelled before.
func pollInstanceState(ctx context.Context, instances []Engine, validate pollValidateFn) error {
	ready := make(chan struct{})
	go func() {
		for {
			select {
			case <-ctx.Done():
				return
			default:
			}

			success := true
			for _, ei := range instances {
				if !validate(ei) {
					success = false
				}
			}
			if success {
				close(ready)
				return
			}
			time.Sleep(instanceUpdateDelay)
		}
	}()

	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-ready:
		return nil
	}
}

// errRequestTimeout is the cause of a context ended ahead of its caller's
// deadline, for the handler to answer with what did not finish.
var errRequestTimeout = errors.New("request timeout")

// withAnswerGrace returns a context for a handler to wait on. It ends
// control.AnswerGrace ahead of the caller's deadline, if there is one, so
// that the handler's answer arrives in time.
func withAnswerGrace(ctx context.Context) (context.Context, context.CancelFunc) {
	deadline, ok := ctx.Deadline()
	if !ok {
		return ctx, func() {}
	}
	return context.WithDeadlineCause(ctx, deadline.Add(-control.AnswerGrace), errRequestTimeout)
}

// timedOut reports whether the time that the caller gave the request has
// run out. The caller is then still waiting for an answer, which it is not
// once it has gone away.
func timedOut(ctx context.Context) bool {
	return context.Cause(ctx) == errRequestTimeout
}

// callerGone returns the error of a context that has ended without the
// request having timed out.
func callerGone(ctx context.Context) error {
	if timedOut(ctx) {
		return nil
	}
	return ctx.Err()
}

// PrepShutdownRanks implements the method defined for the Management Service.
//
// Prepare data-plane instance(s) managed by control-plane for a controlled shutdown,
// identified by unique rank(s).
//
// Iterate over local instances, issue PrepShutdown dRPCs and record results.
func (svc *ControlService) PrepShutdownRanks(ctx context.Context, req *ctlpb.RanksReq) (*ctlpb.RanksResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if len(req.GetRanks()) == 0 {
		return nil, errors.New("no ranks specified in request")
	}

	// iterate over local instances issuing dRPC requests in parallel and return system member
	// results when all have been received.
	instances, err := svc.harness.FilterInstancesByRankSet(req.GetRanks())
	if err != nil {
		return nil, errors.Wrap(err, "filtering instances by rank set")
	}

	ch := make(chan *system.MemberResult, len(instances))
	for _, ei := range instances {
		if !ei.IsReady() {
			rank, err := ei.GetRank()
			svc.log.Debugf("skip prep-shutdown as rank %d is dead", rank)
			// If rank is already dead, return successful result.
			ch <- system.NewMemberResult(rank, err, system.MemberStateStopped)
			continue
		}

		go func(ctx context.Context, e Engine) {
			select {
			case <-ctx.Done():
				ch <- nil
			case ch <- e.tryDrpc(ctx, daos.MethodPrepShutdown):
			}
		}(ctx, ei)
	}

	results := make(system.MemberResults, 0, len(instances))
	for len(results) < len(instances) {
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case result := <-ch:
			if result == nil {
				return nil, errors.New("tryDrpc returned nil result")
			}
			results = append(results, result)
		}
	}

	resp := &ctlpb.RanksResp{}
	if err := convert.Types(results, &resp.Results); err != nil {
		return nil, err
	}

	return resp, nil
}

// memberStateResults returns the system member result that resultFn gives
// for each instance with a rank.
func (svc *ControlService) memberStateResults(instances []Engine, resultFn func(Engine, ranklist.Rank) *system.MemberResult) system.MemberResults {
	results := make(system.MemberResults, 0, len(instances))
	for _, ei := range instances {
		rank, err := ei.GetRank()
		if err != nil {
			svc.log.Debugf("skip MemberResult, Instance %d GetRank(): %s", ei.Index(), err)
			continue
		}

		results = append(results, resultFn(ei, rank))
	}

	return results
}

// Clear restart history for manually stopped ranks on this server. This prevents rate-limiting
// from interfering with manual operations and vice versa.
func clearRankRestartHistory(mgr *engineRestartManager, instances []Engine) {
	ranks := make([]ranklist.Rank, 0, len(instances))
	for _, ei := range instances {
		rank, err := ei.GetRank()
		if err == nil {
			ranks = append(ranks, rank)
		}
	}
	if len(ranks) > 0 {
		mgr.clearRankRestartHistory(ranks)
	}
}

// StopRanks implements the method defined for the Management Service.
//
// Stop data-plane instance(s) managed by control-plane identified by unique
// rank(s). The response does not wait for the instances to exit: one that is
// still running is reported as stopping, and the caller asks again.
func (svc *ControlService) StopRanks(ctx context.Context, req *ctlpb.RanksReq) (*ctlpb.RanksResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if len(req.GetRanks()) == 0 {
		return nil, errors.New("no ranks specified in request")
	}

	signal := syscall.SIGINT
	if req.Force {
		signal = syscall.SIGKILL
	}

	instances, err := svc.harness.FilterInstancesByRankSet(req.GetRanks())
	if err != nil {
		return nil, err
	}

	for _, ei := range instances {
		if !ei.IsStarted() {
			continue
		}
		if err := ei.Stop(signal); err != nil {
			return nil, errors.Wrapf(err, "sending %s", signal)
		}
	}

	results := svc.memberStateResults(instances, func(ei Engine, rank ranklist.Rank) *system.MemberResult {
		if ei.IsStarted() {
			return system.NewMemberResult(rank, nil, system.MemberStateStopping)
		}
		state := ei.LocalState()
		if state != system.MemberStateStopped {
			return system.NewMemberResult(rank, errors.New("system stop: rank failed to stop"),
				system.MemberStateErrored)
		}
		res := system.NewMemberResult(rank, nil, state)
		res.Msg = "system stop"
		return res
	})
	resp := &ctlpb.RanksResp{}
	if err := convert.Types(results, &resp.Results); err != nil {
		return nil, err
	}

	// clear state history for stopped ranks, instances have already been filtered by
	// FilterInstancesByRankSet() to match req.GetRanks()
	clearRankRestartHistory(svc.restartMgr, instances)

	return resp, nil
}

// ResetFormatRanks implements the method defined for the Management Service.
//
// Reset storage format of data-plane instances (DAOS system members) managed
// by harness.
//
// Reset formatted state of data-plane instance(s) managed by control-plane
// identified by unique rank(s). After attempting to reset instances through
// harness (when either all instances are awaiting format or timeout has
// occurred), populate response results based on local instance state.
func (svc *ControlService) ResetFormatRanks(ctx context.Context, req *ctlpb.RanksReq) (*ctlpb.RanksResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if len(req.GetRanks()) == 0 {
		return nil, errors.New("no ranks specified in request")
	}

	instances, err := svc.harness.FilterInstancesByRankSet(req.GetRanks())
	if err != nil {
		return nil, err
	}

	savedRanks := make(map[uint32]ranklist.Rank) // instance idx to system rank

	for _, ei := range instances {
		rank, err := ei.GetRank()
		if err != nil {
			return nil, err
		}
		savedRanks[ei.Index()] = rank

		if ei.IsStarted() {
			return nil, FaultInstancesNotStopped("reset format", rank)
		}
	}

	if err := svc.harness.eraseEngineFormat(ctx, instances, eraseEngineFormatOpts{
		stopFirst:         false,
		wholeMetadataRoot: false,
		restartNow:        true,
	}); err != nil {
		return nil, err
	}

	// ignore poll results as we gather state immediately after
	pollFn := func(e Engine) bool { return e.isAwaitingFormat() }
	if err := pollInstanceState(ctx, instances, pollFn); err != nil {
		return nil, errors.Wrap(err, "waiting for engines to await format")
	}

	// rank cannot be pulled from superblock so use saved value
	results := make(system.MemberResults, 0, len(instances))
	for _, ei := range instances {
		var err error
		state := ei.LocalState()
		if state != system.MemberStateAwaitFormat {
			err = errors.Errorf("want %s, got %s", system.MemberStateAwaitFormat, state)
		}

		results = append(results, system.NewMemberResult(savedRanks[ei.Index()], err, state))
	}

	resp := &ctlpb.RanksResp{}
	if err := convert.Types(results, &resp.Results); err != nil {
		return nil, err
	}

	return resp, nil
}

// StartRanks implements the method defined for the Management Service.
//
// Start data-plane instance(s) managed by control-plane identified by unique
// rank(s). The response waits for each instance to be ready or to exit, and
// is sent ahead of the caller's deadline, if any, with an instance that is
// still starting reported as such.
func (svc *ControlService) StartRanks(ctx context.Context, req *ctlpb.RanksReq) (*ctlpb.RanksResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if len(req.GetRanks()) == 0 {
		return nil, errors.New("no ranks specified in request")
	}

	instances, err := svc.harness.FilterInstancesByRankSet(req.GetRanks())
	if err != nil {
		return nil, err
	}
	for _, ei := range instances {
		ei.SetCheckerMode(req.CheckMode)
		startInstance(ctx, ei)
	}

	if err := awaitStartOutcome(ctx, instances); err != nil {
		return nil, err
	}

	results := svc.memberStateResults(instances, func(ei Engine, rank ranklist.Rank) *system.MemberResult {
		state, err := startOutcome(ei)
		if state == system.MemberStateAwaitFormat {
			err = errors.New("system start: rank failed to start")
		}
		if err != nil {
			state = system.MemberStateErrored
		}
		return system.NewMemberResult(rank, err, state)
	})
	resp := &ctlpb.RanksResp{}
	if err := convert.Types(results, &resp.Results); err != nil {
		return nil, err
	}

	// clear state history for started ranks, instances have already been filtered by
	// FilterInstancesByRankSet() to match req.GetRanks()
	clearRankRestartHistory(svc.restartMgr, instances)

	return resp, nil
}

// awaitStartOutcome waits for each instance to be ready, to await format or
// to have exited, as only this server sees an engine exit. Running out of
// time is not an error.
func awaitStartOutcome(ctx context.Context, instances []Engine) error {
	ctx, cancel := withAnswerGrace(ctx)
	defer cancel()

	err := pollInstanceState(ctx, instances, func(e Engine) bool {
		return e.IsReady() || e.isAwaitingFormat() || e.lastErr() != nil
	})
	if err != nil {
		return errors.Wrap(callerGone(ctx), "waiting for engines to start")
	}
	return nil
}

// startOutcome returns the state of an instance that was asked to start,
// and the error that kept it from starting, if any. One that is neither
// ready nor failed is still starting: the wait for it ran out of time.
func startOutcome(ei Engine) (system.MemberState, error) {
	switch {
	case ei.IsReady():
		// An error beside a ready engine is that of an earlier run.
		return system.MemberStateReady, nil
	case ei.lastErr() != nil:
		return system.MemberStateErrored, ei.lastErr()
	case ei.isAwaitingFormat():
		return system.MemberStateAwaitFormat, nil
	default:
		return system.MemberStateStarting, nil
	}
}

// startInstance releases an instance held at the launch gate, or requests
// a start if it is stopped.
func startInstance(ctx context.Context, ei Engine) {
	switch {
	case ei.IsStarted(), ei.isAwaitingFormat():
	case ei.isAwaitingStart():
		ei.NotifyStartReady()
	default:
		ei.requestStart(ctx)
	}
}

// StartEngines implements the method defined for the Management Service.
//
// Start every data-plane instance on this host, releasing any that are held
// awaiting start, and wait for each to be ready, answering ahead of the
// caller's deadline, if any. An instance awaiting format, or one that exits,
// is reported as such.
func (svc *ControlService) StartEngines(ctx context.Context, req *ctlpb.StartEnginesReq) (*ctlpb.StartEnginesResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}

	instances := svc.harness.Instances()
	for _, ei := range instances {
		startInstance(ctx, ei)
	}

	if err := awaitStartOutcome(ctx, instances); err != nil {
		return nil, err
	}

	resp := &ctlpb.StartEnginesResp{}
	for _, ei := range instances {
		state, err := startOutcome(ei)
		res := &ctlpb.EngineResult{
			Index: ei.Index(),
			State: strings.ToLower(state.String()),
		}
		if err != nil {
			res.Error = err.Error()
		}
		if sb := ei.getSuperblock(); sb != nil {
			res.Uuid = sb.UUID
		}
		resp.Results = append(resp.Results, res)
	}

	return resp, nil
}

// If reset flags are set, pull values from config before merging DD_SUBSYS into D_LOG_MASK and
// setting the result in the request.
func updateSetLogMasksReq(cfg *engine.Config, req *ctlpb.SetLogMasksReq) error {
	msg := "request"
	if req.ResetMasks {
		msg = "config"
		req.Masks = cfg.LogMask
	}
	if req.Masks == "" {
		return errors.Errorf("empty log masks in %s", msg)
	}

	if req.ResetStreams {
		streams, err := cfg.ReadLogDbgStreams()
		if err != nil {
			return err
		}
		req.Streams = streams
	}

	if req.ResetSubsystems {
		subsystems, err := cfg.ReadLogSubsystems()
		if err != nil {
			return err
		}
		req.Subsystems = subsystems
	}

	newMasks, err := engine.MergeLogEnvVars(req.Masks, req.Subsystems)
	if err != nil {
		return err
	}
	req.Masks = newMasks
	req.Subsystems = ""

	return nil
}

// SetEngineLogMasks calls into each engine over dRPC to set loglevel at runtime.
func (svc *ControlService) SetEngineLogMasks(ctx context.Context, req *ctlpb.SetLogMasksReq) (*ctlpb.SetLogMasksResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}

	resp := new(ctlpb.SetLogMasksResp)
	instances := svc.harness.Instances()
	resp.Errors = make([]string, len(instances))

	for idx, ei := range instances {
		eReq := *req // local per-engine copy

		if int(ei.Index()) != idx {
			svc.log.Errorf("engine instance index %d doesn't match engine.Index %d",
				idx, ei.Index())
		}

		if err := updateSetLogMasksReq(svc.srvCfg.Engines[idx], &eReq); err != nil {
			resp.Errors[idx] = err.Error()
			continue
		}
		svc.log.Debugf("setting engine %d log masks %q, streams %q and subsystems %q",
			ei.Index(), eReq.Masks, eReq.Streams, eReq.Subsystems)

		dresp, err := ei.CallDrpc(ctx, daos.MethodSetLogMasks, &eReq)
		if err != nil {
			resp.Errors[idx] = err.Error()
			continue
		}

		engineResp := new(ctlpb.SetLogMasksResp)
		if err = proto.Unmarshal(dresp.Body, engineResp); err != nil {
			return nil, err
		}

		if engineResp.Status != 0 {
			resp.Errors[idx] = daos.Status(engineResp.Status).Error()
		}
	}

	return resp, nil
}
