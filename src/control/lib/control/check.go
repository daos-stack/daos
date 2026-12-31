//
// (C) Copyright 2022-2023 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"context"
	"encoding/json"
	"fmt"
	"sort"
	"strings"
	"time"

	"github.com/pkg/errors"
	"google.golang.org/grpc"
	"google.golang.org/protobuf/proto"

	"github.com/daos-stack/daos/src/control/common"
	pbutil "github.com/daos-stack/daos/src/control/common/proto"
	chkpb "github.com/daos-stack/daos/src/control/common/proto/chk"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	sharedpb "github.com/daos-stack/daos/src/control/common/proto/shared"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

type SystemCheckEnableReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckEnableReq
}

// SystemCheckEnable enables the system checker.
func SystemCheckEnable(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckEnableReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}

	req.CheckEnableReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckEnable(ctx, &req.CheckEnableReq)
	})

	rpcClient.Debugf("DAOS system checker enable request: %s", pbutil.Debug(&req.CheckEnableReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

type SystemCheckDisableReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckDisableReq
}

// SystemCheckDisable disables the system checker.
func SystemCheckDisable(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckDisableReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}

	req.CheckDisableReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckDisable(ctx, &req.CheckDisableReq)
	})

	rpcClient.Debugf("DAOS system checker disable request: %s", pbutil.Debug(&req.CheckDisableReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

const (
	SystemCheckFlagDryRun         = SystemCheckFlags(chkpb.CheckFlag_CF_DRYRUN)
	SystemCheckFlagReset          = SystemCheckFlags(chkpb.CheckFlag_CF_RESET)
	SystemCheckFlagFailout        = SystemCheckFlags(chkpb.CheckFlag_CF_FAILOUT)
	SystemCheckFlagAuto           = SystemCheckFlags(chkpb.CheckFlag_CF_AUTO)
	SystemCheckFlagFindOrphans    = SystemCheckFlags(chkpb.CheckFlag_CF_ORPHAN_POOL)
	SystemCheckFlagDisableFailout = SystemCheckFlags(chkpb.CheckFlag_CF_NO_FAILOUT)
	SystemCheckFlagDisableAuto    = SystemCheckFlags(chkpb.CheckFlag_CF_NO_AUTO)

	incClassPrefix     = "CIC_"
	incActionPrefix    = "CIA_"
	incStatusPrefix    = "CIS_"
	incScanPhasePrefix = "CSP_"
)

type SystemCheckFlags uint32

func (f SystemCheckFlags) String() string {
	var flags []string
	if f&SystemCheckFlagDryRun != 0 {
		flags = append(flags, "dry-run")
	}
	if f&SystemCheckFlagReset != 0 {
		flags = append(flags, "reset")
	}
	if f&SystemCheckFlagFailout != 0 {
		flags = append(flags, "failout")
	}
	if f&SystemCheckFlagAuto != 0 {
		flags = append(flags, "auto")
	}
	if f&SystemCheckFlagFindOrphans != 0 {
		flags = append(flags, "find-pool-orphans")
	}
	if f&SystemCheckFlagDisableFailout != 0 {
		flags = append(flags, "reset-failout")
	}
	if f&SystemCheckFlagDisableAuto != 0 {
		flags = append(flags, "reset-auto")
	}
	if len(flags) == 0 {
		return "none"
	}
	return strings.Join(flags, ",")
}

func (f SystemCheckFlags) MarshalJSON() ([]byte, error) {
	return []byte(`"` + f.String() + `"`), nil
}

type SystemCheckFindingClass chkpb.CheckInconsistClass

func (c SystemCheckFindingClass) String() string {
	return strings.TrimPrefix(chkpb.CheckInconsistClass(c).String(), incClassPrefix)
}

func (c *SystemCheckFindingClass) FromString(in string) error {
	if !strings.HasPrefix(in, incClassPrefix) {
		in = incClassPrefix + in
	}
	if cls, ok := chkpb.CheckInconsistClass_value[in]; ok {
		*c = SystemCheckFindingClass(cls)
		return nil
	}
	return errors.Errorf("invalid inconsistency class %q", in)
}

type SystemCheckRepairAction chkpb.CheckInconsistAction

func (a SystemCheckRepairAction) String() string {
	return strings.TrimPrefix(chkpb.CheckInconsistAction(a).String(), incActionPrefix)
}

func (a *SystemCheckRepairAction) FromString(in string) error {
	if !strings.HasPrefix(in, incActionPrefix) {
		in = incActionPrefix + in
	}
	if act, ok := chkpb.CheckInconsistAction_value[in]; ok {
		*a = SystemCheckRepairAction(act)
		return nil
	}
	return errors.Errorf("invalid inconsistency action %q", in)
}

type SystemCheckPolicy struct {
	FindingClass SystemCheckFindingClass
	RepairAction SystemCheckRepairAction
}

// SupportsAction limits orphan DTX policies without changing existing checks for other classes.
func (c SystemCheckFindingClass) SupportsAction(action SystemCheckRepairAction) bool {
	act := chkpb.CheckInconsistAction(action)
	if chkpb.CheckInconsistClass(c) != chkpb.CheckInconsistClass_CIC_DTX_ORPHAN {
		return act != chkpb.CheckInconsistAction_CIA_COMMIT
	}
	switch act {
	case chkpb.CheckInconsistAction_CIA_DEFAULT, chkpb.CheckInconsistAction_CIA_INTERACT,
		chkpb.CheckInconsistAction_CIA_IGNORE, chkpb.CheckInconsistAction_CIA_ABORT,
		chkpb.CheckInconsistAction_CIA_COMMIT:
		return true
	}
	return false
}

func NewSystemCheckPolicy(cls, act string) (*SystemCheckPolicy, error) {
	p := &SystemCheckPolicy{}
	if err := p.FindingClass.FromString(cls); err != nil {
		return nil, err
	}
	if err := p.RepairAction.FromString(act); err != nil {
		return nil, err
	}
	if !p.FindingClass.SupportsAction(p.RepairAction) {
		return nil, errors.Errorf("invalid repair policy %s", p)
	}
	return p, nil
}

func (p *SystemCheckPolicy) String() string {
	return p.FindingClass.String() + ":" + p.RepairAction.String()
}

func (p *SystemCheckPolicy) MarshalJSON() ([]byte, error) {
	return []byte(`"` + p.String() + `"`), nil
}

func (p *SystemCheckPolicy) UnmarshalJSON(in []byte) error {
	parts := strings.Split(strings.Trim(string(in), `"`), ":")
	if len(parts) != 2 {
		return errors.Errorf("invalid policy %q", in)
	}
	pol, err := NewSystemCheckPolicy(parts[0], parts[1])
	if err != nil {
		return err
	}
	*p = *pol

	return nil
}

func (p *SystemCheckPolicy) toPB() *mgmtpb.CheckInconsistPolicy {
	return &mgmtpb.CheckInconsistPolicy{
		InconsistCas: chkpb.CheckInconsistClass(p.FindingClass),
		InconsistAct: chkpb.CheckInconsistAction(p.RepairAction),
	}
}

func policyFromPB(pb *mgmtpb.CheckInconsistPolicy) *SystemCheckPolicy {
	return &SystemCheckPolicy{
		FindingClass: SystemCheckFindingClass(pb.InconsistCas),
		RepairAction: SystemCheckRepairAction(pb.InconsistAct),
	}
}

func CheckerPolicyClasses() []SystemCheckFindingClass {
	classes := make([]SystemCheckFindingClass, 0, len(chkpb.CheckInconsistClass_value))
	for _, val := range chkpb.CheckInconsistClass_value {
		classes = append(classes, SystemCheckFindingClass(val))
	}
	return classes
}

func CheckerPolicyActions() []SystemCheckRepairAction {
	actions := make([]SystemCheckRepairAction, 0, len(chkpb.CheckInconsistAction_value))
	for _, val := range chkpb.CheckInconsistAction_value {
		actions = append(actions, SystemCheckRepairAction(val))
	}
	return actions
}

type SystemCheckStartReq struct {
	unaryRequest
	msRequest

	Policies []*SystemCheckPolicy
	mgmtpb.CheckStartReq
}

func checkSetFlags(setFlags uint32, incompatFlags ...chkpb.CheckFlag) error {
	strFlags := make([]string, 0, len(incompatFlags))
	for _, flag := range incompatFlags {
		if setFlags&uint32(flag) != 0 {
			strFlags = append(strFlags, flag.String())
		}
	}
	if len(strFlags) <= 1 {
		return nil
	}

	return errors.Errorf("flags %s are mutually exclusive", strings.Join(strFlags, ", "))
}

// SystemCheckStart starts the system checker.
func SystemCheckStart(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckStartReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}
	if err := checkSetFlags(req.Flags, chkpb.CheckFlag_CF_FAILOUT, chkpb.CheckFlag_CF_NO_FAILOUT); err != nil {
		return err
	}
	if err := checkSetFlags(req.Flags, chkpb.CheckFlag_CF_AUTO, chkpb.CheckFlag_CF_NO_AUTO); err != nil {
		return err
	}

	req.CheckStartReq.Sys = req.getSystem(rpcClient)
	for _, p := range req.Policies {
		req.CheckStartReq.Policies = append(req.CheckStartReq.Policies, p.toPB())
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckStart(ctx, &req.CheckStartReq)
	})

	rpcClient.Debugf("DAOS system check start request: %s", pbutil.Debug(&req.CheckStartReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

type SystemCheckStopReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckStopReq
}

// SystemCheckStop stops the system checker.
func SystemCheckStop(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckStopReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}

	req.CheckStopReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckStop(ctx, &req.CheckStopReq)
	})

	rpcClient.Debugf("DAOS system check stop request: %s", pbutil.Debug(&req.CheckStopReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

type SystemCheckQueryReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckQueryReq
}

type SystemCheckStatus chkpb.CheckInstStatus

func (s SystemCheckStatus) String() string {
	return strings.TrimPrefix(chkpb.CheckInstStatus(s).String(), incStatusPrefix)
}

func (p SystemCheckStatus) MarshalJSON() ([]byte, error) {
	return []byte(`"` + p.String() + `"`), nil
}

const (
	SystemCheckStatusInit       = SystemCheckStatus(chkpb.CheckInstStatus_CIS_INIT)
	SystemCheckStatusRunning    = SystemCheckStatus(chkpb.CheckInstStatus_CIS_RUNNING)
	SystemCheckStatusCompleted  = SystemCheckStatus(chkpb.CheckInstStatus_CIS_COMPLETED)
	SystemCheckStatusStopped    = SystemCheckStatus(chkpb.CheckInstStatus_CIS_STOPPED)
	SystemCheckStatusFailed     = SystemCheckStatus(chkpb.CheckInstStatus_CIS_FAILED)
	SystemCheckStatusPaused     = SystemCheckStatus(chkpb.CheckInstStatus_CIS_PAUSED)
	SystemCheckStatusImplicated = SystemCheckStatus(chkpb.CheckInstStatus_CIS_IMPLICATED)
)

type SystemCheckScanPhase chkpb.CheckScanPhase

func (p SystemCheckScanPhase) String() string {
	return strings.TrimPrefix(chkpb.CheckScanPhase(p).String(), incScanPhasePrefix)
}

func (p SystemCheckScanPhase) Description() string {
	switch p {
	case SystemCheckScanPhasePrepare:
		return "Preparing check engine"
	case SystemCheckScanPhasePoolList:
		return "Comparing pool list on MS and storage nodes"
	case SystemCheckScanPhasePoolMembership:
		return "Comparing pool membership on MS and storage nodes"
	case SystemCheckScanPhasePoolCleanup:
		return "Cleaning up pool entries"
	case SystemCheckScanPhaseContainerList:
		return "Comparing container list on PS and storage nodes"
	case SystemCheckScanPhaseContainerCleanup:
		return "Cleaning up container entries"
	case SystemCheckScanPhaseDtxResync:
		return "DTX resync and cleanup"
	case SystemCheckScanPhaseObjectScrub:
		return "Scrubbing objects"
	case SystemCheckScanPhaseObjectRebuild:
		return "Rebuilding objects"
	case SystemCheckScanPhaseAggregation:
		return "EC and VOS aggregation"
	case SystemCheckScanPhaseDone:
		return "Check completed"
	default:
		return fmt.Sprintf("Unknown (%s)", p)
	}
}

func (p SystemCheckScanPhase) MarshalJSON() ([]byte, error) {
	return []byte(`"` + p.String() + `"`), nil
}

const (
	SystemCheckScanPhasePrepare          = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_PREPARE)
	SystemCheckScanPhasePoolList         = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_POOL_LIST)
	SystemCheckScanPhasePoolMembership   = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_POOL_MBS)
	SystemCheckScanPhasePoolCleanup      = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_POOL_CLEANUP)
	SystemCheckScanPhaseContainerList    = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_CONT_LIST)
	SystemCheckScanPhaseContainerCleanup = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_CONT_CLEANUP)
	SystemCheckScanPhaseDtxResync        = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_DTX_RESYNC)
	SystemCheckScanPhaseObjectScrub      = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_OBJ_SCRUB)
	SystemCheckScanPhaseObjectRebuild    = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_REBUILD)
	SystemCheckScanPhaseAggregation      = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_AGGREGATION)
	SystemCheckScanPhaseDone             = SystemCheckScanPhase(chkpb.CheckScanPhase_CSP_DONE)
)

