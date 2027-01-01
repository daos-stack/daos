//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"os/user"
	"slices"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/dustin/go-humanize"
	"github.com/dustin/go-humanize/english"
	"github.com/google/uuid"
	"github.com/pkg/errors"
	"google.golang.org/grpc"
	"google.golang.org/protobuf/proto"

	pbUtil "github.com/daos-stack/daos/src/control/common/proto"
	"github.com/daos-stack/daos/src/control/common/proto/convert"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/fault"
	"github.com/daos-stack/daos/src/control/fault/code"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/server/storage"
	"github.com/daos-stack/daos/src/control/system"
)

const (
	// PoolCreateTimeout defines the amount of time a pool create
	// request can take before being timed out.
	PoolCreateTimeout = 10 * time.Minute // be generous for large pools
	// DefaultPoolTimeout is the default timeout for a pool request.
	DefaultPoolTimeout = 5 * time.Minute
)

// defaultPoolWaitRetry is the interval between PoolQuery polls while waiting
// for a pool to reach a target state. Overridable for testing.
const defaultPoolWaitRetry = 1 * time.Second

// Pool create error conditions.
var (
	errPoolCreateFirstTierZeroBytes = errors.New("can't create pool with 0 byte first tier")
	errPoolCreateFirstTierRatioZero = errors.New("can't create pool with 0.0 first tier ratio")
)

// checkUUID is a helper function for validating that the supplied
// UUID string parses as a valid UUID.
func checkUUID(uuidStr string) error {
	_, err := uuid.Parse(uuidStr)
	return errors.Wrapf(err, "invalid UUID %q", uuidStr)
}

// formatNameGroup converts system names to principals, If user or group is not
// provided, the effective user and/or effective group will be used.
func formatNameGroup(usr string, grp string) (string, string, error) {
	if usr == "" || grp == "" {
		eUsr, err := user.Current()
		if err != nil {
			return "", "", err
		}

		if usr == "" {
			usr = eUsr.Username
		}
		if grp == "" {
			gid := eUsr.Gid
			eGrp, err := user.LookupGroupId(gid)
			if err != nil {
				return "", "", err
			}

			grp = eGrp.Name
		}
	}

	if usr != "" && !strings.Contains(usr, "@") {
		usr += "@"
	}

	if grp != "" && !strings.Contains(grp, "@") {
		grp += "@"
	}

	return usr, grp, nil
}

func convertPoolProps(in []*daos.PoolProperty, setProp bool) ([]*mgmtpb.PoolProperty, error) {
	out := make([]*mgmtpb.PoolProperty, len(in))
	allProps := daos.PoolProperties()

	for i, prop := range in {
		if prop == nil {
			return nil, errors.New("nil property")
		}
		out[i] = &mgmtpb.PoolProperty{
			Number: prop.Number,
		}

		// Perform one last set of validations, belt-and-suspenders
		// to guard against a manually-created request with bad
		// properties.
		p, err := allProps.GetProperty(prop.Name)
		if err != nil {
			return nil, err
		}
		if byteVal, err := prop.Value.GetBytes(); err == nil {
			// Byte values bypass the string round-trip validation
			// below because base64-encoding and re-parsing would
			// fail for properties without a byte-aware handler.
			out[i].SetValueBytes(byteVal)
			continue
		}

		if setProp {
			if err := p.SetValue(prop.StringValue()); err != nil {
				return nil, err
			}
			if p.String() != prop.String() {
				return nil, errors.Errorf("%s: unexpected key/val", prop)
			}
		}

		if num, err := prop.Value.GetNumber(); err == nil {
			out[i].SetValueNumber(num)
		} else if prop.Value.IsSet() {
			out[i].SetValueString(prop.Value.String())
		} else {
			// not set; just skip it
			continue
		}
	}

	return out, nil
}

func (pcr *PoolCreateReq) MarshalJSON() ([]byte, error) {
	props, err := convertPoolProps(pcr.Properties, true)
	if err != nil {
		return nil, err
	}

	var acl []string
	if pcr.ACL != nil {
		acl = pcr.ACL.Entries
	}

	type toJSON PoolCreateReq
	return json.Marshal(struct {
		UUID       string                 `json:"uuid,omitempty"`
		Properties []*mgmtpb.PoolProperty `json:"properties"`
		ACL        []string               `json:"acl"`
		*toJSON
	}{
		UUID: func() string {
			if pcr.UUID == uuid.Nil {
				return ""
			}
			return pcr.UUID.String()
		}(),
		Properties: props,
		ACL:        acl,
		toJSON:     (*toJSON)(pcr),
	})
}

type (
	// poolRequest is an embeddable struct containing methods common
	// to all pool requests.
	poolRequest struct {
		msRequest
		unaryRequest
		retryableRequest
	}
)

func (r *poolRequest) getDeadline() time.Time {
	// If the request has a custom deadline, use that.
	if !r.deadline.IsZero() {
		return r.deadline
	}
	r.SetTimeout(DefaultPoolTimeout)
	return r.deadline
}

func (r *poolRequest) canRetry(reqErr error, try uint) bool {
	// If the request has set a custom retry test function, use it.
	if r.retryTestFn != nil {
		return r.retryTestFn(reqErr, try)
	}

	// Otherwise, apply a default retry test to all pool requests.
	return poolRequestCanRetry(reqErr)
}

// poolRequestCanRetry is the default retry test of the pool requests.
func poolRequestCanRetry(reqErr error) bool {
	switch e := reqErr.(type) {
	case daos.Status:
		switch e {
		// These pool errors can be retried.
		case daos.TimedOut, daos.GroupVersionMismatch,
			daos.TryAgain, daos.OutOfGroup, daos.Unreachable,
			daos.Excluded, daos.MercuryError:
			return true
		default:
			return false
		}
	case *fault.Fault:
		switch e.Code {
		case code.ServerDataPlaneNotStarted, code.SystemPoolLocked:
			return true
		default:
			return false
		}
	default:
		return false
	}
}

type (
	// PoolCreateReq contains the parameters for a pool create request.
	PoolCreateReq struct {
		poolRequest
		UUID             uuid.UUID            `json:"uuid,omitempty"` // Optional UUID; auto-generate if not supplied
		User             string               `json:"user"`
		UserGroup        string               `json:"user_group"`
		ACL              *AccessControlList   `json:"-"`
		NumSvcReps       uint32               `json:"num_svc_reps"`
		Properties       []*daos.PoolProperty `json:"-"`
		TotalBytes       uint64               `json:"total_bytes"`       // Auto-sizing param
		TierRatio        []float64            `json:"tier_ratio"`        // Auto-sizing param
		NumRanks         uint32               `json:"num_ranks"`         // Auto-sizing param
		Ranks            []ranklist.Rank      `json:"ranks"`             // Manual-sizing param
		UnavailableRanks []ranklist.Rank      `json:"unavailable_ranks"` // Pool-map-only DOWNOUT entries; merged with MS-populated set
		TierBytes        []uint64             `json:"tier_bytes"`        // Per-rank values
		MemRatio         float32              `json:"mem_ratio"`         // mem_file_size:meta_blob_size
	}

	// PoolCreateResp contains the response from a pool create request.
	PoolCreateResp struct {
		UUID          string   `json:"uuid"`
		Leader        uint32   `json:"svc_ldr"`
		SvcReps       []uint32 `json:"svc_reps"`
		TgtRanks      []uint32 `json:"tgt_ranks"`
		TierBytes     []uint64 `json:"tier_bytes"`       // Per-rank storage tier sizes.
		MemFileBytes  uint64   `json:"mem_file_bytes"`   // Per-rank. MD-on-SSD mode only.
		MdOnSsdActive bool     `json:"md_on_ssd_active"` // MD-on-SSD mode.
	}
)

type maxPoolSizeGetter func(*PoolCreateReq) (uint64, uint64, error)

func poolCreateReqChkSizes(log debugLogger, getMaxPoolSz maxPoolSizeGetter, req *PoolCreateReq) error {
	hasTotBytes := req.TotalBytes > 0
	hasTierBytes := len(req.TierBytes) == 2
	hasNoTierBytes := len(req.TierBytes) == 0
	hasTierRatio := len(req.TierRatio) == 2
	hasNoTierRatio := len(req.TierRatio) == 0

	switch {
	case hasTierBytes && hasNoTierRatio && !hasTotBytes:
		if req.TierBytes[0] == 0 {
			return errPoolCreateFirstTierZeroBytes
		}
		// Storage sizes have been written to TierBytes in request (manual-size).
		log.Debugf("manual-size pool create mode: %+v", req)

	case hasNoTierBytes && hasTierRatio && hasTotBytes:
		if req.TierRatio[0] == 0 {
			return errPoolCreateFirstTierRatioZero
		}
		// Storage tier ratios and total pool size given, distribution of space across
		// ranks to be calculated on the server side (auto-total-size).
		log.Debugf("auto-total-size pool create mode: %+v", req)

	case hasNoTierBytes && hasTierRatio && !hasTotBytes:
		if req.TierRatio[0] == 0 {
			return errPoolCreateFirstTierRatioZero
		}
		availRatio := req.TierRatio[0]
		if req.TierRatio[1] != availRatio {
			return errors.New("different tier ratios with no total size is not supported")
		}
		req.TierRatio = nil
		// Storage tier ratios specified without a total size, use specified fraction of
		// available space (auto-percentage-size).
		scmBytes, nvmeBytes, err := getMaxPoolSz(req)
		if err != nil {
			return err
		}
		req.TierBytes = []uint64{
			uint64(float64(scmBytes) * availRatio),
			uint64(float64(nvmeBytes) * availRatio),
		}
		if req.TierBytes[0] == 0 {
			return errors.Errorf("Not enough SCM storage available with ratio %d%%: "+
				"SCM storage capacity or ratio should be increased",
				int(availRatio*100))
		}
		log.Debugf("auto-percentage-size pool create mode: %+v", req)

	default:
		return errors.Errorf("unexpected parameters in pool create request: %+v", req)
	}

	return nil
}

func poolCreateGenPBReq(ctx context.Context, rpcClient UnaryInvoker, in *PoolCreateReq) (out *mgmtpb.PoolCreateReq, err error) {
	// ensure pool ownership is set up correctly
	in.User, in.UserGroup, err = formatNameGroup(in.User, in.UserGroup)
	if err != nil {
		return
	}

	getMaxPoolSz := func(createReq *PoolCreateReq) (uint64, uint64, error) {
		return getMaxPoolSize(ctx, rpcClient, createReq)
	}

	if err = poolCreateReqChkSizes(rpcClient, getMaxPoolSz, in); err != nil {
		return
	}

	out = new(mgmtpb.PoolCreateReq)
	if err = convert.Types(in, out); err != nil {
		return
	}

	if out.Uuid == "" {
		out.Uuid = uuid.New().String()
	}
	return
}

