//
// (C) Copyright 2022-2023 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"golang.org/x/net/context"

	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/lib/support"
)

// CollectLog collect the file for each server on given target location.
func (c *ControlService) CollectLog(ctx context.Context, req *ctlpb.CollectLogReq) (*ctlpb.CollectLogResp, error) {
	c.log.Infof("%s", support.DescribeLogCollection(req.LogFunction, req.LogCmd))

	params := support.CollectLogsParams{}
	params.TargetFolder = req.TargetFolder
	params.ExtraLogsDir = req.ExtraLogsDir
	params.AdminNode = req.AdminNode
	params.JsonOutput = req.JsonOutput
	params.LogFunction = req.LogFunction
	params.LogCmd = req.LogCmd
	params.LogStartDate = req.LogStartDate
	params.LogEndDate = req.LogEndDate
	params.LogStartTime = req.LogStartTime
	params.LogEndTime = req.LogEndTime
	params.StopOnError = req.StopOnError
	params.FileTransferExecArgs = req.FileTransferExecArgs

	err := support.CollectSupportLog(c.log, params)
	if err != nil {
		return nil, err
	}

	resp := new(ctlpb.CollectLogResp)
	return resp, nil
}