// SystemCheckRepairChoice describes a possible means to repair a checker error.
type SystemCheckRepairChoice struct {
	Action SystemCheckRepairAction
	Info   string
}

// SystemCheckReport contains the results of a system check.
type SystemCheckReport struct {
	chkpb.CheckReport
}

func (r *SystemCheckReport) MarshalJSON() ([]byte, error) {
	type toJSON SystemCheckReport
	return json.Marshal(struct {
		Rank uint32 `json:"rank"`
		*toJSON
	}{
		Rank:   r.Rank,
		toJSON: (*toJSON)(r),
	})
}

// RepairChoices lists all possible repair options for this particular report.
func (r *SystemCheckReport) RepairChoices() []*SystemCheckRepairChoice {
	if r == nil {
		return nil
	}

	choices := make([]*SystemCheckRepairChoice, len(r.ActChoices))
	for i, c := range r.ActChoices {
		info := r.ActMsgs[i]
		// FIXME DAOS-12189: Use the details instead because the messages
		// are too generic. Longer-term, only the messages should be
		// user-visible.
		if len(strings.Fields(r.ActDetails[i])) > 1 {
			info = r.ActDetails[i]
		}
		choices[i] = &SystemCheckRepairChoice{
			Action: SystemCheckRepairAction(c),
			Info:   info,
		}
	}

	return choices
}