// PoolCreate performs a pool create operation on a DAOS Management Server instance.
// Default values for missing request parameters (e.g. owner/group) are generated when
// appropriate.
func PoolCreate(ctx context.Context, rpcClient UnaryInvoker, req *PoolCreateReq) (*PoolCreateResp, error) {
	pbReq, err := poolCreateGenPBReq(ctx, rpcClient, req)
	if err != nil {
		return nil, errors.Wrap(err, "failed to generate PoolCreate request")
	}
	pbReq.Sys = req.getSystem(rpcClient)

	// TODO: Set this timeout based on the SCM size, when we have a
	// better understanding of the relationship.
	req.SetTimeout(PoolCreateTimeout)
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolCreate(ctx, pbReq)
	})

	rpcClient.Debugf("Create DAOS pool request: %+v\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	pcr := new(PoolCreateResp)
	if err := convertMSResponse(ur, pcr); err != nil {
		return nil, errors.Wrap(err, "pool create failed")
	}
	if pcr.UUID == "" {
		pcr.UUID = pbReq.Uuid
	}

	return pcr, nil
}

// PoolDestroyReq contains the parameters for a pool destroy request.
type PoolDestroyReq struct {
	poolRequest
	ID        string
	Recursive bool // Remove pool and any child containers.
	Force     bool
}

// PoolDestroy performs a pool destroy operation on a DAOS Management Server instance.
func PoolDestroy(ctx context.Context, rpcClient UnaryInvoker, req *PoolDestroyReq) error {
	pbReq := &mgmtpb.PoolDestroyReq{
		Sys:       req.getSystem(rpcClient),
		Id:        req.ID,
		Recursive: req.Recursive,
		Force:     req.Force,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolDestroy(ctx, pbReq)
	})

	rpcClient.Debugf("Destroy DAOS pool request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	if err := ur.getMSError(); err != nil {
		// If the error is due to a retried destroy failing to find
		// the pool, then we can assume that the pool was destroyed
		// via a server-side cleanup and we can intercept it. Everything
		// else is still an error.
		if !(ur.retryCount > 0 && system.IsPoolNotFound(err)) {
			return errors.Wrap(err, "pool destroy failed")
		}
	}

	return nil
}

// PoolUpgradeReq contains the parameters for a pool upgrade request.
type PoolUpgradeReq struct {
	poolRequest
	ID string
}

// PoolUpgrade performs a pool upgrade operation on a DAOS Management Server instance.
func PoolUpgrade(ctx context.Context, rpcClient UnaryInvoker, req *PoolUpgradeReq) error {
	pbReq := &mgmtpb.PoolUpgradeReq{
		Sys: req.getSystem(rpcClient),
		Id:  req.ID,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolUpgrade(ctx, pbReq)
	})

	rpcClient.Debugf("Upgrade DAOS pool request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return errors.Wrap(ur.getMSError(), "pool upgrade failed")
}

// PoolEvictReq contains the parameters for a pool evict request.
type PoolEvictReq struct {
	poolRequest
	ID      string
	Handles []string
}

// PoolEvict performs a pool connection evict operation on a DAOS Management Server instance.
func PoolEvict(ctx context.Context, rpcClient UnaryInvoker, req *PoolEvictReq) error {
	pbReq := &mgmtpb.PoolEvictReq{
		Sys:     req.getSystem(rpcClient),
		Id:      req.ID,
		Handles: req.Handles,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolEvict(ctx, pbReq)
	})

	rpcClient.Debugf("Evict DAOS pool request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return errors.Wrap(ur.getMSError(), "pool evict failed")
}

type (
	// PoolQueryReq contains the parameters for a pool query request.
	PoolQueryReq struct {
		poolRequest
		ID        string
		QueryMask daos.PoolQueryMask
	}

	// PoolQueryResp contains the pool query response.
	PoolQueryResp struct {
		daos.PoolInfo
		Status            int32  `json:"status"`
		SysSelfHealPolicy string `json:"sys_self_heal_policy"`
	}

	// PoolQueryTargetReq contains parameters for a pool query target request
	PoolQueryTargetReq struct {
		poolRequest
		ID      string
		Rank    ranklist.Rank
		Targets []uint32
	}

	// PoolQueryTargetResp contains a pool query target response
	PoolQueryTargetResp struct {
		Status int32 `json:"status"`
		Infos  []*daos.PoolQueryTargetInfo
	}
)

func (pqr *PoolQueryResp) MarshalJSON() ([]byte, error) {
	if pqr == nil {
		return []byte("null"), nil
	}

	// Bypass the MarshalJSON() implementation in daos.PoolInfo,
	// which would otherwise be promoted, resulting in the Status
	// field not being included.
	type Alias daos.PoolInfo
	return json.Marshal(&struct {
		*Alias
		Status int32 `json:"status"`
	}{
		Alias:  (*Alias)(&pqr.PoolInfo),
		Status: pqr.Status,
	})
}

// UpdateState updates the pool state based on response field values.
func (pqr *PoolQueryResp) UpdateState() error {
	// Update the state as Ready if DAOS return code is 0.
	if pqr.Status == 0 {
		pqr.State = daos.PoolServiceStateReady
	}

	// Pool state is unknown, if TotalTargets is 0.
	if pqr.TotalTargets == 0 {
		pqr.State = daos.PoolServiceStateUnknown
	}

	if pqr.State == daos.PoolServiceStateReady && pqr.DisabledTargets > 0 {
		pqr.State = daos.PoolServiceStateTargetsExcluded
	}

	return nil
}

// UpdateSelfHealPolicy retrieves the value of the pool's self_heal policy and adds it to the
// response. Default policy value is returned if the property value cannot be fetched.
func (pqr *PoolQueryResp) UpdateSelfHealPolicy(ctx context.Context, rpcClient UnaryInvoker) error {
	req := &PoolGetPropReq{
		ID: pqr.UUID.String(),
		Properties: []*daos.PoolProperty{
			daos.PoolProperties()["self_heal"].GetProperty("self_heal"),
		},
	}

	props, err := PoolGetProp(ctx, rpcClient, req)
	if err != nil {
		return errors.Wrapf(err, "PoolGetProp")
	}

	switch len(props) {
	case 0:
		rpcClient.Debug("self_heal pool property not found, assuming default 'exclude;rebuild'")
		pqr.SelfHealPolicy = daos.DefaultPoolSelfHealStr
	case 1:
		pqr.SelfHealPolicy = props[0].StringValue()
		if pqr.SelfHealPolicy == "not set" {
			pqr.SelfHealPolicy = daos.DefaultPoolSelfHealStr
		}
	default:
		return errors.Errorf("unexpected number of pool props returned, want 1 got %d",
			len(props))
	}

	rpcClient.Debugf("pool-query: fetched pool self_heal propval: %s (from props %+v)",
		pqr.SelfHealPolicy, props)

	return nil
}

// poolQueryInt is the internal implementation of PoolQuery that
// allows the caller to supply an optional pointer to the response
// that will be filled out with the query details.
func poolQueryInt(ctx context.Context, rpcClient UnaryInvoker, req *PoolQueryReq, resp *PoolQueryResp) (*PoolQueryResp, error) {
	pbReq := &mgmtpb.PoolQueryReq{
		Sys:       req.getSystem(rpcClient),
		Id:        req.ID,
		QueryMask: uint64(req.QueryMask),
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolQuery(ctx, pbReq)
	})

	rpcClient.Debugf("Query DAOS pool request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	if resp == nil {
		resp = new(PoolQueryResp)
	}
	if err := convertMSResponse(ur, resp); err != nil {
		return nil, err
	}

	if err := resp.UpdateState(); err != nil {
		return nil, err
	}

	if err := resp.UpdateRebuildStatus(); err != nil {
		return nil, err
	}

	if req.QueryMask.HasOption(daos.PoolQueryOptionSelfHealPolicy) {
		if err := resp.UpdateSelfHealPolicy(ctx, rpcClient); err != nil {
			return nil, errors.Wrap(err, "pool get-prop self_heal failed")
		}
	}

	return resp, err
}

// PoolQuery performs a pool query operation for the specified pool ID on a
// DAOS Management Server instance.
func PoolQuery(ctx context.Context, rpcClient UnaryInvoker, req *PoolQueryReq) (*PoolQueryResp, error) {
	return poolQueryInt(ctx, rpcClient, req, nil)
}

// waitForPoolState polls PoolQuery on the named pool until one of the following
// conditions is met: chkFn returns true, an error occurs, or the retry context is cancelled.
func waitForPoolState(ctx context.Context, rpcClient UnaryInvoker, poolID string, retryInterval time.Duration, chkFn func(*PoolQueryResp) (bool, error)) error {
	startedAt := time.Now()
	for {
		pqr, err := PoolQuery(ctx, rpcClient, &PoolQueryReq{ID: poolID})
		if err != nil {
			return errors.Wrap(err, "pool query while waiting for pool state")
		}
		ok, err := chkFn(pqr)
		if err != nil {
			return err
		}
		if ok {
			rpcClient.Debugf("pool %s reached expected state after %s", poolID, time.Since(startedAt))
			return nil
		}
		rpcClient.Debugf("pool %s not yet in expected state, waiting...", poolID)
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(retryInterval):
		}
	}
}

// WaitForPoolRebuild blocks until the named pool's rebuild reaches a terminal
// state, polling PoolQuery on the supplied invoker. It returns nil only when the
// rebuild completed successfully; a rebuild that finished with a nonzero error
// (derived state failed) or was stopped before completing is reported as an error.
func WaitForPoolRebuild(ctx context.Context, rpcClient UnaryInvoker, poolID string, retryInterval ...time.Duration) error {
	if len(retryInterval) == 0 {
		retryInterval = []time.Duration{defaultPoolWaitRetry}
	}
	return waitForPoolState(ctx, rpcClient, poolID, retryInterval[0], func(pqr *PoolQueryResp) (bool, error) {
		if pqr.Rebuild == nil {
			return false, errors.New("pool rebuild status missing from query response")
		}
		// DerivedState folds the rebuild error (Status) into the reported
		// state, so a raw "done" with a nonzero error surfaces as failed.
		switch pqr.Rebuild.DerivedState {
		case daos.PoolRebuildStateDone:
			return true, nil
		case daos.PoolRebuildStateFailed:
			return false, errors.Wrapf(daos.Status(pqr.Rebuild.Status), "pool %s rebuild failed", poolID)
		case daos.PoolRebuildStateStopped:
			return false, errors.Errorf("pool %s rebuild stopped before completing", poolID)
		default:
			return false, nil
		}
	})
}

// PoolQueryTargets performs a pool query targets operation on a DAOS Management Server instance,
// for the specified pool ID, pool engine rank, and target indices.
func PoolQueryTargets(ctx context.Context, rpcClient UnaryInvoker, req *PoolQueryTargetReq) (*PoolQueryTargetResp, error) {
	pbReq := &mgmtpb.PoolQueryTargetReq{
		Sys:     req.getSystem(rpcClient),
		Id:      req.ID,
		Rank:    uint32(req.Rank),
		Targets: req.Targets,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolQueryTarget(ctx, pbReq)
	})

	rpcClient.Debugf("Query DAOS pool targets request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	pqtr := new(PoolQueryTargetResp)

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, err
	}

	pbResp, ok := msResp.(*mgmtpb.PoolQueryTargetResp)
	if !ok {
		return nil, errors.New("unable to extract PoolQueryTargetResp from MS response")
	}

	pqtr.Status = pbResp.Status
	for tgt := 0; tgt < len(pbResp.Infos); tgt++ {
		tgtInfo, err := convertPoolTargetInfo(pbResp.Infos[tgt])
		if err != nil {
			return nil, err
		}
		pqtr.Infos = append(pqtr.Infos, tgtInfo)
	}
	return pqtr, nil
}

