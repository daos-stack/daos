//
// (C) Copyright 2023 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"testing"

	chkpb "github.com/daos-stack/daos/src/control/common/proto/chk"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/pkg/errors"
)

func TestCheckOrphanDTXPolicy(t *testing.T) {
	runCmdTests(t, []cmdTest{
		{
			"Commit orphan DTXs",
			"check set-policy DTX_ORPHAN:COMMIT",
			printRequest(t, &control.SystemCheckSetPolicyReq{
				Policies: []*control.SystemCheckPolicy{{
					FindingClass: control.SystemCheckFindingClass(chkpb.CheckInconsistClass_CIC_DTX_ORPHAN),
					RepairAction: control.SystemCheckRepairAction(chkpb.CheckInconsistAction_CIA_COMMIT),
				}},
				CheckSetPolicyReq: mgmtpb.CheckSetPolicyReq{
					Sys: "daos_server-unset",
					Policies: []*mgmtpb.CheckInconsistPolicy{{
						InconsistCas: chkpb.CheckInconsistClass_CIC_DTX_ORPHAN,
						InconsistAct: chkpb.CheckInconsistAction_CIA_COMMIT,
					}},
				},
			}),
			nil,
		},
		{
			"Commit only applies to orphan DTXs",
			"check set-policy ENGINE_LOST:COMMIT",
			"",
			errors.New("invalid repair policy ENGINE_LOST:COMMIT"),
		},
	})
}

func TestCheckGetPolicyCommand(t *testing.T) {
	runCmdTests(t, []cmdTest{
		{
			"Get policy with no arguments",
			"check get-policy",
			printRequest(t, &control.SystemCheckGetPolicyReq{CheckGetPolicyReq: mgmtpb.CheckGetPolicyReq{Sys: "daos_server-unset"}}),
			nil,
		},
		{
			"Get policy for one class",
			"check get-policy POOL_BAD_LABEL",
			printRequest(t, &control.SystemCheckGetPolicyReq{
				CheckGetPolicyReq: mgmtpb.CheckGetPolicyReq{
					Sys:     "daos_server-unset",
					Classes: []chkpb.CheckInconsistClass{chkpb.CheckInconsistClass_CIC_POOL_BAD_LABEL},
				},
			}),
			nil,
		},
		{
			"Get policy for multiple classes",
			"check get-policy POOL_BAD_LABEL,CONT_BAD_LABEL",
			printRequest(t, &control.SystemCheckGetPolicyReq{
				CheckGetPolicyReq: mgmtpb.CheckGetPolicyReq{
					Sys: "daos_server-unset",
					Classes: []chkpb.CheckInconsistClass{
						chkpb.CheckInconsistClass_CIC_CONT_BAD_LABEL,
						chkpb.CheckInconsistClass_CIC_POOL_BAD_LABEL,
					},
				},
			}),
			nil,
		},
		{
			"Get policy for invalid class",
			"check get-policy garbage",
			"",
			errors.New("gettable property"),
		},
		{
			"Get policy latest used",
			"check get-policy --last",
			printRequest(t, &control.SystemCheckGetPolicyReq{
				CheckGetPolicyReq: mgmtpb.CheckGetPolicyReq{
					Sys:      "daos_server-unset",
					LastUsed: true,
				},
			}),
			nil,
		},
	})
}