// IsInteractive indicates whether this report requires user interaction to make a repair choice.
func (r *SystemCheckReport) IsInteractive() bool {
	return r.Action == chkpb.CheckInconsistAction_CIA_INTERACT
}

// IsStale indicates whether this report was awaiting user interaction when it became stale. Stale
// reports are still valid but can't be repaired without re-running the checker on the affected
// pool.
func (r *SystemCheckReport) IsStale() bool {
	return r.Action == chkpb.CheckInconsistAction_CIA_STALE
}

// IsRemovedPool indicates whether the error detected in this report indicates a missing pool.
func (r *SystemCheckReport) IsRemovedPool() bool {
	return r.Action == chkpb.CheckInconsistAction_CIA_DISCARD &&
		(r.Class == chkpb.CheckInconsistClass_CIC_POOL_NONEXIST_ON_ENGINE ||
			r.Class == chkpb.CheckInconsistClass_CIC_POOL_NONEXIST_ON_MS)
}

// IsDryRun indicates whether this report was for a dry run. In a dry run, the resolution was not
// actually applied.
func (r *SystemCheckReport) IsDryRun() bool {
	if r == nil {
		return false
	}
	return r.Result == int32(chkpb.CheckResult_DRY_RUN)
}

// Resolution returns a string describing the action taken to resolve this report.
func (r *SystemCheckReport) Resolution() string {
	msg := SystemCheckRepairAction(r.Action).String()
	if len(r.ActMsgs) == 1 {
		msg += ": " + r.ActMsgs[0]
	}
	return msg
}