// For using the pretty printer that dmg uses for this target info.
func convertPoolTargetInfo(pbInfo *mgmtpb.PoolQueryTargetInfo) (*daos.PoolQueryTargetInfo, error) {
	pqti := new(daos.PoolQueryTargetInfo)
	pqti.State = daos.PoolQueryTargetState(pbInfo.State)
	pqti.Space = []*daos.StorageUsageStats{
		{
			Total:     uint64(pbInfo.Space[0].Total),
			Free:      uint64(pbInfo.Space[0].Free),
			MediaType: daos.StorageMediaType(pbInfo.Space[0].MediaType),
		},
		{
			Total:     uint64(pbInfo.Space[1].Total),
			Free:      uint64(pbInfo.Space[1].Free),
			MediaType: daos.StorageMediaType(pbInfo.Space[1].MediaType),
		},
	}

	return pqti, nil
}

// PoolSetPropReq contains pool set-prop parameters.
type PoolSetPropReq struct {
	poolRequest
	// ID identifies the pool for which this property should be set.
	ID         string
	Properties []*daos.PoolProperty
}

// PoolSetProp sends a pool set-prop request to the pool service leader.
func PoolSetProp(ctx context.Context, rpcClient UnaryInvoker, req *PoolSetPropReq) error {
	if req == nil {
		return errors.Errorf("nil %T in PoolSetProp()", req)
	}
	if len(req.Properties) == 0 {
		return errors.New("empty properties list in PoolSetProp()")
	}

	pbReq := &mgmtpb.PoolSetPropReq{
		Sys: req.getSystem(rpcClient),
		Id:  req.ID,
	}

	var err error
	pbReq.Properties, err = convertPoolProps(req.Properties, true)
	if err != nil {
		return err
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolSetProp(ctx, pbReq)
	})

	rpcClient.Debugf("DAOS pool set-prop request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	return errors.Wrap(ur.getMSError(), "pool set-prop failed")
}

// PoolGetPropReq contains pool get-prop parameters.
type PoolGetPropReq struct {
	poolRequest
	// ID identifies the pool for which this property should be set.
	ID string
	// Name is always a string representation of the pool property.
	// It will be resolved into the C representation prior to being
	// forwarded over dRPC. If not set, all properties will be returned.
	Name string
	// Properties is the list of properties to be retrieved. If empty,
	// all properties will be retrieved.
	Properties []*daos.PoolProperty
}

// PoolGetProp sends a pool get-prop request to the pool service leader.
func PoolGetProp(ctx context.Context, rpcClient UnaryInvoker, req *PoolGetPropReq) ([]*daos.PoolProperty, error) {
	if len(req.Properties) == 0 {
		// Get all by default.
		allProps := daos.PoolProperties()
		req.Properties = make([]*daos.PoolProperty, 0, len(allProps))
		for _, key := range allProps.Keys() {
			hdlr := allProps[key]
			req.Properties = append(req.Properties, hdlr.GetProperty(key))
		}
	} else {
		for _, prop := range req.Properties {
			if prop == nil {
				return nil, errors.New("nil property")
			}
		}
		slices.SortFunc(req.Properties, func(a, b *daos.PoolProperty) int {
			return strings.Compare(a.Name, b.Name)
		})
	}

	pbReq := &mgmtpb.PoolGetPropReq{
		Sys: req.getSystem(rpcClient),
		Id:  req.ID,
	}
	var err error
	pbReq.Properties, err = convertPoolProps(req.Properties, false)
	if err != nil {
		return nil, err
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolGetProp(ctx, pbReq)
	})

	rpcClient.Debugf("pool get-prop request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, err
	}
	pbResp, ok := msResp.(*mgmtpb.PoolGetPropResp)
	if !ok {
		return nil, errors.New("unable to extract PoolGetPropResp from MS response")
	}

	pbMap := make(map[uint32]*mgmtpb.PoolProperty)
	for _, prop := range pbResp.GetProperties() {
		if _, found := pbMap[prop.GetNumber()]; found {
			return nil, errors.Errorf("got > 1 occurrences of prop %d in resp",
				prop.GetNumber())
		}
		pbMap[prop.GetNumber()] = prop
	}

	// We've already sorted req.Properties above.
	resp := make([]*daos.PoolProperty, 0, len(req.Properties))
	for _, prop := range req.Properties {
		pbProp, found := pbMap[prop.Number]
		if !found {
			// Properties can be missing due to DAOS-11418 and DAOS-13919
			rpcClient.Debugf("can't find prop %d (%s) in resp", prop.Number, prop.Name)
			continue
		}
		switch v := pbProp.GetValue().(type) {
		case *mgmtpb.PoolProperty_Strval:
			prop.Value.SetString(v.Strval)
		case *mgmtpb.PoolProperty_Numval:
			prop.Value.SetNumber(v.Numval)
		case *mgmtpb.PoolProperty_Byteval:
			prop.Value.SetBytes(v.Byteval)
		default:
			return nil, errors.Errorf("unable to represent response value %+v", v)
		}
		resp = append(resp, prop)
	}

	return resp, nil
}

// PoolRanksReq struct contains request for operation on multiple pool-ranks. Control API receives
// generic PoolRanksReq with multiple ranks from API consumer (e.g. dmg admin tool) and issues
// specific e.g. pb.PoolDrain gRPC requests to server for each rank in serial using the management
// service client API. Per-rank results are returned in control API generic PoolRanksResp.
type PoolRanksReq struct {
	poolRequest
	ID        string          `json:"id"`
	Ranks     []ranklist.Rank `json:"ranks"`
	TargetIdx []uint32        `json:"target_idx"`
	Force     bool            `json:"force"`
}

// PoolRankResult describes the result of an operation on a pool's rank. JSON compatible with
// shared RankResult protobuf message.
type PoolRankResult struct {
	Rank    ranklist.Rank `json:"rank"`
	Errored bool          `json:"errored"`
	Msg     string        `json:"msg"`
}

// poolReintEnumString returns the lower case name of a value, or its number if this version
// doesn't know it.
func poolReintEnumString(value int32, names map[int32]string) string {
	if name, ok := names[value]; ok {
		return strings.ToLower(name)
	}
	return strconv.FormatInt(int64(value), 10)
}

// unmarshalPoolReintEnum accepts a name or a number. A number which this version doesn't
// know is kept as it is: what a newer server reports about one rank is not to make the
// whole response, which may cover other ranks and pools, impossible to decode.
func unmarshalPoolReintEnum(data []byte, name2Vals map[string]int32) (int32, error) {
	var value int32
	if err := json.Unmarshal(data, &value); err == nil {
		return value, nil
	}

	var name string
	if err := json.Unmarshal(data, &name); err != nil {
		return 0, err
	}
	if value, ok := name2Vals[strings.ToUpper(name)]; ok {
		return value, nil
	}
	parsed, err := strconv.ParseInt(name, 10, 32)
	if err != nil {
		return 0, errors.Errorf("unable to resolve enum name %q", name)
	}
	return int32(parsed), nil
}

// PoolReintMode tells how the targets of a rank were reintegrated.
type PoolReintMode int32

const (
	// PoolReintModeUnknown indicates that the mode was not reported.
	PoolReintModeUnknown = PoolReintMode(mgmtpb.PoolReintRankInfo_UNKNOWN)
	// PoolReintModeIncremental indicates that only what the targets missed is pulled.
	PoolReintModeIncremental = PoolReintMode(mgmtpb.PoolReintRankInfo_INCREMENTAL)
	// PoolReintModeIncrPartialFull indicates an incremental reintegration in which some
	// containers of the rank were discarded and are pulled in full.
	PoolReintModeIncrPartialFull = PoolReintMode(mgmtpb.PoolReintRankInfo_INCR_PARTIAL_FULL)
	// PoolReintModeFull indicates that local data is discarded and everything is pulled.
	PoolReintModeFull = PoolReintMode(mgmtpb.PoolReintRankInfo_FULL)
	// PoolReintModeNotApplicable indicates a pool whose reintegration property is not
	// incremental.
	PoolReintModeNotApplicable = PoolReintMode(mgmtpb.PoolReintRankInfo_NOT_APPLICABLE)
	// PoolReintModeSkipped indicates that the targets were up or up-in already.
	PoolReintModeSkipped = PoolReintMode(mgmtpb.PoolReintRankInfo_SKIPPED)
)

// String returns the mode name, or the number of a value which is not known.
func (mode PoolReintMode) String() string {
	return poolReintEnumString(int32(mode), mgmtpb.PoolReintRankInfo_Mode_name)
}

// MarshalJSON encodes the mode as a string.
func (mode PoolReintMode) MarshalJSON() ([]byte, error) {
	return json.Marshal(mode.String())
}

// UnmarshalJSON decodes a mode name or numeric value.
func (mode *PoolReintMode) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolReintEnum(data, mgmtpb.PoolReintRankInfo_Mode_value)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolReintMode")
	}
	*mode = PoolReintMode(value)
	return nil
}

// PoolReintReason tells why a reintegrate request is incremental or not.
type PoolReintReason int32

const (
	// PoolReintReasonNone indicates that the reason was not evaluated or not reported.
	PoolReintReasonNone = PoolReintReason(mgmtpb.PoolReintRankInfo_NONE)
	// PoolReintReasonSatisfied indicates that the request can be incremental.
	PoolReintReasonSatisfied = PoolReintReason(mgmtpb.PoolReintRankInfo_SATISFIED)
	// PoolReintReasonNoWindow indicates that no incremental window is recorded.
	PoolReintReasonNoWindow = PoolReintReason(mgmtpb.PoolReintRankInfo_NO_WINDOW)
	// PoolReintReasonNotTopWindow indicates that the request doesn't have all the members
	// of the latest incremental window.
	PoolReintReasonNotTopWindow = PoolReintReason(mgmtpb.PoolReintRankInfo_NOT_TOP_WINDOW)
	// PoolReintReasonAlignedNotAll indicates whole incremental windows, but not all of them
	// or with a baseline which is not healthy.
	PoolReintReasonAlignedNotAll = PoolReintReason(mgmtpb.PoolReintRankInfo_ALIGNED_NOT_ALL)
	// PoolReintReasonNotAligned indicates that the request is not aligned with the
	// incremental windows.
	PoolReintReasonNotAligned = PoolReintReason(mgmtpb.PoolReintRankInfo_NOT_ALIGNED)
	// PoolReintReasonRecordUnreadable indicates that the window record cannot be read.
	PoolReintReasonRecordUnreadable = PoolReintReason(mgmtpb.PoolReintRankInfo_RECORD_UNREADABLE)
	// PoolReintReasonPoolConfig indicates a pool configuration which incremental
	// reintegration doesn't support.
	PoolReintReasonPoolConfig = PoolReintReason(mgmtpb.PoolReintRankInfo_POOL_CONFIG)
	// PoolReintReasonPoolNotEnabled indicates a pool which is not enabled for incremental
	// reintegration: it was created by an earlier version.
	PoolReintReasonPoolNotEnabled = PoolReintReason(mgmtpb.PoolReintRankInfo_POOL_NOT_ENABLED)
	// PoolReintReasonOwesFull indicates that the targets owe a full reintegration.
	PoolReintReasonOwesFull = PoolReintReason(mgmtpb.PoolReintRankInfo_OWES_FULL)
	// PoolReintReasonContSnapshot indicates that a container of the pool has snapshots:
	// the rank is reintegrated in full.
	PoolReintReasonContSnapshot = PoolReintReason(mgmtpb.PoolReintRankInfo_CONT_SNAPSHOT)
)

