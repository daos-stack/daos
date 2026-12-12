//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

/*
#include <stdlib.h>
#include <stdint.h>
#include <daos_types.h>
*/
import "C"
import (
	"strings"
	"time"

	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

// systemTimeout bounds a stop or a start, which otherwise waits until the
// caller gives up, something a caller in C has no means to do.
const systemTimeout = 5 * time.Minute

//export daos_control_system_stop_rank
func daos_control_system_stop_rank(handle C.uintptr_t, rank C.d_rank_t, force C.int) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		if err := requireRank(rank); err != nil {
			return err
		}
		req := &control.SystemStopReq{Force: force != 0}
		req.SetTimeout(systemTimeout)
		req.Ranks.Add(ranklist.Rank(rank))
		resp, err := control.SystemStop(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}

// daos_control_system_stop stops every member of the system.
//
//export daos_control_system_stop
func daos_control_system_stop(handle C.uintptr_t, force C.int) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		req := &control.SystemStopReq{Force: force != 0}
		req.SetTimeout(systemTimeout)
		resp, err := control.SystemStop(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}

//export daos_control_system_start_rank
func daos_control_system_start_rank(handle C.uintptr_t, rank C.d_rank_t) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		if err := requireRank(rank); err != nil {
			return err
		}
		req := &control.SystemStartReq{}
		req.SetTimeout(systemTimeout)
		req.Ranks.Add(ranklist.Rank(rank))
		resp, err := control.SystemStart(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}

// daos_control_system_start starts every member of the system.
//
//export daos_control_system_start
func daos_control_system_start(handle C.uintptr_t) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		req := &control.SystemStartReq{}
		req.SetTimeout(systemTimeout)
		resp, err := control.SystemStart(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}

//export daos_control_system_reint_rank
func daos_control_system_reint_rank(handle C.uintptr_t, rank C.d_rank_t) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		if err := requireRank(rank); err != nil {
			return err
		}
		// Clear=true reintegrates a previously excluded rank.
		req := &control.SystemExcludeReq{Clear: true}
		req.Ranks.Add(ranklist.Rank(rank))
		resp, err := control.SystemExclude(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}

//export daos_control_system_query_rank_state
func daos_control_system_query_rank_state(handle C.uintptr_t, rank C.d_rank_t, state *C.char, stateLen C.size_t) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		if err := requireRank(rank); err != nil {
			return err
		}
		if state == nil || stateLen == 0 {
			return daos.InvalidInput
		}
		req := &control.SystemQueryReq{}
		req.Ranks.Add(ranklist.Rank(rank))
		resp, err := control.SystemQuery(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		if len(resp.Members) == 0 {
			return daos.Nonexistent
		}
		copyStringToCharArray(strings.ToLower(resp.Members[0].State.String()), state, int(stateLen))
		return nil
	})
}

//export daos_control_system_exclude_rank
func daos_control_system_exclude_rank(handle C.uintptr_t, rank C.d_rank_t) C.int {
	return withContext(handle, func(ctx *ctrlContext) error {
		if err := requireRank(rank); err != nil {
			return err
		}
		req := &control.SystemExcludeReq{Clear: false}
		req.Ranks.Add(ranklist.Rank(rank))
		resp, err := control.SystemExclude(ctx.ctx(), ctx.client, req)
		if err != nil {
			return err
		}
		return firstMemberStatus(ctx, resp.Results)
	})
}