// SystemCheckStatistics contains statistics about the inconsistencies discovered by the checker.
type SystemCheckStatistics struct {
	NumTotal    uint32 `json:"num_inconsist_total"`
	NumRepaired uint32 `json:"num_inconsist_repaired"`
	NumIgnored  uint32 `json:"num_inconsist_ignored"`
	NumFailed   uint32 `json:"num_inconsist_failed"`
}

// SystemCheckRankInfo provides some basic information about the status of the check on a rank.
type SystemCheckRankInfo struct {
	Rank    ranklist.Rank            `json:"rank"`
	Status  string                   `json:"status"`
	Phase   string                   `json:"phase"`
	Targets []*SystemCheckTargetInfo `json:"targets"`
}

// SystemCheckTargetInfo contains check info for an individual target.
type SystemCheckTargetInfo struct {
	Rank      ranklist.Rank          `json:"rank"`
	Target    uint32                 `json:"target"`
	Status    string                 `json:"status"`
	StartTime time.Time              `json:"-"`
	StopTime  time.Time              `json:"-"`
	Remaining time.Duration          `json:"-"`
	Stats     *SystemCheckStatistics `json:"statistics"`
}

func timeString(t time.Time) string {
	if t.IsZero() {
		return ""
	}
	return common.FormatTime(t)
}

func (t *SystemCheckTargetInfo) MarshalJSON() ([]byte, error) {
	type toJSON SystemCheckTargetInfo
	return json.Marshal(&struct {
		*toJSON
		StartTime string  `json:"start_time"`
		StopTime  string  `json:"stop_time,omitempty"`
		Remaining float64 `json:"remaining,omitempty"`
	}{
		toJSON:    (*toJSON)(t),
		StartTime: timeString(t.StartTime),
		StopTime:  timeString(t.StopTime),
		Remaining: t.Remaining.Seconds(),
	})
}

type RawRankMap map[ranklist.Rank]*mgmtpb.CheckQueryPool

type SystemCheckPoolInfo struct {
	RawRankInfo RawRankMap             `json:"-"`
	UUID        string                 `json:"uuid"`
	Label       string                 `json:"label,omitempty"`
	Status      string                 `json:"status"`
	Phase       string                 `json:"phase"`
	StartTime   time.Time              `json:"-"`
	StopTime    time.Time              `json:"-"`
	Remaining   time.Duration          `json:"-"`
	Ranks       []*SystemCheckRankInfo `json:"ranks"`
}

// rankCount excludes the entry whose rank cannot be identified.
func (p *SystemCheckPoolInfo) rankCount() int {
	return len(p.Ranks)
}

func (p *SystemCheckPoolInfo) MarshalJSON() ([]byte, error) {
	type toJSON SystemCheckPoolInfo
	return json.Marshal(&struct {
		*toJSON
		RankCount int     `json:"rank_count"`
		StartTime string  `json:"start_time"`
		StopTime  string  `json:"stop_time,omitempty"`
		Remaining float64 `json:"remaining,omitempty"`
	}{
		toJSON:    (*toJSON)(p),
		RankCount: p.rankCount(),
		StartTime: timeString(p.StartTime),
		StopTime:  timeString(p.StopTime),
		Remaining: p.Remaining.Seconds(),
	})
}