// String returns the reason name, or the number of a value which is not known.
func (reason PoolReintReason) String() string {
	return poolReintEnumString(int32(reason), mgmtpb.PoolReintRankInfo_Reason_name)
}

// MarshalJSON encodes the reason as a string.
func (reason PoolReintReason) MarshalJSON() ([]byte, error) {
	return json.Marshal(reason.String())
}

// UnmarshalJSON decodes a reason name or numeric value.
func (reason *PoolReintReason) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolReintEnum(data, mgmtpb.PoolReintRankInfo_Reason_value)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolReintReason")
	}
	*reason = PoolReintReason(value)
	return nil
}

// PoolReintRebuild tells whether a reintegrate request scheduled a rebuild.
type PoolReintRebuild int32

const (
	// PoolReintRebuildUnknown indicates that it was not reported.
	PoolReintRebuildUnknown = PoolReintRebuild(mgmtpb.PoolReintResp_UNKNOWN)
	// PoolReintRebuildScheduled indicates that a rebuild was scheduled: queued, which
	// doesn't tell that it is running.
	PoolReintRebuildScheduled = PoolReintRebuild(mgmtpb.PoolReintResp_SCHEDULED)
	// PoolReintRebuildNotScheduled indicates that no rebuild was scheduled: nothing to
	// reintegrate, or a pool that doesn't sync data on reintegration.
	PoolReintRebuildNotScheduled = PoolReintRebuild(mgmtpb.PoolReintResp_NOT_SCHEDULED)
)

// String returns the name, or the number of a value which is not known.
func (rebuild PoolReintRebuild) String() string {
	return poolReintEnumString(int32(rebuild), mgmtpb.PoolReintResp_Rebuild_name)
}

// MarshalJSON encodes the value as a string.
func (rebuild PoolReintRebuild) MarshalJSON() ([]byte, error) {
	return json.Marshal(rebuild.String())
}

// UnmarshalJSON decodes a name or numeric value.
func (rebuild *PoolReintRebuild) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolReintEnum(data, mgmtpb.PoolReintResp_Rebuild_value)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolReintRebuild")
	}
	*rebuild = PoolReintRebuild(value)
	return nil
}

// PoolReintRankInfo tells how the targets of a rank were handled by a successful reintegrate
// request.
type PoolReintRankInfo struct {
	Rank   ranklist.Rank   `json:"rank"`
	Mode   PoolReintMode   `json:"mode"`
	Reason PoolReintReason `json:"reason"`
}

// PoolRanksResp struct contains response from operation on multiple pool-ranks.
//
// The fields after Results are set by reintegrate only, and only if the engine reports them,
// so that the JSON of the other operations is not changed. Preparing tells that the request
// is still being prepared: it committed no pool map update, although the ranks may have
// started to prepare their data; every rank is errored and the same request is to be sent
// again later. PreparingRanks are the ranks which are not ready, if known; it may be empty
// with Preparing set, and is then an empty list in JSON rather than left out. RankInfo and
// Rebuild describe a successful request.
type PoolRanksResp struct {
	ID             string               `json:"id"`
	Results        []*PoolRankResult    `json:"results"`
	Preparing      bool                 `json:"preparing,omitempty"`
	PreparingRanks []ranklist.Rank      `json:"preparing_ranks,omitempty"`
	RankInfo       []*PoolReintRankInfo `json:"rank_info,omitempty"`
	Rebuild        PoolReintRebuild     `json:"rebuild,omitempty"`
}

// MarshalJSON always gives the list of the ranks which are not ready with Preparing set,
// empty if no rank is named, so that the state never depends on a field being there. It is
// left out otherwise.
func (resp PoolRanksResp) MarshalJSON() ([]byte, error) {
	type toJSON PoolRanksResp

	if !resp.Preparing {
		return json.Marshal(toJSON(resp))
	}

	ranks := resp.PreparingRanks
	if ranks == nil {
		ranks = []ranklist.Rank{}
	}
	return json.Marshal(struct {
		toJSON
		PreparingRanks []ranklist.Rank `json:"preparing_ranks"`
	}{
		toJSON:         toJSON(resp),
		PreparingRanks: ranks,
	})
}

// UnmarshalJSON makes the list of the ranks which are not ready an empty one, not nil, with
// Preparing set and no rank named: the MS leaves an empty list out.
func (resp *PoolRanksResp) UnmarshalJSON(data []byte) error {
	type fromJSON PoolRanksResp

	if err := json.Unmarshal(data, (*fromJSON)(resp)); err != nil {
		return err
	}
	if resp.Preparing && resp.PreparingRanks == nil {
		resp.PreparingRanks = []ranklist.Rank{}
	}
	return nil
}

// Errors returns either a generic failure based on the requested rankset failure or a rank-specific
// failure depending on whether or not FailedRank has been set in the response.
func (resp *PoolRanksResp) Errors() error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}
	id := resp.ID
	if id == "" {
		id = "<unknown>"
	}

	rs := ranklist.MustCreateRankSet("")
	for _, res := range resp.Results {
		if res.Errored {
			rs.Add(res.Rank)
		}
	}

	// Told by the state, not by the ranks: there may be none to name.
	if resp.Preparing {
		return errors.Wrapf(daos.ReintPreparing, "nothing reintegrated on pool %s", id)
	}

	if rs.Count() > 0 {
		return errors.Errorf("%s %s failed on pool %s",
			english.PluralWord(rs.Count(), "rank", "ranks"), rs.RangedString(), id)
	}

	return nil
}

// HasSuccess reports whether at least one rank's operation succeeded. Useful
// for gating a follow-up wait-for-rebuild: if every rank failed, no rebuild
// was started and there is nothing to wait for.
func (resp *PoolRanksResp) HasSuccess() bool {
	if resp == nil {
		return false
	}
	for _, res := range resp.Results {
		if !res.Errored {
			return true
		}
	}
	return false
}

// poolReintOutcomeUnknown tells whether an attempt of a reintegrate request which ended
// with the error may have been performed by the pool service: the engine gave up waiting
// for it, or the attempt timed out. Not an error which tells that the request did not run,
// such as not finding the leader or a pool which is locked.
func poolReintOutcomeUnknown(reqErr error) bool {
	if reqErr == nil {
		return false
	}
	if status, ok := errors.Cause(reqErr).(daos.Status); ok {
		return status == daos.TimedOut
	}
	return isTimeout(reqErr)
}

// outcomeUnknown is to be called for a successful reintegrate response which follows an
// attempt whose outcome is not known. If it says that no target of any rank was to be
// changed and that no rebuild was scheduled, that may be because the earlier attempt
// changed them and scheduled their rebuild: then neither is known, and they are reported
// as unknown, as the engine does when it sends its own request again. Unknown is not a
// proof that a rebuild was scheduled.
func (resp *PoolRanksResp) outcomeUnknown() {
	if len(resp.RankInfo) == 0 || resp.Rebuild == PoolReintRebuildScheduled {
		return
	}
	for _, ri := range resp.RankInfo {
		if ri.Mode != PoolReintModeSkipped {
			return
		}
	}
	for _, ri := range resp.RankInfo {
		ri.Mode = PoolReintModeUnknown
	}
	resp.Rebuild = PoolReintRebuildUnknown
}

// RebuildTriggered reports whether the operation may have started a rebuild, which is
// what a follow-up wait-for-rebuild needs to know: unlike HasSuccess, it is false when a
// reintegration reports that it scheduled none (all the targets were up already, or the
// pool doesn't sync data on reintegration), for which a wait would never end.
func (resp *PoolRanksResp) RebuildTriggered() bool {
	return resp.HasSuccess() && resp.Rebuild != PoolReintRebuildNotScheduled
}

// Validate the request and set its timeout.
func checkPoolRanksReq(req *PoolRanksReq) error {
	if req == nil {
		return errors.Errorf("nil %T", req)
	}
	if req.ID == "" {
		return errors.New("empty pool id")
	}
	if len(req.Ranks) == 0 {
		return errors.New("no ranks in request")
	}

	// Set timeout to 5 minutes per rank to allow sufficient time for operation
	req.SetTimeout(time.Duration(len(req.Ranks)) * DefaultPoolTimeout)

	return nil
}

type poolRankOpSig func(context.Context, UnaryInvoker, *PoolRanksReq, ranklist.Rank) (*PoolRankResult, error)

// Iterate through multiple ranks in PoolRanksReq and call supplied poolRankOp to generate and
// return a result.
func getPoolRanksResp(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq, poolRankOp poolRankOpSig) (*PoolRanksResp, error) {
	if err := checkPoolRanksReq(req); err != nil {
		return nil, err
	}

	results := []*PoolRankResult{}
	for _, rank := range req.Ranks {
		result, err := poolRankOp(ctx, rpcClient, req, rank)
		if err != nil {
			rpcClient.Debugf("pool %s rank %d failed: %s", req.ID, rank, err.Error())
			result = &PoolRankResult{
				Rank:    rank,
				Errored: true,
				Msg:     err.Error(),
			}
		}
		results = append(results, result)
	}

	return &PoolRanksResp{
		ID:      req.ID,
		Results: results,
	}, nil
}

func getPoolRankResult(status int32, rank ranklist.Rank) *PoolRankResult {
	var msg string
	errored := daos.Status(status) != daos.Success
	if errored {
		msg = daos.Status(status).Error()
	}

	return &PoolRankResult{Rank: rank, Errored: errored, Msg: msg}
}

// Implements poolRankOpSig.
func poolExcludeRank(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq, rank ranklist.Rank) (*PoolRankResult, error) {
	pbReq := new(mgmtpb.PoolExcludeReq)
	if err := convert.Types(req, pbReq); err != nil {
		return nil, errors.Wrapf(err, "convert %T->%T", req, pbReq)
	}
	pbReq.Sys = req.getSystem(rpcClient)
	pbReq.Rank = rank.Uint32()

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolExclude(ctx, pbReq)
	})

	rpcClient.Debugf("Exclude DAOS pool-rank targets request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	resp := new(mgmtpb.PoolExcludeResp)
	if err := convertMSResponse(ur, resp); err != nil {
		return nil, err
	}
	rpcClient.Debugf("Exclude DAOS pool-rank targets response: %+v\n", pbUtil.Debug(resp))

	return getPoolRankResult(resp.Status, rank), nil
}

// PoolExclude will set pool targets on specified ranks to down state which should automatically
// start the rebuilding process. Returns pool-ranks response and error.
func PoolExclude(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq) (*PoolRanksResp, error) {
	return getPoolRanksResp(ctx, rpcClient, req, poolExcludeRank)
}

// Implements poolRankOpSig.
func poolDrainRank(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq, rank ranklist.Rank) (*PoolRankResult, error) {
	pbReq := new(mgmtpb.PoolDrainReq)
	if err := convert.Types(req, pbReq); err != nil {
		return nil, errors.Wrapf(err, "convert %T->%T", req, pbReq)
	}
	pbReq.Sys = req.getSystem(rpcClient)
	pbReq.Rank = rank.Uint32()

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolDrain(ctx, pbReq)
	})

	rpcClient.Debugf("Drain DAOS pool-rank targets request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	resp := new(mgmtpb.PoolDrainResp)
	if err := convertMSResponse(ur, resp); err != nil {
		return nil, err
	}
	rpcClient.Debugf("Drain DAOS pool-rank targets response: %+v\n", pbUtil.Debug(resp))

	return getPoolRankResult(resp.Status, rank), nil
}

// PoolDrain will set pool targets on specified ranks in to the drain state which should
// automatically start the rebuildiing process. Returns pool-ranks response and error.
// Drain engages a cooperative transfer of data before rank gets excluded.
func PoolDrain(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq) (*PoolRanksResp, error) {
	return getPoolRanksResp(ctx, rpcClient, req, poolDrainRank)
}

// PoolExtendReq struct contains request
type PoolExtendReq struct {
	poolRequest
	ID    string
	Ranks []ranklist.Rank
}

// PoolExtend will extend the DAOS pool by the specified ranks.
// This should automatically start the rebalance process.
// Returns an error (including any DER code from DAOS).
func PoolExtend(ctx context.Context, rpcClient UnaryInvoker, req *PoolExtendReq) error {
	pbReq := new(mgmtpb.PoolExtendReq)
	if err := convert.Types(req, pbReq); err != nil {
		return errors.Wrapf(err, "convert %T->%T", req, pbReq)
	}
	pbReq.Sys = req.getSystem(rpcClient)

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolExtend(ctx, pbReq)
	})

	rpcClient.Debugf("Extend DAOS pool request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	err = ur.getMSError()
	if errors.Cause(err) == daos.Exists {
		err = errors.Wrap(err, "some ranks are already in the pool, specify only new ranks")
	}

	return errors.Wrap(err, "pool extend failed")
}

// PoolReintegrate will set pool targets on specified ranks back to up state which should
// automatically start the reintegration process. Returns pool-ranks response and error.
//
// All the ranks are sent in a single request, which the pool service processes in one pool map
// update: either all the ranks are reintegrated or none is, unless an error is raised after the
// pool map update. The requested target indexes, if any, apply to each of the ranks.
func PoolReintegrate(ctx context.Context, rpcClient UnaryInvoker, req *PoolRanksReq) (*PoolRanksResp, error) {
	if err := checkPoolRanksReq(req); err != nil {
		return nil, err
	}
	// The engine takes this index as all the targets of a rank, which is requested with an
	// empty index list.
	for _, idx := range req.TargetIdx {
		if idx == math.MaxUint32 {
			return nil, errors.Errorf("invalid target index %d", idx)
		}
	}

	pbReq := &mgmtpb.PoolReintReq{
		Sys: req.getSystem(rpcClient),
		Id:  req.ID,
	}
	for _, rank := range req.Ranks {
		pbReq.RankTargets = append(pbReq.RankTargets, &mgmtpb.PoolRankTargets{
			Rank:      rank.Uint32(),
			TargetIdx: req.TargetIdx,
		})
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolReintegrate(ctx, pbReq)
	})

	// The request is sent again after some errors. Remember whether an attempt ended
	// without its outcome being known: the retry test is called with the error of each
	// round, where the retry is decided, by the routine which runs the request.
	outcomeUnknown := false
	retryTestFn := req.retryTestFn
	req.retryTestFn = func(reqErr error, try uint) bool {
		if poolReintOutcomeUnknown(reqErr) {
			outcomeUnknown = true
		}
		if retryTestFn != nil {
			return retryTestFn(reqErr, try)
		}
		return poolRequestCanRetry(reqErr)
	}
	defer func() {
		req.retryTestFn = retryTestFn
	}()

	rpcClient.Debugf("Reintegrate DAOS pool-ranks targets request: %s", pbUtil.Debug(pbReq))
	pbResp := new(mgmtpb.PoolReintResp)
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err == nil {
		err = convertMSResponse(ur, pbResp)
	}
	if err == nil {
		rpcClient.Debugf("Reintegrate DAOS pool-ranks targets response: %+v", pbResp)
		if daos.Status(pbResp.Status) != daos.Success {
			err = daos.Status(pbResp.Status)
		}
	}

	resp := &PoolRanksResp{ID: req.ID}

	var msg string
	if err != nil {
		rpcClient.Debugf("pool %s ranks %v failed: %s", req.ID, req.Ranks, err.Error())
		// The request is handled as a whole, so the failure is reported for every rank.
		// Whether the ranks were changed cannot be told from the error in general (an
		// error may be raised after the pool map update); only the server knows, and
		// says so in its error when it rejected the request before any change.
		msg = err.Error()

		// Still being prepared: no pool map update was committed and the same request is
		// to be sent again. It is the error which tells it, whether or not it names
		// ranks which are not ready, and it is reported as an error of every rank so
		// that no caller takes it for a success.
		if system.IsPoolReintPreparing(err) {
			resp.Preparing = true
			resp.PreparingRanks = []ranklist.Rank{}
			if pe, ok := errors.Cause(err).(*system.ErrPoolReintPreparing); ok {
				resp.PreparingRanks = append(resp.PreparingRanks, pe.Ranks...)
			} else if len(pbResp.PreparingRanks) > 0 {
				resp.PreparingRanks = ranklist.RanksFromUint32(pbResp.PreparingRanks)
			}
			msg = daos.ReintPreparing.Error()
		}
	} else {
		// Reported by the engine or not at all: nothing is derived here.
		for _, ri := range pbResp.RankInfo {
			if ri == nil {
				continue
			}
			resp.RankInfo = append(resp.RankInfo, &PoolReintRankInfo{
				Rank:   ranklist.Rank(ri.Rank),
				Mode:   PoolReintMode(ri.Mode),
				Reason: PoolReintReason(ri.Reason),
			})
		}
		resp.Rebuild = PoolReintRebuild(pbResp.Rebuild)
		if outcomeUnknown {
			resp.outcomeUnknown()
		}
	}

	for _, rank := range req.Ranks {
		resp.Results = append(resp.Results, &PoolRankResult{
			Rank:    rank,
			Errored: msg != "",
			Msg:     msg,
		})
	}

	return resp, nil
}

// PoolDiscardReq contains the inputs for a pool discard request: emptying
// DOWN/DOWNOUT ranks and optionally waiting for NVMe garbage collection, as a
// preparation step before their reintegration. The discard always covers all
// targets of each rank; early reintegration skips the remaining quiesce.
type PoolDiscardReq struct {
	poolRequest
	ID         string          `json:"id"`
	Ranks      []ranklist.Rank `json:"ranks"`
	QuiesceSec uint32          `json:"quiesce_sec"`
}

// poolDiscardEnumString returns the enum name or "invalid" for unrecognized values.
func poolDiscardEnumString(value int32, names map[int32]string) string {
	if name, ok := names[value]; ok {
		return strings.ToLower(name)
	}
	return "invalid"
}

// unmarshalPoolDiscardEnum accepts names and defined numeric values.
func unmarshalPoolDiscardEnum(data []byte, name2Vals map[string]int32, val2Names map[int32]string) (int32, error) {
	var name string
	var value int32
	if err := json.Unmarshal(data, &name); err != nil {
		if err := json.Unmarshal(data, &value); err != nil {
			return 0, err
		}
	} else {
		if value, ok := name2Vals[strings.ToUpper(name)]; ok {
			return value, nil
		}
		parsed, err := strconv.ParseInt(name, 10, 32)
		if err != nil {
			return 0, err
		}
		value = int32(parsed)
	}
	if _, ok := val2Names[value]; !ok {
		return 0, errors.Errorf("unable to resolve enum value %d", value)
	}
	return value, nil
}

// PoolDiscardOutcome indicates whether a rank accepted a discard submission.
type PoolDiscardOutcome int32

const (
	// PoolDiscardOutcomeUnknown indicates that acceptance could not be confirmed.
	PoolDiscardOutcomeUnknown = PoolDiscardOutcome(mgmtpb.PoolDiscardResp_RankResult_UNKNOWN)
	// PoolDiscardOutcomeAccepted indicates that a new cleanup task was queued.
	PoolDiscardOutcomeAccepted = PoolDiscardOutcome(mgmtpb.PoolDiscardResp_RankResult_ACCEPTED)
	// PoolDiscardOutcomeReused indicates that an active manual cleanup was reused.
	PoolDiscardOutcomeReused = PoolDiscardOutcome(mgmtpb.PoolDiscardResp_RankResult_REUSED)
	// PoolDiscardOutcomeRejected indicates that the rank refused or failed to queue cleanup.
	PoolDiscardOutcomeRejected = PoolDiscardOutcome(mgmtpb.PoolDiscardResp_RankResult_REJECTED)
	// PoolDiscardOutcomeNotSent indicates that the leader failed before sending to the rank.
	PoolDiscardOutcomeNotSent = PoolDiscardOutcome(mgmtpb.PoolDiscardResp_RankResult_NOT_SENT)
)

// String returns the outcome name or "invalid" for an unrecognized value.
func (outcome PoolDiscardOutcome) String() string {
	return poolDiscardEnumString(int32(outcome), mgmtpb.PoolDiscardResp_RankResult_Outcome_name)
}

// MarshalJSON encodes the outcome as a string.
func (outcome PoolDiscardOutcome) MarshalJSON() ([]byte, error) {
	return json.Marshal(outcome.String())
}

// UnmarshalJSON decodes an outcome name or numeric value.
func (outcome *PoolDiscardOutcome) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolDiscardEnum(data, mgmtpb.PoolDiscardResp_RankResult_Outcome_value,
		mgmtpb.PoolDiscardResp_RankResult_Outcome_name)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolDiscardOutcome")
	}
	*outcome = PoolDiscardOutcome(value)
	return nil
}

// PoolDiscardRankResult describes a rank's result for this discard submission,
// not the completion of its cleanup.
type PoolDiscardRankResult struct {
	Rank    ranklist.Rank      `json:"rank"`
	Status  int32              `json:"status"`
	Outcome PoolDiscardOutcome `json:"outcome"`
}

// PoolDiscardResp contains the per-rank discard submission results.
type PoolDiscardResp struct {
	Results []*PoolDiscardRankResult `json:"results"`
}

// Errors reports ranks whose discard acceptance was not confirmed.
func (resp *PoolDiscardResp) Errors() error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}
	if len(resp.Results) == 0 {
		return errors.New("no pool discard submission results")
	}

	ranks := ranklist.NewRankSet()
	for _, result := range resp.Results {
		if result == nil {
			return errors.New("nil pool discard submission result")
		}
		if result.Status == 0 && (result.Outcome == PoolDiscardOutcomeAccepted ||
			result.Outcome == PoolDiscardOutcomeReused) {
			continue
		}
		ranks.Add(result.Rank)
	}
	if ranks.Count() > 0 {
		return errors.Errorf("pool discard acceptance not confirmed on rank(s) %s", ranks.RangedString())
	}
	return nil
}