func (p *SystemCheckPoolInfo) String() string {
	var remainingOrStopTime string
	if !p.StopTime.IsZero() {
		remainingOrStopTime = fmt.Sprintf(" stopped: %s", common.FormatTime(p.StopTime))
	} else if p.Remaining > 0 {
		remainingOrStopTime = fmt.Sprintf(" remaining: %s", p.Remaining)
	}
	timeStr := ""
	if !p.StartTime.IsZero() {
		timeStr = fmt.Sprintf(", started: %s%s", common.FormatTime(p.StartTime), remainingOrStopTime)
	}
	return fmt.Sprintf("Pool %s: %d %s, status: %s, phase: %s%s",
		p.UUID, p.rankCount(), common.Pluralise("rank", p.rankCount()), p.Status, p.Phase, timeStr)
}

func (p *SystemCheckPoolInfo) Unchecked() bool {
	return p.Status == chkpb.CheckPoolStatus_CPS_UNCHECKED.String()
}

func getQueryPoolRank(pool *mgmtpb.CheckQueryPool) ranklist.Rank {
	if len(pool.Targets) == 0 {
		return ranklist.NilRank
	}
	return ranklist.Rank(pool.Targets[0].Rank)
}

func isPoolCheckInProgress(status chkpb.CheckPoolStatus) bool {
	return status == chkpb.CheckPoolStatus_CPS_CHECKING || status == chkpb.CheckPoolStatus_CPS_PENDING
}

func remainingDuration(inProgress bool, seconds uint64) time.Duration {
	if !inProgress {
		// Done - no time remaining
		return 0
	}
	return time.Duration(seconds) * time.Second
}

func stopTime(inProgress bool, timestamp uint64) time.Time {
	if inProgress {
		// Hasn't stopped yet
		return time.Time{}
	}
	return time.Unix(int64(timestamp), 0)
}

func isTargetCheckInProgress(status chkpb.CheckInstStatus) bool {
	return status == chkpb.CheckInstStatus_CIS_RUNNING
}

func getPoolCheckInfo(pbPools []*mgmtpb.CheckQueryPool) map[string]*SystemCheckPoolInfo {
	pools := make(map[string]*SystemCheckPoolInfo)

	for _, pbPool := range pbPools {
		poolRank := getQueryPoolRank(pbPool)
		var rankInfo *SystemCheckRankInfo
		if poolRank != ranklist.NilRank {
			rankInfo = &SystemCheckRankInfo{
				Rank:   poolRank,
				Status: pbPool.Status.String(),
				Phase:  pbPool.Phase.String(),
			}
		}

		if _, found := pools[pbPool.Uuid]; !found {
			pools[pbPool.Uuid] = &SystemCheckPoolInfo{
				RawRankInfo: make(RawRankMap),
				UUID:        pbPool.Uuid,
				// For the moment, ignore potential differences in these details
				// across multiple ranks.
				Status:    pbPool.Status.String(),
				Phase:     pbPool.Phase.String(),
				StartTime: time.Unix(int64(pbPool.Time.StartTime), 0),
				StopTime:  stopTime(isPoolCheckInProgress(pbPool.Status), pbPool.Time.MiscTime),
				Remaining: remainingDuration(isPoolCheckInProgress(pbPool.Status), pbPool.Time.MiscTime),
			}
		}

		if rankInfo == nil {
			continue
		}

		for _, pbTarget := range pbPool.Targets {
			tInfo := &SystemCheckTargetInfo{
				Rank:      ranklist.Rank(pbTarget.Rank),
				Target:    pbTarget.Target,
				Status:    pbTarget.Status.String(),
				StartTime: time.Unix(int64(pbTarget.Time.StartTime), 0),
				StopTime:  stopTime(isTargetCheckInProgress(pbTarget.Status), pbTarget.Time.MiscTime),
				Remaining: remainingDuration(isTargetCheckInProgress(pbTarget.Status), pbTarget.Time.MiscTime),
				Stats: &SystemCheckStatistics{
					NumTotal:    pbTarget.Inconsistency.Total,
					NumRepaired: pbTarget.Inconsistency.Repaired,
					NumIgnored:  pbTarget.Inconsistency.Ignored,
					NumFailed:   pbTarget.Inconsistency.Failed,
				},
			}
			rankInfo.Targets = append(rankInfo.Targets, tInfo)
		}

		sortedTargets := rankInfo.Targets
		sort.Slice(sortedTargets, func(i, j int) bool {
			if sortedTargets[i].Rank == sortedTargets[j].Rank {
				return sortedTargets[i].Target < sortedTargets[j].Target
			}
			return sortedTargets[i].Rank < sortedTargets[j].Rank
		})
		rankInfo.Targets = sortedTargets

		pools[pbPool.Uuid].Ranks = append(pools[pbPool.Uuid].Ranks, rankInfo)

		pools[pbPool.Uuid].RawRankInfo[poolRank] = pbPool
	}

	for _, pool := range pools {
		sortedRanks := pool.Ranks
		sort.Slice(sortedRanks, func(i, j int) bool {
			if sortedRanks[i].Rank == sortedRanks[j].Rank {
				return sortedRanks[i].Rank < sortedRanks[j].Rank
			}
			return sortedRanks[i].Rank < sortedRanks[j].Rank
		})
		pool.Ranks = sortedRanks
	}

	return pools
}