// PoolDiscard starts an admin-initiated discard of DOWN/DOWNOUT ranks. The
// discard (and the follow-up NVMe GC quiesce) runs asynchronously on the
// involved ranks; poll the progress with PoolDiscardQuery.
func PoolDiscard(ctx context.Context, rpcClient UnaryInvoker, req *PoolDiscardReq) (*PoolDiscardResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if req.ID == "" {
		return nil, errors.New("empty pool id")
	}
	if len(req.Ranks) == 0 {
		return nil, errors.New("no ranks in request")
	}
	if req.QuiesceSec > daos.PoolDiscardMaxQuiesceSec {
		return nil, errors.Errorf("quiesce-sec must not exceed %d", daos.PoolDiscardMaxQuiesceSec)
	}

	ranks := ranklist.RankSetFromRanks(req.Ranks)
	pbReq := &mgmtpb.PoolDiscardReq{
		Sys:        req.getSystem(rpcClient),
		Id:         req.ID,
		Ranks:      ranklist.RanksToUint32(ranks.Ranks()),
		QuiesceSec: req.QuiesceSec,
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolDiscard(ctx, pbReq)
	})
	submissionError := func(err error) error {
		return errors.Wrap(err, "pool discard submission failed; some ranks may have accepted the request; "+
			"check 'query-discard' before resubmitting")
	}

	rpcClient.Debugf("Discard DAOS pool ranks request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, submissionError(err)
	}

	msResp, err := ur.getMSResponse()
	if err != nil {
		return nil, submissionError(err)
	}
	pbResp, ok := msResp.(*mgmtpb.PoolDiscardResp)
	if !ok || pbResp == nil {
		return nil, submissionError(errors.New("unable to extract PoolDiscardResp from MS response"))
	}
	rpcClient.Debugf("Discard DAOS pool ranks response: %+v\n", pbUtil.Debug(pbResp))

	if s := daos.Status(pbResp.Status); s != daos.Success {
		return nil, submissionError(s)
	}

	// Build a response with one slot per requested rank, initialized to ProtocolError and PoolDiscardOutcomeUnknown.
	// Then overwrite each slot if that rank replies a valid result.
	resp := &PoolDiscardResp{Results: make([]*PoolDiscardRankResult, ranks.Count())}
	resultIdx := make(map[ranklist.Rank]int, ranks.Count())
	seen := make([]bool, ranks.Count())
	for i, rank := range ranks.Ranks() {
		resultIdx[rank] = i
		resp.Results[i] = &PoolDiscardRankResult{
			Rank:    rank,
			Status:  int32(daos.ProtocolError),
			Outcome: PoolDiscardOutcomeUnknown,
		}
	}
	var resultErr error
	recordError := func(err error) {
		if resultErr == nil {
			resultErr = err
		}
	}
	if len(pbResp.Results) != len(resp.Results) {
		recordError(errors.Errorf("expected %d discard results, got %d", len(resp.Results), len(pbResp.Results)))
	}
	for _, result := range pbResp.Results {
		if result == nil {
			recordError(errors.New("invalid discard result for some rank"))
			continue
		}
		i, ok := resultIdx[ranklist.Rank(result.Rank)]
		if !ok {
			recordError(errors.Errorf("unexpected discard result for rank %d", result.Rank))
			continue
		}
		if seen[i] {
			// Do not select one of multiple replies as proof of acceptance.
			resp.Results[i].Status = int32(daos.ProtocolError)
			resp.Results[i].Outcome = PoolDiscardOutcomeUnknown
			recordError(errors.Errorf("duplicate discard result for rank %d", result.Rank))
			continue
		}
		seen[i] = true
		accepted := false
		switch PoolDiscardOutcome(result.Outcome) {
		case PoolDiscardOutcomeAccepted, PoolDiscardOutcomeReused:
			accepted = true
		case PoolDiscardOutcomeUnknown, PoolDiscardOutcomeRejected, PoolDiscardOutcomeNotSent:
		default:
			recordError(errors.Errorf("invalid discard outcome %d for rank %d", result.Outcome, result.Rank))
			continue
		}
		if (result.Status == 0) != accepted {
			recordError(errors.Errorf("invalid discard status %d for rank %d outcome %d", result.Status, result.Rank, result.Outcome))
			continue
		}
		resp.Results[i].Status = result.Status
		resp.Results[i].Outcome = PoolDiscardOutcome(result.Outcome)
	}
	return resp, submissionError(resultErr)
}

// PoolDiscardPhase indicates the phase of a rank's local discard flow.
type PoolDiscardPhase int32

const (
	// PoolDiscardNever indicates no discard has run since the engine started.
	PoolDiscardNever = PoolDiscardPhase(mgmtpb.PoolDiscardQueryResp_RankState_NEVER)
	// PoolDiscardDiscarding indicates the VOS discard is in progress.
	PoolDiscardDiscarding = PoolDiscardPhase(mgmtpb.PoolDiscardQueryResp_RankState_DISCARDING)
	// PoolDiscardQuiescing indicates the discard is done and the rank is
	// waiting for the NVMe garbage collection to settle.
	PoolDiscardQuiescing = PoolDiscardPhase(mgmtpb.PoolDiscardQueryResp_RankState_QUIESCING)
	// PoolDiscardDone indicates cleanup succeeded and quiesce ended or was skipped.
	PoolDiscardDone = PoolDiscardPhase(mgmtpb.PoolDiscardQueryResp_RankState_DONE)
	// PoolDiscardFailed indicates the last discard failed (see Status).
	PoolDiscardFailed = PoolDiscardPhase(mgmtpb.PoolDiscardQueryResp_RankState_FAILED)
)

// String returns the phase name or "invalid" for an unrecognized value.
func (phase PoolDiscardPhase) String() string {
	return poolDiscardEnumString(int32(phase), mgmtpb.PoolDiscardQueryResp_RankState_Phase_name)
}

// MarshalJSON encodes the phase as a string.
func (phase PoolDiscardPhase) MarshalJSON() ([]byte, error) {
	return json.Marshal(phase.String())
}

// UnmarshalJSON decodes a phase name or numeric value.
func (phase *PoolDiscardPhase) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolDiscardEnum(data, mgmtpb.PoolDiscardQueryResp_RankState_Phase_value,
		mgmtpb.PoolDiscardQueryResp_RankState_Phase_name)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolDiscardPhase")
	}
	*phase = PoolDiscardPhase(value)
	return nil
}

// PoolDiscardSource identifies the source of the recorded discard, retained after completion.
type PoolDiscardSource int32

const (
	// PoolDiscardSourceUnknown indicates that no discard source is recorded.
	PoolDiscardSourceUnknown = PoolDiscardSource(mgmtpb.PoolDiscardQueryResp_RankState_UNKNOWN)
	// PoolDiscardSourceManual indicates an administrator-initiated discard.
	PoolDiscardSourceManual = PoolDiscardSource(mgmtpb.PoolDiscardQueryResp_RankState_MANUAL)
	// PoolDiscardSourceAutomatic indicates a discard during reintegration or extension.
	PoolDiscardSourceAutomatic = PoolDiscardSource(mgmtpb.PoolDiscardQueryResp_RankState_AUTOMATIC)
)

// String returns the source name or "invalid" for an unrecognized value.
func (source PoolDiscardSource) String() string {
	return poolDiscardEnumString(int32(source), mgmtpb.PoolDiscardQueryResp_RankState_Source_name)
}

// MarshalJSON encodes the source as a string.
func (source PoolDiscardSource) MarshalJSON() ([]byte, error) {
	return json.Marshal(source.String())
}

// UnmarshalJSON decodes a source name or numeric value.
func (source *PoolDiscardSource) UnmarshalJSON(data []byte) error {
	value, err := unmarshalPoolDiscardEnum(data, mgmtpb.PoolDiscardQueryResp_RankState_Source_value,
		mgmtpb.PoolDiscardQueryResp_RankState_Source_name)
	if err != nil {
		return errors.Wrap(err, "failed to unmarshal PoolDiscardSource")
	}
	*source = PoolDiscardSource(value)
	return nil
}

// PoolDiscardRankState describes the last local discard state of one rank.
// When QueryStatus is nonzero, only Rank and QueryStatus are valid.
type PoolDiscardRankState struct {
	Rank        ranklist.Rank     `json:"rank"`
	QueryStatus int32             `json:"query_status"`
	Phase       PoolDiscardPhase  `json:"phase"`
	DoneAgeSec  uint64            `json:"done_age_sec"` // only valid when Phase is done
	Status      int32             `json:"status"`       // DAOS error code; only valid when Phase is failed
	MapVersion  uint32            `json:"map_version"`  // manual: leader validation; automatic: local snapshot; 0: unknown
	Source      PoolDiscardSource `json:"source"`
}

// PoolDiscardQueryReq contains the inputs for a pool discard query.
type PoolDiscardQueryReq struct {
	poolRequest
	ID    string          `json:"id"`
	Ranks []ranklist.Rank `json:"ranks"`
}

// PoolDiscardQueryResp returns the per-rank discard progress.
type PoolDiscardQueryResp struct {
	States []*PoolDiscardRankState `json:"states"`
}

// Errors reports rank query failures, not failures of the recorded discard.
func (resp *PoolDiscardQueryResp) Errors() error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}
	if len(resp.States) == 0 {
		return errors.New("no pool discard query states")
	}

	ranks := ranklist.NewRankSet()
	for _, state := range resp.States {
		if state == nil {
			return errors.New("nil pool discard query state")
		}
		if state.QueryStatus != 0 {
			ranks.Add(state.Rank)
		}
	}
	if ranks.Count() > 0 {
		return errors.Errorf("pool discard query failed on rank(s) %s", ranks.RangedString())
	}
	return nil
}

// PoolDiscardQuery collects the per-rank state of the last local discard,
// whether manual or automatic.
func PoolDiscardQuery(ctx context.Context, rpcClient UnaryInvoker, req *PoolDiscardQueryReq) (*PoolDiscardQueryResp, error) {
	if req == nil {
		return nil, errors.New("nil request")
	}
	if req.ID == "" {
		return nil, errors.New("empty pool id")
	}
	if len(req.Ranks) == 0 {
		return nil, errors.New("no ranks in request")
	}

	ranks := ranklist.RankSetFromRanks(req.Ranks)
	pbReq := &mgmtpb.PoolDiscardQueryReq{
		Sys:   req.getSystem(rpcClient),
		Id:    req.ID,
		Ranks: ranklist.RanksToUint32(ranks.Ranks()),
	}

	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolDiscardQuery(ctx, pbReq)
	})

	rpcClient.Debugf("Query DAOS pool discard request: %s\n", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	pbResp := new(mgmtpb.PoolDiscardQueryResp)
	if err := convertMSResponse(ur, pbResp); err != nil {
		return nil, err
	}
	rpcClient.Debugf("Query DAOS pool discard response: %+v\n", pbUtil.Debug(pbResp))

	if s := daos.Status(pbResp.Status); s != daos.Success {
		return nil, errors.Wrap(s, "pool discard query failed")
	}

	// Build a response with one slot per requested rank, initialized to ProtocolError.
	// Then overwrite each slot if that rank replies a valid result.
	resp := &PoolDiscardQueryResp{States: make([]*PoolDiscardRankState, ranks.Count())}
	stateIdx := make(map[ranklist.Rank]int, ranks.Count())
	seen := make([]bool, ranks.Count())
	for i, rank := range ranks.Ranks() {
		stateIdx[rank] = i
		resp.States[i] = &PoolDiscardRankState{Rank: rank, QueryStatus: int32(daos.ProtocolError)}
	}
	var stateErr error
	recordError := func(err error) {
		if stateErr == nil {
			stateErr = err
		}
	}
	if len(pbResp.States) != len(resp.States) {
		recordError(errors.Errorf("expected %d discard query states, got %d", len(resp.States), len(pbResp.States)))
	}
	for _, s := range pbResp.States {
		if s == nil {
			recordError(errors.New("invalid discard query state for some rank"))
			continue
		}
		i, ok := stateIdx[ranklist.Rank(s.Rank)]
		if !ok {
			recordError(errors.Errorf("unexpected discard query state for rank %d", s.Rank))
			continue
		}
		if seen[i] {
			// Conflicting replies must not leave valid-looking historical metadata.
			resp.States[i] = &PoolDiscardRankState{Rank: ranklist.Rank(s.Rank), QueryStatus: int32(daos.ProtocolError)}
			recordError(errors.Errorf("duplicate discard query state for rank %d", s.Rank))
			continue
		}
		seen[i] = true
		resp.States[i] = &PoolDiscardRankState{
			Rank:        ranklist.Rank(s.Rank),
			QueryStatus: s.QueryStatus,
			Phase:       PoolDiscardPhase(s.Phase),
			DoneAgeSec:  s.DoneAgeSec,
			Status:      s.Status,
			MapVersion:  s.MapVersion,
			Source:      PoolDiscardSource(s.Source),
		}
	}
	return resp, errors.Wrap(stateErr, "pool discard query failed")
}

// ListPoolsReq contains the inputs for the list pools command.
type ListPoolsReq struct {
	unaryRequest
	msRequest
	NoQuery bool
}

// PoolQueryErr contains the error if a pool query failed.
type PoolQueryErr struct {
	Error  error
	Status daos.Status
}

// ListPoolsResp contains the status of the request and, if successful, the list
// of pools in the system.
type ListPoolsResp struct {
	Status      int32                       `json:"status"`
	Pools       []*daos.PoolInfo            `json:"pools"`
	QueryErrors map[uuid.UUID]*PoolQueryErr `json:"-"` // NB: Exported because of tests in other packages.
}

// PoolQueryError returns the error if PoolQuery failed for the given pool.
func (lpr *ListPoolsResp) PoolQueryError(poolUUID uuid.UUID) error {
	qe, found := lpr.QueryErrors[poolUUID]
	if !found {
		return nil
	}

	if qe.Status != daos.Success {
		return qe.Status
	}

	return qe.Error
}

// Validate returns error if response contents are unexpected, string of
// warnings if pool queries have failed or nil values if contents are expected.
func (lpr *ListPoolsResp) Validate() (string, error) {
	var numTiers int
	out := new(strings.Builder)

	for i, p := range lpr.Pools {
		if p.UUID == uuid.Nil {
			return "", errors.Errorf("pool with index %d has no uuid", i)
		}
		if qe, found := lpr.QueryErrors[p.UUID]; found {
			if qe.Error != nil {
				fmt.Fprintf(out, "Query on pool %q unsuccessful, error: %q\n",
					p.Name(), qe.Error)
				continue // no usage stats expected
			}
			if qe.Status != daos.Success {
				fmt.Fprintf(out, "Query on pool %q unsuccessful, status: %q\n",
					p.Name(), qe.Status)
				continue // no usage stats expected
			}
		}

		poolUsage := p.Usage()
		if len(poolUsage) == 0 {
			continue // no usage stats in response
		}
		if numTiers != 0 && len(poolUsage) != numTiers {
			return "", errors.Errorf("pool %s has %d storage tiers, want %d",
				p.UUID, len(poolUsage), numTiers)
		}
		numTiers = len(poolUsage)
	}

	return out.String(), nil
}

// Errors returns summary of response errors including pool query failures.
func (lpr *ListPoolsResp) Errors() error {
	warn, err := lpr.Validate()
	if err != nil {
		return err
	}
	if warn != "" {
		return errors.New(warn)
	}
	return nil
}

func newListPoolsResp() *ListPoolsResp {
	return &ListPoolsResp{
		QueryErrors: make(map[uuid.UUID]*PoolQueryErr),
	}
}

// ListPools fetches the list of all pools and their service replicas from the
// system.
func ListPools(ctx context.Context, rpcClient UnaryInvoker, req *ListPoolsReq) (*ListPoolsResp, error) {
	pbReq := &mgmtpb.ListPoolsReq{Sys: req.getSystem(rpcClient)}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).ListPools(ctx, pbReq)
	})

	rpcClient.Debugf("DAOS system list-pools request: %s", pbUtil.Debug(pbReq))
	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return nil, err
	}

	resp := newListPoolsResp()
	if err := convertMSResponse(ur, resp); err != nil {
		return nil, err
	}

	if req.NoQuery {
		return resp, nil
	}

	// issue query request and populate usage statistics for each pool
	for i, p := range resp.Pools {
		if p.State != daos.PoolServiceStateReady {
			rpcClient.Debugf("Skipping query of pool in state: %s", p.State)
			continue
		}
		rpcClient.Debugf("Fetching details for discovered pool: %v", p)

		pqr := &PoolQueryResp{PoolInfo: *p}
		_, err := poolQueryInt(ctx, rpcClient, &PoolQueryReq{ID: p.UUID.String()}, pqr)
		if err != nil {
			resp.QueryErrors[p.UUID] = &PoolQueryErr{Error: err}
			continue
		}
		if pqr.Status != 0 {
			resp.QueryErrors[p.UUID] = &PoolQueryErr{Status: daos.Status(pqr.Status)}
			continue
		}
		if p.UUID != pqr.UUID {
			return nil, errors.New("pool query response uuid does not match request")

		}
		resp.Pools[i] = &pqr.PoolInfo
	}

	sort.Slice(resp.Pools, func(i int, j int) bool {
		l, r := resp.Pools[i], resp.Pools[j]
		if l == nil || r == nil {
			return false
		}
		return l.Label < r.Label
	})

	for _, p := range resp.Pools {
		rpcClient.Debugf("DAOS system pool in list-pools response: %+v", p)
	}

	return resp, nil
}

type rankFreeSpaceMap map[ranklist.Rank]uint64

// Add namespace ranks to rankNVMeFreeSpace map and return minimum free available SCM namespace bytes.
func processSCMSpaceStats(log debugLogger, ranks ranklist.RankList, scmNamespaces storage.ScmNamespaces, rankNVMeFreeSpace rankFreeSpaceMap) (uint64, error) {
	scmBytes := uint64(math.MaxUint64)

	// Realistically there should only be one-per-rank but handle the case for multiple anyway.
	for _, scmNamespace := range scmNamespaces {
		if scmNamespace.Mount == nil {
			return 0, errors.Errorf("SCM device %s (bdev %s, name %s) is not mounted",
				scmNamespace.UUID, scmNamespace.BlockDevice, scmNamespace.Name)
		}

		if !scmNamespace.Mount.Rank.InList(ranks) {
			log.Debugf("Skipping SCM device %s (bdev %s, name %s, rank %d) not in ranklist",
				scmNamespace.UUID, scmNamespace.BlockDevice, scmNamespace.Name,
				scmNamespace.Mount.Rank)
			continue
		}

		usableBytes := scmNamespace.Mount.UsableBytes

		if scmBytes > usableBytes {
			scmBytes = usableBytes
		}

		if _, exists := rankNVMeFreeSpace[scmNamespace.Mount.Rank]; exists {
			return 0, errors.Errorf("Multiple SCM devices found for rank %d",
				scmNamespace.Mount.Rank)
		}

		// Initialize entry for rank in NVMe free space map.
		rankNVMeFreeSpace[scmNamespace.Mount.Rank] = 0
	}

	return scmBytes, nil
}

// Add NVMe free bytes to rankNVMeFreeSpace map.
func processNVMeSpaceStats(log debugLogger, ranks ranklist.RankList, nvmeControllers storage.NvmeControllers, rankNVMeFreeSpace rankFreeSpaceMap) error {
	for _, controller := range nvmeControllers {
		for _, smdDevice := range controller.SmdDevices {
			msgDev := fmt.Sprintf("SMD device %s (rank %d, ctrlr %s", smdDevice.UUID,
				smdDevice.Rank, controller.PciAddr)

			if smdDevice.Roles.IsEmpty() {
				msgDev += ")"
			} else {
				msgDev += fmt.Sprintf(", roles %q)", smdDevice.Roles.String())
				if !smdDevice.Roles.HasData() {
					log.Debugf("skipping %s, not used for storing data", msgDev)
					continue
				}
			}

			if controller.NvmeState == storage.NvmeStateNew {
				log.Debugf("Skipping %s, not used as in NEW state", msgDev)
				continue
			}
			if controller.NvmeState != storage.NvmeStateNormal {
				return errors.Errorf("%s not usable as in %s state", msgDev,
					controller.NvmeState.String())
			}

			if !smdDevice.Rank.InList(ranks) {
				log.Debugf("Skipping %s, not in ranklist", msgDev)
				continue
			}

			if _, exists := rankNVMeFreeSpace[smdDevice.Rank]; !exists {
				return errors.Errorf("Rank %d without SCM device and at least one %s",
					smdDevice.Rank, msgDev)
			}

			rankNVMeFreeSpace[smdDevice.Rank] += smdDevice.UsableBytes

			log.Debugf("Added %s as usable: device state=%q, smd-size=%d ctrlr-total-free=%d",
				msgDev, controller.NvmeState.String(), smdDevice.UsableBytes,
				rankNVMeFreeSpace[smdDevice.Rank])
		}
	}

	return nil
}