type SystemCheckQueryResp struct {
	Status    SystemCheckStatus    `json:"status"`
	ScanPhase SystemCheckScanPhase `json:"scan_phase"`
	StartTime time.Time            `json:"start_time"`
	Leader    ranklist.Rank        `json:"leader"`

	Pools   map[string]*SystemCheckPoolInfo `json:"pools"`
	Reports []*SystemCheckReport            `json:"reports"`
}

func (r *SystemCheckQueryResp) MarshalJSON() ([]byte, error) {
	type toJSON SystemCheckQueryResp
	return json.Marshal(struct {
		StartTime string `json:"start_time"`
		StopTime  string `json:"stop_time,omitempty"`
		*toJSON
	}{
		StartTime: common.FormatTime(r.StartTime),
		StopTime:  r.StopTimeFormatted(),
		toJSON:    (*toJSON)(r),
	})
}

// StopTimeFormatted returns the stop time of the check instance as a timestamp-formatted string.
func (r *SystemCheckQueryResp) StopTimeFormatted() string {
	st := r.StopTime()
	if st.IsZero() {
		return ""
	}
	return common.FormatTime(st)
}

// StopTime returns the stop time of the check instance.
func (r *SystemCheckQueryResp) StopTime() time.Time {
	if r.Status == SystemCheckStatusRunning {
		return time.Time{}
	}
	var stopTime time.Time
	for _, p := range r.Pools {
		// If any pool doesn't have a stop time, the check instance is still running.
		if p.StopTime.IsZero() {
			return time.Time{}
		}
		if p.StopTime.After(stopTime) {
			stopTime = p.StopTime
		}
	}
	return stopTime
}

// SystemCheckQuery queries the system checker status.
func SystemCheckQuery(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckQueryReq) (*SystemCheckQueryResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	req.CheckQueryReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckQuery(ctx, &req.CheckQueryReq)
	})

	rpcClient.Debugf("DAOS system check query request: %s", pbutil.Debug(&req.CheckQueryReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}
	pbResp := new(mgmtpb.CheckQueryResp)
	if err := convertMSResponse(ur, pbResp); err != nil {
		return nil, err
	}

	resp := &SystemCheckQueryResp{
		Status:    SystemCheckStatus(pbResp.GetInsStatus()),
		ScanPhase: SystemCheckScanPhase(pbResp.GetInsPhase()),
		StartTime: time.Unix(int64(pbResp.GetTime().GetStartTime()), 0),
		Pools:     getPoolCheckInfo(pbResp.GetPools()),
		Leader:    ranklist.Rank(pbResp.Leader),
	}
	for _, pbReport := range pbResp.GetReports() {
		rpt := new(SystemCheckReport)
		proto.Merge(rpt, pbReport)
		resp.Reports = append(resp.Reports, rpt)
	}

	// Sort reports by class, then sequence for consistent ordering.
	sort.Slice(resp.Reports, func(i, j int) bool {
		if resp.Reports[i].Class != resp.Reports[j].Class {
			return resp.Reports[i].Class < resp.Reports[j].Class
		}
		return resp.Reports[i].Seq < resp.Reports[j].Seq
	})

	return resp, nil
}

type SystemCheckGetPolicyReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckGetPolicyReq
}

func (r *SystemCheckGetPolicyReq) SetClasses(classes []SystemCheckFindingClass) {
	for _, cls := range classes {
		r.CheckGetPolicyReq.Classes = append(r.CheckGetPolicyReq.Classes, chkpb.CheckInconsistClass(cls))
	}
}

type SystemCheckGetPolicyResp struct {
	CheckerFlags SystemCheckFlags     `json:"checker_flags"`
	Policies     []*SystemCheckPolicy `json:"policies"`
}