// Return the maximal SCM and NVMe size of a pool which could be created with all the storage nodes.
func getMaxPoolSize(ctx context.Context, rpcClient UnaryInvoker, createReq *PoolCreateReq) (uint64, uint64, error) {
	if createReq.MemRatio < 0 {
		return 0, 0, errors.New("invalid mem-ratio, should be greater than zero")
	}
	if createReq.MemRatio > 1 {
		return 0, 0, errors.New("invalid mem-ratio, should not be greater than one")
	}

	// Verify that the DAOS system is ready before attempting to query storage and record joined.
	queryResp, err := SystemQuery(ctx, rpcClient, &SystemQueryReq{})
	if err != nil {
		return 0, 0, errors.Wrap(err, "getMaxPoolSize: SystemQuery")
	}
	joinedRanks := ranklist.RankList{}
	downoutRanks := ranklist.RankList{}
	for _, member := range queryResp.Members {
		switch member.State {
		case system.MemberStateJoined:
			// Joined ranks are eligible target-create candidates.
			joinedRanks = append(joinedRanks, member.Rank)
		case system.MemberStateUnknown:
			// Not a real membership state; nothing to encode.
		default:
			// Every other known state (Ready/Excluded/AdminExcluded/Stopped/
			// Stopping/Errored/Unresponsive/AwaitFormat/Starting/...) is
			// treated as pool-map DOWNOUT. This mirrors the server-side use
			// of `AllMemberFilter ^ MemberStateJoined` so client and
			// management service agree on the DOWNOUT candidate set.
			downoutRanks = append(downoutRanks, member.Rank)
		}
	}

	// Determine which ranks the storage scan should be restricted to. Only
	// Joined ranks host storage; DOWNOUT ranks are pool-map-only entries.
	//
	// For an explicit rank request:
	//   - Deduplicate via RankSet (natural ordering).
	//   - Reject any rank that is neither joined nor known non-joined.
	//   - Fail early if every requested rank is currently non-joined; the create
	//     will fail anyway and this gives the caller a clear message.
	//   - Scan storage on the subset of requested ranks that are joined.
	//   - Do not overwrite any caller-supplied createReq.UnavailableRanks; the
	//     management service will merge them with the non-joined ranks it
	//     splits out of createReq.Ranks.
	// For an implicit request (no Ranks): populate createReq.Ranks with the
	// full joined set and createReq.UnavailableRanks with the full non-joined
	// set, so the management service has a complete rank plan and does not
	// need any auto-inclusion hint.
	filterRanks := ranklist.RankList{}
	if len(createReq.Ranks) == 0 {
		// Copy so downstream slices.Sort does not mutate joinedRanks.
		filterRanks = append(ranklist.RankList{}, joinedRanks...)
		createReq.Ranks = append(ranklist.RankList{}, joinedRanks...)
		createReq.UnavailableRanks = append(ranklist.RankList{}, downoutRanks...)
		// Only the implicit path derives Ranks/UnavailableRanks from the
		// system membership snapshot and needs sorting. The explicit path
		// obtains Ranks via requestedSet.Ranks() (already sorted) and must
		// not mutate the caller-supplied UnavailableRanks.
		slices.Sort(createReq.Ranks)
		slices.Sort(createReq.UnavailableRanks)
	} else {
		// Use RankSet from the start for natural deduplication.
		requestedSet := ranklist.RankSetFromRanks(createReq.Ranks)

		// Build the set of all known ranks (joined + any non-joined).
		knownSet := ranklist.RankSetFromRanks(joinedRanks)
		for _, rank := range downoutRanks {
			knownSet.Add(rank)
		}

		// Refuse anything the system does not know about. Report every
		// unknown rank in a single error to match the server-side pattern
		// used by CheckRankMembership / FaultPoolInvalidRanks.
		if invalid := ranklist.CheckRankMembership(knownSet.Ranks(), requestedSet.Ranks()); len(invalid) > 0 {
			return 0, 0, errors.Errorf("specified ranks (%s) are not known system members",
				ranklist.RankSetFromRanks(invalid).String())
		}

		// filterRanks = joined ∩ requested. Iterate joinedRanks so the
		// storage scan order stays deterministic w.r.t. membership.
		for _, rank := range joinedRanks {
			if requestedSet.Contains(rank) {
				filterRanks = append(filterRanks, rank)
			}
		}
		if len(filterRanks) == 0 {
			return 0, 0, errors.Errorf(
				"pool create requires at least one joined target rank; "+
					"none of the requested ranks (%s) are currently joined",
				requestedSet.String())
		}
		// requestedSet.Ranks() deduplicates the explicit request.
		createReq.Ranks = requestedSet.Ranks()
	}
	slices.Sort(filterRanks)
	rpcClient.Debugf("requested/joined/downout/filter ranks: %v/%v/%v/%v", createReq.Ranks,
		joinedRanks, downoutRanks, filterRanks)

	scanReq := &StorageScanReq{
		Usage:    true,
		MemRatio: createReq.MemRatio,
	}

	scanResp, err := StorageScan(ctx, rpcClient, scanReq)
	if err != nil {
		return 0, 0, err
	}

	if len(scanResp.HostStorage) == 0 {
		return 0, 0, errors.New("Empty host storage response from StorageScan")
	}

	rankNVMeFreeSpace := make(rankFreeSpaceMap)
	scmBytes := uint64(math.MaxUint64)
	for _, key := range scanResp.HostStorage.Keys() {
		hostStorage := scanResp.HostStorage[key].HostStorage

		if hostStorage.ScmNamespaces.Usable() == 0 {
			return 0, 0, errors.Errorf("Host without SCM storage: hostname=%s",
				scanResp.HostStorage[key].HostSet.String())
		}

		sb, err := processSCMSpaceStats(rpcClient, filterRanks, hostStorage.ScmNamespaces, rankNVMeFreeSpace)
		if err != nil {
			return 0, 0, err
		}

		if scmBytes > sb {
			scmBytes = sb
		}

		if err := processNVMeSpaceStats(rpcClient, filterRanks, hostStorage.NvmeDevices, rankNVMeFreeSpace); err != nil {
			return 0, 0, err
		}
	}

	if scmBytes == math.MaxUint64 {
		return 0, 0, errors.Errorf("No SCM storage space available with rank list %q",
			createReq.Ranks)
	}

	nvmeBytes := uint64(math.MaxUint64)
	for _, nvmeRankBytes := range rankNVMeFreeSpace {
		if nvmeBytes > nvmeRankBytes {
			nvmeBytes = nvmeRankBytes
		}
	}

	if !scanResp.HostStorage.IsMdOnSsdEnabled() {
		rpcClient.Debugf("Maximal size of a pool: scmBytes=%s (%d B) nvmeBytes=%s (%d B)",
			humanize.Bytes(scmBytes), scmBytes, humanize.Bytes(nvmeBytes), nvmeBytes)

		return scmBytes, nvmeBytes, nil
	}
	rpcClient.Debugf("md-on-ssd mode detected")

	// In MD-on-SSD mode calculate metaBytes based on the minimum ramdisk (called scm here)
	// availability across ranks. NVMe sizes returned in StorageScan response at the beginning
	// of this function have been adjusted based on SSD bdev roles and MemRatio passed in the
	// scan request. The rationale behind deriving pool sizes from ramdisk availability is that
	// this is more likely to be the limiting factor than SSD usage.
	if createReq.MemRatio == 0 {
		createReq.MemRatio = 1
	}
	metaBytes := uint64(float64(scmBytes) / float64(createReq.MemRatio))

	rpcClient.Debugf("With minimum available ramdisk capacity of %s and mem-ratio %.2f,"+
		" the maximum per-rank sizes for a pool are META=%s (%d B) and DATA=%s (%d B)",
		humanize.Bytes(scmBytes), createReq.MemRatio, humanize.Bytes(metaBytes),
		metaBytes, humanize.Bytes(nvmeBytes), nvmeBytes)

	return metaBytes, nvmeBytes, nil
}

// PoolRebuildOpCode indicates the type of interactive rebuild operation to be triggered.
type PoolRebuildOpCode int32

// PoolRebuildOpCode definitions for supported interactive rebuild operations.
const (
	PoolRebuildOpCodeUnknown PoolRebuildOpCode = iota
	PoolRebuildOpCodeStart
	PoolRebuildOpCodeStop
)

func (op PoolRebuildOpCode) String() string {
	return map[PoolRebuildOpCode]string{
		PoolRebuildOpCodeUnknown: "unknown",
		PoolRebuildOpCodeStart:   "start",
		PoolRebuildOpCodeStop:    "stop",
	}[op]
}

func (op PoolRebuildOpCode) IsValid() bool {
	return map[PoolRebuildOpCode]bool{
		PoolRebuildOpCodeStart: true,
		PoolRebuildOpCodeStop:  true,
	}[op]
}

// PoolRebuildManageReq contains pool-rebuild operation parameters. ID identifies the pool on which the
// rebuild operation (specified by the opcode) should be run.
type PoolRebuildManageReq struct {
	poolRequest
	ID     string
	OpCode PoolRebuildOpCode
	Force  bool
}

// PoolRebuildManage sends a pool rebuild request relating to the requested opcode to the pool service
// leader.
func PoolRebuildManage(ctx context.Context, rpcClient UnaryInvoker, req *PoolRebuildManageReq) error {
	if req == nil {
		return errors.Errorf("nil %T in PoolRebuildManage()", req)
	}

	if req.OpCode == PoolRebuildOpCodeStart {
		if req.Force {
			return errors.Errorf("force flag not supported with pool-rebuild opcode %s",
				req.OpCode)
		}

		pbReq := &mgmtpb.PoolRebuildStartReq{
			Sys: req.getSystem(rpcClient),
			Id:  req.ID,
		}
		req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
			return mgmtpb.NewMgmtSvcClient(conn).PoolRebuildStart(ctx, pbReq)
		})
	} else if req.OpCode == PoolRebuildOpCodeStop {
		pbReq := &mgmtpb.PoolRebuildStopReq{
			Sys:   req.getSystem(rpcClient),
			Id:    req.ID,
			Force: req.Force,
		}
		req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
			return mgmtpb.NewMgmtSvcClient(conn).PoolRebuildStop(ctx, pbReq)
		})
	} else {
		return errors.Errorf("invalid pool-rebuild opcode %d", req.OpCode)
	}

	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	msg := fmt.Sprintf("pool-rebuild %s failed", req.OpCode)
	msErr := ur.getMSError()
	if msErr != nil {
		return errors.Wrap(msErr, msg)
	}
	resp := new(mgmtpb.DaosResp)
	if err := convertMSResponse(ur, resp); err != nil {
		return errors.Wrap(err, msg)
	}

	if s := daos.Status(resp.Status); s != daos.Success {
		return errors.Wrap(s, msg)
	}

	return nil
}

// PoolSelfHealEvalReq contains pool-self-heal-eval operation parameters. ID identifies the pool on which the
// operation should be run.
type PoolSelfHealEvalReq struct {
	poolRequest
	ID         string
	SysPropVal string
}

// PoolSelfHealEval sends a pool-self-heal-eval request to the pool service leader.
func PoolSelfHealEval(ctx context.Context, rpcClient UnaryInvoker, req *PoolSelfHealEvalReq) error {
	if req == nil {
		return errors.Errorf("nil %T in PoolSelfHealEval()", req)
	}

	pbReq := &mgmtpb.PoolSelfHealEvalReq{
		Sys:        req.getSystem(rpcClient),
		Id:         req.ID,
		SysPropVal: req.SysPropVal,
	}
	req.setRPC(func(ctx context.Context, conn *grpc.ClientConn) (proto.Message, error) {
		return mgmtpb.NewMgmtSvcClient(conn).PoolSelfHealEval(ctx, pbReq)
	})

	ur, err := rpcClient.InvokeUnaryRPC(ctx, req)
	if err != nil {
		return err
	}

	msg := "pool-self-heal-eval failed"
	msErr := ur.getMSError()
	if msErr != nil {
		return errors.Wrap(msErr, msg)
	}
	resp := new(mgmtpb.DaosResp)
	if err := convertMSResponse(ur, resp); err != nil {
		return errors.Wrap(err, msg)
	}

	if s := daos.Status(resp.Status); s != daos.Success {
		return errors.Wrap(s, msg)
	}

	return nil
}