// SystemCheckGetPolicy queries the system checker properties.
func SystemCheckGetPolicy(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckGetPolicyReq) (*SystemCheckGetPolicyResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	req.CheckGetPolicyReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckGetPolicy(ctx, &req.CheckGetPolicyReq)
	})

	rpcClient.Debugf("DAOS system check get-policy request: %s", pbutil.Debug(&req.CheckGetPolicyReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}
	ms, err := ur.getMSResponse()
	if err != nil {
		return nil, err
	}

	resp := new(SystemCheckGetPolicyResp)
	if pbResp, ok := ms.(*mgmtpb.CheckGetPolicyResp); ok {
		resp.CheckerFlags = SystemCheckFlags(pbResp.Flags)
		for _, p := range pbResp.Policies {
			resp.Policies = append(resp.Policies, policyFromPB(p))
		}
	} else {
		return nil, errors.Errorf("unexpected response type %T", ms)
	}
	return resp, nil
}

type SystemCheckSetPolicyReq struct {
	unaryRequest
	msRequest

	ResetToDefaults bool
	AllInteractive  bool
	Policies        []*SystemCheckPolicy
	mgmtpb.CheckSetPolicyReq
}

// SystemCheckSetPolicy sets the system checker properties.
func SystemCheckSetPolicy(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckSetPolicyReq) error {
	switch {
	case req == nil:
		return errors.Errorf("nil %T", req)
	case len(req.Policies) == 0 && !(req.AllInteractive || req.ResetToDefaults):
		return errors.New("no policies specified")
	case len(req.Policies) > 0 && (req.AllInteractive || req.ResetToDefaults):
		return errors.New("cannot specify policy list and AllInteractive or ResetToDefaults")
	}

	req.CheckSetPolicyReq.Sys = req.getSystem(rpcClient)
	if req.AllInteractive || req.ResetToDefaults {
		action := chkpb.CheckInconsistAction_CIA_INTERACT
		if req.ResetToDefaults {
			action = chkpb.CheckInconsistAction_CIA_DEFAULT
		}
		for _, cls := range CheckerPolicyClasses() {
			req.CheckSetPolicyReq.Policies = append(req.CheckSetPolicyReq.Policies, &mgmtpb.CheckInconsistPolicy{
				InconsistCas: chkpb.CheckInconsistClass(cls),
				InconsistAct: action,
			})
		}
	} else {
		for _, p := range req.Policies {
			req.CheckSetPolicyReq.Policies = append(req.CheckSetPolicyReq.Policies, p.toPB())
		}
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckSetPolicy(ctx, &req.CheckSetPolicyReq)
	})

	rpcClient.Debugf("DAOS system check set-policy request: %s", pbutil.Debug(&req.CheckSetPolicyReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

type SystemCheckRepairReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckActReq
}

func (r *SystemCheckRepairReq) SetAction(action int32) error {
	if _, ok := chkpb.CheckInconsistAction_name[action]; !ok {
		return errors.Errorf("invalid action %d", action)
	}
	r.Act = chkpb.CheckInconsistAction(action)
	return nil
}

// SystemCheckRepair sends a request to the system checker to indicate
// what the desired repair action is for a reported inconsistency.
func SystemCheckRepair(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckRepairReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}

	req.CheckActReq.Sys = req.getSystem(rpcClient)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckRepair(ctx, &req.CheckActReq)
	})

	rpcClient.Debugf("DAOS system check repair request: %s", pbutil.Debug(&req.CheckActReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return ur.getMSError()
}

// CheckEngineRepairReq contains a repair request for a specific engine.
type CheckEngineRepairReq struct {
	unaryRequest

	ctlpb.CheckEngineActReq
}

// CheckEngineRepairResp contains the engine response for a repair request.
type CheckEngineRepairResp struct {
	ctlpb.CheckEngineActResp
}

// CheckEngineRepair directs a repair request to a specific engine.
//
// NB: This is an inter-server RPC.
func CheckEngineRepair(ctx context.Context, rpcClient UnaryInvoker, req *CheckEngineRepairReq) (*CheckEngineRepairResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	if req.Req == nil {
		return nil, errors.Errorf("no action request included in %T", req)
	}

	if len(req.HostList) != 1 {
		return nil, errors.Errorf("CheckEngineRepair requires exactly one host")
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return ctlpb.NewCtlSvcClient(conn).CheckEngineRepair(ctx, &req.CheckEngineActReq)
	})

	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, errors.Wrap(err, "gRPC call")
	}

	if len(ur.Responses) == 0 {
		return nil, errors.New("no host responses")
	}

	pbResp, ok := ur.Responses[0].Message.(*ctlpb.CheckEngineActResp)
	if !ok {
		return nil, errors.Errorf("bad response type %T", ur.Responses[0].Message)
	}

	return &CheckEngineRepairResp{
		CheckEngineActResp: *pbResp,
	}, nil
}

// SystemCheckEngineReportReq contains parameters to be passed to SystemCheckEngineReport.
type SystemCheckEngineReportReq struct {
	unaryRequest
	msRequest

	sharedpb.CheckReportReq
}

// SystemCheckEngineReportResp contains the response from the SystemCheckEngineReport RPC.
type SystemCheckEngineReportResp struct {
	sharedpb.CheckReportResp
}

// SystemCheckEngineReport registers a checker report for an individual rank with the management service.
//
// NB: This is an inter-server RPC.
func SystemCheckEngineReport(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckEngineReportReq) (*SystemCheckEngineReportResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	if req.Report == nil {
		return nil, errors.Errorf("no check report in %T", req)
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckEngineReport(ctx, &req.CheckReportReq)
	})

	rpcClient.Debugf("DAOS system check report request: %s", pbutil.Debug(&req.CheckReportReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, errors.Wrap(err, "gRPC call")
	}

	if err := ur.getMSError(); err != nil {
		return nil, errors.Wrap(err, "MS error")
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, errors.Wrap(err, "checking MS response")
	}

	pbResp, ok := msResp.(*sharedpb.CheckReportResp)
	if !ok {
		return nil, errors.Errorf("unexpected response type %T", msResp)
	}

	resp := new(SystemCheckEngineReportResp)
	resp.CheckReportResp = *pbResp

	return resp, nil
}

// SystemCheckRegPoolReq contains parameters to be passed to SystemCheckRegPool.
type SystemCheckRegPoolReq struct {
	unaryRequest
	msRequest

	sharedpb.CheckRegPoolReq
}

// SystemCheckRegPoolResp contains the response from the SystemCheckRegPool RPC.
type SystemCheckRegPoolResp struct {
	sharedpb.CheckRegPoolResp
}

// SystemCheckRegPool registers a pool with the management service for the checker.
//
// NB: This is an inter-server RPC.
func SystemCheckRegPool(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckRegPoolReq) (*SystemCheckRegPoolResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckRegPool(ctx, &req.CheckRegPoolReq)
	})

	rpcClient.Debugf("DAOS system check register pool request: %s", pbutil.Debug(&req.CheckRegPoolReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, errors.Wrap(err, "gRPC call")
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, errors.Wrap(err, "checking MS response")
	}

	pbResp, ok := msResp.(*sharedpb.CheckRegPoolResp)
	if !ok {
		return nil, errors.Errorf("unexpected response type %T", msResp)
	}

	resp := new(SystemCheckRegPoolResp)
	resp.CheckRegPoolResp = *pbResp

	return resp, nil
}

// SystemCheckDeregPoolReq contains parameters to be passed to SystemCheckDeregPool.
type SystemCheckDeregPoolReq struct {
	unaryRequest
	msRequest

	sharedpb.CheckDeregPoolReq
}

// SystemCheckDeregPoolResp contains the response from the SystemCheckDeregPool RPC.
type SystemCheckDeregPoolResp struct {
	sharedpb.CheckDeregPoolResp
}

// SystemCheckDeregPool de-registers a pool with the management service for the checker.
//
// NB: This is an inter-server RPC.
func SystemCheckDeregPool(ctx context.Context, rpcClient UnaryInvoker, req *SystemCheckDeregPoolReq) (*SystemCheckDeregPoolResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).SystemCheckDeregPool(ctx, &req.CheckDeregPoolReq)
	})

	rpcClient.Debugf("DAOS system check de-register pool request: %s", pbutil.Debug(&req.CheckDeregPoolReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, errors.Wrap(err, "gRPC call")
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, errors.Wrap(err, "checking MS response")
	}

	pbResp, ok := msResp.(*sharedpb.CheckDeregPoolResp)
	if !ok {
		return nil, errors.Errorf("unexpected response type %T", msResp)
	}

	resp := new(SystemCheckDeregPoolResp)
	resp.CheckDeregPoolResp = *pbResp

	return resp, nil
}

// CheckLeaderReq is a request for a message to be sent to the checker leader.
type CheckLeaderReq struct {
	unaryRequest
	msRequest

	mgmtpb.CheckLeaderReq
}

// CheckLeaderResp contains the response from the checker leader.
type CheckLeaderResp struct {
	mgmtpb.CheckLeaderResp
}

// CheckLeaderForward forwards a request to the checker leader.
//
// NB: This is an inter-server RPC. It will only be successful when it is sent to the checker leader.
func CheckLeaderForward(ctx context.Context, rpcClient UnaryInvoker, req *CheckLeaderReq) (*CheckLeaderResp, error) {
	if req == nil {
		return nil, errors.Errorf("nil %T", req)
	}

	if req.Req == nil {
		return nil, errors.Errorf("no forwarded request included in %T", req)
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).CheckLeaderDrpc(ctx, &req.CheckLeaderReq)
	})

	rpcClient.Debugf("DAOS check leader forward request: %s", pbutil.Debug(&req.CheckLeaderReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, errors.Wrap(err, "gRPC call")
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, errors.Wrap(err, "checking MS response")
	}

	pbResp, ok := msResp.(*mgmtpb.CheckLeaderResp)
	if !ok {
		return nil, errors.Errorf("unexpected response type %T", msResp)
	}
	return &CheckLeaderResp{
		CheckLeaderResp: *pbResp,
	}, nil
}
