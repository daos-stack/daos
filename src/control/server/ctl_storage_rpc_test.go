//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"context"
	"fmt"
	"os"
	"os/user"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/dustin/go-humanize"
	"github.com/google/go-cmp/cmp"
	"github.com/pkg/errors"
	"google.golang.org/protobuf/testing/protocmp"

	"github.com/daos-stack/daos/src/control/common"
	"github.com/daos-stack/daos/src/control/common/proto"
	"github.com/daos-stack/daos/src/control/common/proto/ctl"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/provider/system"
	sysprov "github.com/daos-stack/daos/src/control/provider/system"
	"github.com/daos-stack/daos/src/control/server/config"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/server/storage"
	"github.com/daos-stack/daos/src/control/server/storage/bdev"
	"github.com/daos-stack/daos/src/control/server/storage/mount"
	"github.com/daos-stack/daos/src/control/server/storage/scm"
)

const defaultRdbSize uint64 = uint64(daos.DefaultDaosMdCapSize)

var (
	defStorageScanCmpOpts = append(test.DefaultCmpOpts(),
		protocmp.IgnoreFields(&ctlpb.NvmeController{}, "serial"))
	defProviderScanRes = &storage.BdevScanResponse{
		Controllers: storage.NvmeControllers{
			storage.MockNvmeController(1),
		},
	}
	defEngineScanRes = &ctlpb.ScanNvmeResp{
		Ctrlrs: proto.NvmeControllers{
			proto.MockNvmeController(2),
		},
		State: new(ctlpb.ResponseState),
	}
)

func TestServer_bdevScan(t *testing.T) {
	defTgtCount := 16
	defScmMountPt := "/mnt/daos0"
	defScmDev := "/dev/pmem0"
	defMountAvail := uint64(12) * humanize.GiByte
	defMountUsable := uint64(10) * humanize.GiByte
	defMetaSize := defMountUsable / uint64(defTgtCount)
	defRdbSize := uint64(humanize.GiByte)

	mockSmd := func(roles uint32) *ctlpb.SmdDevice {
		return &ctlpb.SmdDevice{
			Rank:   uint32(0),
			TgtIds: []int32{1, 2, 3, 4},
			// Avoid rounding
			AvailBytes:  32 * humanize.GiByte,
			ClusterSize: 32 * humanize.MiByte,
			RoleBits:    roles,
			MetaSize:    defMetaSize,
			MetaWalSize: humanize.GiByte,
			RdbSize:     uint64(defRdbSize),
			RdbWalSize:  humanize.GiByte,
		}
	}

	for name, tc := range map[string]struct {
		req                 *ctlpb.ScanNvmeReq
		disableHPs          bool
		provRes             *storage.BdevScanResponse
		provErr             error
		engTgtCount         int
		engTierCfgs         []storage.TierConfigs // one per-engine
		engStopped          []bool                // one per-engine (all false if unset)
		scmNamespaces       []*ctlpb.ScmNamespace // one per-engine
		engRes              []ctlpb.ScanNvmeResp  // one per-engine
		engErr              []error               // one per-engine
		expResp             *ctlpb.ScanNvmeResp
		expErr              error
		expBackendScanCalls []storage.BdevScanRequest
		expRemoteScanCalls  []*ctlpb.ScanNvmeReq
	}{
		"nil request": {
			expErr: errNilReq,
		},
		"hugepages disabled": {
			req:        &ctlpb.ScanNvmeReq{},
			disableHPs: true,
			expErr:     storage.FaultHugepagesDisabled,
		},
		"scan local; no bdevs in config; scan fails": {
			req:         &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{{}},
			provErr:     errors.New("fail"),
			engStopped:  []bool{false},
			expErr:      errors.New("fail"),
		},
		"scan local; no bdevs in config; devlist passed to backend": {
			req:         &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{{}},
			engStopped:  []bool{false},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(1),
				},
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{DeviceList: new(storage.BdevDeviceList)},
			},
		},
		// This should succeed so nil NVMe stats can be returned in SCM-only scenarios.
		"scan local; no bdevs in config; meta requested": {
			req:         &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{{}},
			engStopped:  []bool{false},
			provRes:     &storage.BdevScanResponse{},
			expResp: &ctlpb.ScanNvmeResp{
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{DeviceList: new(storage.BdevDeviceList)},
			},
		},
		"scan local; bdevs in config; meta requested": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engStopped: []bool{true},
			expErr:     errors.New("info unavailable"),
		},
		"scan local; bdevs in config; devlist passed to backend; no roles": {
			req: &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			provRes: &storage.BdevScanResponse{
				Controllers: storage.NvmeControllers{
					storage.MockNvmeController(1),
					storage.MockNvmeController(2),
				},
			},
			engStopped: []bool{true},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						c := proto.MockNvmeController(1)
						c.SmdDevices = []*ctlpb.SmdDevice{
							{
								Rank:     uint32(ranklist.NilRank),
								RoleBits: 0, // No roles.
							},
						}
						return c
					}(),
					func() *ctlpb.NvmeController {
						c := proto.MockNvmeController(2)
						c.SmdDevices = []*ctlpb.SmdDevice{
							{
								Rank:     uint32(ranklist.NilRank),
								RoleBits: 0, // No roles.
							},
						}
						return c
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{
					DeviceList: storage.MustNewBdevDeviceList(
						test.MockPCIAddr(1), test.MockPCIAddr(2)),
				},
			},
		},
		"scan local; bdevs in config; devlist passed to backend; roles from cfg": {
			req: &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleWAL),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(2)).
						WithBdevDeviceRoles(storage.BdevRoleMeta | storage.BdevRoleData),
				},
			},
			provRes: &storage.BdevScanResponse{
				Controllers: storage.NvmeControllers{
					storage.MockNvmeController(1),
					storage.MockNvmeController(2),
				},
			},
			engStopped: []bool{true},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						c := proto.MockNvmeController(1)
						c.SmdDevices = []*ctlpb.SmdDevice{
							{
								Rank:     uint32(ranklist.NilRank),
								RoleBits: uint32(storage.BdevRoleWAL),
							},
						}
						return c
					}(),
					func() *ctlpb.NvmeController {
						c := proto.MockNvmeController(2)
						c.SmdDevices = []*ctlpb.SmdDevice{
							{
								Rank:     uint32(ranklist.NilRank),
								RoleBits: uint32(storage.BdevRoleMeta | storage.BdevRoleData),
							},
						}
						return c
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{
					DeviceList: storage.MustNewBdevDeviceList(
						test.MockPCIAddr(1), test.MockPCIAddr(2)),
				},
			},
		},
		"scan local; bdevs in config; devlist passed to backend; retry on empty response": {
			req: &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			provRes: &storage.BdevScanResponse{
				Controllers: storage.NvmeControllers{},
			},
			engStopped: []bool{true},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{},
				State:  new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{
					DeviceList: storage.MustNewBdevDeviceList(
						test.MockPCIAddr(1), test.MockPCIAddr(2)),
				},
				{
					DeviceList: storage.MustNewBdevDeviceList(
						test.MockPCIAddr(1), test.MockPCIAddr(2)),
				},
			},
		},
		"scan remote; bdevs in config; missing mount in config": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			expErr:     errors.New("unknown SCM mount point"),
		},
		"scan remote; bdevs in config; adjustment skipped as no meta flag in req": {
			req: &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(2),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true},
			},
		},
		"scan remote; bdevs in config; zero namespaces": {
			req:           &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			scmNamespaces: []*ctlpb.ScmNamespace{},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(2),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true},
			},
		},
		"scan remote; bdevs in config": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(2),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; no request flags; adjustments skipped": {
			req: &ctlpb.ScanNvmeReq{},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleAll),
							}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.HealthStats = nil
						nc.SmdDevices = []*ctlpb.SmdDevice{
							mockSmd(storage.BdevRoleAll),
						}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{{}},
		},
		"scan remote; bdev with md-on-ssd roles in config; no meta flag": {
			req: &ctlpb.ScanNvmeReq{Health: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleAll),
							}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.SmdDevices = []*ctlpb.SmdDevice{
							mockSmd(storage.BdevRoleAll),
						}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; no md info in smd devs": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							sd := &ctlpb.SmdDevice{
								Rank:   uint32(0),
								TgtIds: []int32{1, 2, 3, 4},
								// Avoid rounding
								AvailBytes:  32 * humanize.GiByte,
								ClusterSize: 32 * humanize.MiByte,
								RoleBits:    storage.BdevRoleAll,
							}
							nc.SmdDevices = []*ctlpb.SmdDevice{sd}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						sd := &ctlpb.SmdDevice{
							Rank:        uint32(0),
							TgtIds:      []int32{1, 2, 3, 4},
							AvailBytes:  32 * humanize.GiByte,
							ClusterSize: 32 * humanize.MiByte,
							RoleBits:    storage.BdevRoleAll,
							UsableBytes: 32 * humanize.GiByte,
						}
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; nvme capacity adjusted": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleAll),
							}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						sd := mockSmd(storage.BdevRoleAll)
						// See TestServer_CtlSvc_adjustNvmeSize
						// 80 metadata, 128 wal, 64 rdb = 272 clusters
						sd.UsableBytes = (1024 - 272) * (32 * humanize.MiByte)
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; no health flag": {
			req: &ctlpb.ScanNvmeReq{Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleAll),
							}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.HealthStats = nil
						sd := mockSmd(storage.BdevRoleAll)
						sd.UsableBytes = (1024 - 272) * (32 * humanize.MiByte)
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; separate data role": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					// Roles are read from scan resp, adding here for posterity.
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(
							storage.BdevRoleWAL | storage.BdevRoleMeta),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(2)).
						WithBdevDeviceRoles(storage.BdevRoleData),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleWAL | storage.BdevRoleMeta),
							}
							return nc
						}(),
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(2)
							nc.SmdDevices = []*ctlpb.SmdDevice{
								mockSmd(storage.BdevRoleData),
							}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						sd := mockSmd(storage.BdevRoleWAL | storage.BdevRoleMeta)
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(2)
						sd := mockSmd(storage.BdevRoleData)
						sd.UsableBytes = 32 * humanize.GiByte
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; phase-2 scan (mem-ratio in req)": {
			req: &ctlpb.ScanNvmeReq{Meta: true, MemRatio: 0.5},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							sd := mockSmd(storage.BdevRoleAll)
							// Populated from scan request based on 0.5 MemRatio.
							sd.MetaSize = defMetaSize * 2
							nc.SmdDevices = []*ctlpb.SmdDevice{sd}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.HealthStats = nil
						sd := mockSmd(storage.BdevRoleAll)
						sd.MetaSize = defMetaSize * 2
						// Before doubling meta-size, 272 clusters removed from 1024
						// 128 wal, 64 rdb, 80 meta. Add 80 meta gives 352 to remove.
						sd.UsableBytes = (1024 - 352) * (32 * humanize.MiByte)
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				// Double MetaSize passed in request because of 0.5 MemRatio.
				{Meta: true, MemRatio: 0.5, MetaSize: defMetaSize * 2, RdbSize: defRdbSize},
			},
		},
		"scan remote; bdev with md-on-ssd roles in config; duplicate and sysXS tgt ids": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassRam.String()).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1)).
						WithBdevDeviceRoles(storage.BdevRoleAll),
				},
			},
			engStopped: []bool{false},
			engErr:     []error{nil},
			engRes: []ctlpb.ScanNvmeResp{
				ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						func() *ctlpb.NvmeController {
							nc := proto.MockNvmeController(1)
							sd := mockSmd(storage.BdevRoleAll)
							sd.TgtIds = []int32{
								1024, 1024, 1, 1, 2, 2, 3, 3, 4, 4,
							}
							nc.SmdDevices = []*ctlpb.SmdDevice{sd}
							return nc
						}(),
					},
				},
			},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						sd := mockSmd(storage.BdevRoleAll)
						sd.TgtIds = []int32{
							// See storage.SmdDevice.UnmarshalJSON()
							// for tgtID sanitization.
							1024, 1024, 1, 1, 2, 2, 3, 3, 4, 4,
						}
						// See TestServer_CtlSvc_adjustNvmeSize
						// 80 metadata, 128 wal, 64 rdb = 272 clusters
						sd.UsableBytes = (1024 - 272) * (32 * humanize.MiByte)
						nc.SmdDevices = []*ctlpb.SmdDevice{sd}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; collate results from multiple engines": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList("/dev/pmem1").
						WithScmMountPoint("/mnt/daos1"),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(3),
							test.MockPCIAddr(4)),
				},
			},
			scmNamespaces: []*ctlpb.ScmNamespace{
				{
					Mount: &ctlpb.ScmNamespace_Mount{
						Path:        defScmMountPt,
						AvailBytes:  defMountAvail,
						UsableBytes: defMountUsable,
						Class:       storage.ClassDcpm.String(),
					},
				},
				{
					Mount: &ctlpb.ScmNamespace_Mount{
						Rank:        1,
						Path:        "/mnt/daos1",
						AvailBytes:  defMountAvail,
						UsableBytes: defMountUsable,
						Class:       storage.ClassDcpm.String(),
					},
				},
			},
			engRes: []ctlpb.ScanNvmeResp{
				{
					Ctrlrs: proto.NvmeControllers{
						proto.MockNvmeController(1),
						proto.MockNvmeController(2),
					},
					State: new(ctlpb.ResponseState),
				},
				{
					Ctrlrs: proto.NvmeControllers{
						proto.MockNvmeController(3),
						proto.MockNvmeController(4),
					},
					State: new(ctlpb.ResponseState),
				},
			},
			engErr:     []error{nil, nil},
			engStopped: []bool{false, false},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(1),
					proto.MockNvmeController(2),
					proto.MockNvmeController(3),
					proto.MockNvmeController(4),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; both engine scans fail": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList("/dev/pmem1").
						WithScmMountPoint("/mnt/daos1"),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(3),
							test.MockPCIAddr(4)),
				},
			},
			engRes:     []ctlpb.ScanNvmeResp{{}, {}},
			engErr:     []error{errors.New("fail1"), errors.New("fail2")},
			engStopped: []bool{false, false},
			expErr:     errors.New("fail2"),
		},
		"scan remote; partial results with one failed engine scan": {
			req: &ctlpb.ScanNvmeReq{Health: true, Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList("/dev/pmem1").
						WithScmMountPoint("/mnt/daos1"),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(3),
							test.MockPCIAddr(4)),
				},
			},
			scmNamespaces: []*ctlpb.ScmNamespace{
				{
					Mount: &ctlpb.ScmNamespace_Mount{
						Path:        defScmMountPt,
						AvailBytes:  defMountAvail,
						UsableBytes: defMountUsable,
						Class:       storage.ClassDcpm.String(),
					},
				},
				{
					Mount: &ctlpb.ScmNamespace_Mount{
						Rank:        1,
						Path:        "/mnt/daos1",
						AvailBytes:  defMountAvail,
						UsableBytes: defMountUsable,
						Class:       storage.ClassDcpm.String(),
					},
				},
			},
			engRes: []ctlpb.ScanNvmeResp{
				{},
				{
					Ctrlrs: proto.NvmeControllers{
						proto.MockNvmeController(3),
						proto.MockNvmeController(4),
					},
					State: new(ctlpb.ResponseState),
				},
			},
			engErr:     []error{errors.New("fail"), nil},
			engStopped: []bool{false, false},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					proto.MockNvmeController(3),
					proto.MockNvmeController(4),
				},
				State: &ctlpb.ResponseState{
					Error:  "instance 0: fail",
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
				},
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
				{Health: true, Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
		"scan remote; filter results based on request basic flag": {
			req: &ctlpb.ScanNvmeReq{Basic: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			engRes: []ctlpb.ScanNvmeResp{
				{
					Ctrlrs: proto.NvmeControllers{
						proto.MockNvmeController(1),
						proto.MockNvmeController(2),
					},
					State: new(ctlpb.ResponseState),
				},
			},
			engErr:     []error{nil},
			engStopped: []bool{false},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.HealthStats = nil
						nc.SmdDevices = nil
						nc.FwRev = ""
						nc.Model = ""
						return nc
					}(),
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(2)
						nc.HealthStats = nil
						nc.SmdDevices = nil
						nc.FwRev = ""
						nc.Model = ""
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Basic: true},
			},
		},
		"scan local; filter results based on request basic flag": {
			req: &ctlpb.ScanNvmeReq{Basic: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(1),
							test.MockPCIAddr(2)),
				},
			},
			provRes: &storage.BdevScanResponse{
				Controllers: storage.NvmeControllers{
					storage.MockNvmeController(1),
					storage.MockNvmeController(2),
				},
			},
			engStopped: []bool{true},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(1)
						nc.HealthStats = nil
						nc.SmdDevices = nil
						nc.FwRev = ""
						nc.Model = ""
						return nc
					}(),
					func() *ctlpb.NvmeController {
						nc := proto.MockNvmeController(2)
						nc.HealthStats = nil
						nc.SmdDevices = nil
						nc.FwRev = ""
						nc.Model = ""
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{
					DeviceList: storage.MustNewBdevDeviceList(
						test.MockPCIAddr(1), test.MockPCIAddr(2)),
				},
			},
		},
		"scan local; bdevs in config; vmd enabled": {
			req: &ctlpb.ScanNvmeReq{},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList("0000:05:05.5"),
				},
			},
			provRes: &storage.BdevScanResponse{
				Controllers: storage.NvmeControllers{
					&storage.NvmeController{PciAddr: "050505:01:00.0"},
					&storage.NvmeController{PciAddr: "050505:03:00.0"},
				},
			},
			engStopped: []bool{true},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					func() *ctlpb.NvmeController {
						nc := &ctlpb.NvmeController{
							PciAddr:  "050505:01:00.0",
							DevState: ctlpb.NvmeDevState_NORMAL,
						}
						nc.SmdDevices = []*ctlpb.SmdDevice{
							{Rank: uint32(ranklist.NilRank)},
						}
						return nc
					}(),
					func() *ctlpb.NvmeController {
						nc := &ctlpb.NvmeController{
							PciAddr:  "050505:03:00.0",
							DevState: ctlpb.NvmeDevState_NORMAL,
						}
						nc.SmdDevices = []*ctlpb.SmdDevice{
							{Rank: uint32(ranklist.NilRank)},
						}
						return nc
					}(),
				},
				State: new(ctlpb.ResponseState),
			},
			expBackendScanCalls: []storage.BdevScanRequest{
				{DeviceList: storage.MustNewBdevDeviceList("0000:05:05.5")},
			},
		},
		"scan remote; bdevs in config; vmd enabled": {
			req: &ctlpb.ScanNvmeReq{Meta: true},
			engTierCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()).
						WithScmDeviceList(defScmDev).
						WithScmMountPoint(defScmMountPt),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList("0000:05:05.5"),
				},
			},
			engRes: []ctlpb.ScanNvmeResp{
				{
					Ctrlrs: proto.NvmeControllers{
						&ctlpb.NvmeController{PciAddr: "050505:01:00.0"},
					},
					State: new(ctlpb.ResponseState),
				},
			},
			engErr:     []error{nil},
			engStopped: []bool{false},
			expResp: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					&ctlpb.NvmeController{PciAddr: "050505:01:00.0"},
				},
				State: new(ctlpb.ResponseState),
			},
			expRemoteScanCalls: []*ctlpb.ScanNvmeReq{
				{Meta: true, MetaSize: defMetaSize, RdbSize: defRdbSize},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			if tc.provRes == nil {
				tc.provRes = defProviderScanRes
			}
			if tc.engRes == nil {
				tc.engRes = []ctlpb.ScanNvmeResp{*defEngineScanRes}
			}

			if len(tc.engStopped) != len(tc.engTierCfgs) {
				t.Fatal("len tc.engStopped != len tc.tierCfgs")
			}

			if tc.scmNamespaces == nil {
				tc.scmNamespaces = []*ctlpb.ScmNamespace{
					{
						Mount: &ctlpb.ScmNamespace_Mount{
							Path:        defScmMountPt,
							AvailBytes:  defMountAvail,
							UsableBytes: defMountUsable,
							Class:       storage.ClassRam.String(),
						},
					},
				}
			}

			var remoteScanCalls []*ctlpb.ScanNvmeReq
			idx := 0
			// Mock per-engine-scan function to focus on unit testing bdevScan().
			scanEngineBdevs = func(_ context.Context, _ Engine, eReq *ctlpb.ScanNvmeReq) (*ctlpb.ScanNvmeResp, error) {
				// Store request call.
				remoteScanCalls = append(remoteScanCalls, eReq)

				// Generate response.
				if len(tc.engRes) <= idx {
					t.Fatal("engine scan called but response not specified")
				}
				if len(tc.engErr) <= idx {
					t.Fatal("engine scan called but error not specified")
				}
				engRes := tc.engRes[idx]
				engErr := tc.engErr[idx]
				idx++

				return &engRes, engErr
			}
			defer func() {
				scanEngineBdevs = bdevScanEngine
			}()

			if tc.engTgtCount == 0 {
				tc.engTgtCount = defTgtCount
			}
			engCfgs := []*engine.Config{}
			for _, tcs := range tc.engTierCfgs {
				engCfg := engine.MockConfig().WithStorage(tcs...).
					WithTargetCount(tc.engTgtCount)
				engCfgs = append(engCfgs, engCfg)
			}
			sCfg := config.DefaultServer().WithEngines(engCfgs...).
				WithDisableHugepages(tc.disableHPs)

			bmbc := &bdev.MockBackendConfig{
				ScanRes: tc.provRes,
				ScanErr: tc.provErr,
			}
			bmb := bdev.NewMockBackend(bmbc)
			smb := scm.NewMockBackend(nil)

			cs := newMockControlServiceFromBackends(t, log, sCfg, bmb, smb, nil,
				tc.engStopped...)

			resp, err := bdevScan(test.Context(t), cs, tc.req, tc.scmNamespaces)
			test.CmpErr(t, tc.expErr, err)
			if err != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, resp,
				defStorageScanCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			cmpopt := cmp.Comparer(func(x, y *storage.BdevDeviceList) bool {
				if x == nil && y == nil {
					return true
				}
				return x.Equals(y)
			})

			// Verify expected provider backend scan requests have been made.
			bmb.RLock()
			if len(tc.expBackendScanCalls) != len(bmb.ScanCalls) {
				t.Fatalf("unexpected number of backend scan calls, want %d got %d",
					len(tc.expBackendScanCalls), len(bmb.ScanCalls))
			}
			if diff := cmp.Diff(tc.expBackendScanCalls, bmb.ScanCalls,
				append(defStorageScanCmpOpts, cmpopt)...); diff != "" {
				t.Fatalf("unexpected backend scan calls (-want, +got):\n%s\n", diff)
			}
			bmb.RUnlock()

			// Verify expected remote drpc scan requests have been made.
			if len(tc.expRemoteScanCalls) != len(remoteScanCalls) {
				t.Fatalf("unexpected number of remote scan calls, want %d got %d",
					len(tc.expRemoteScanCalls), len(remoteScanCalls))
			}
			if diff := cmp.Diff(tc.expRemoteScanCalls, remoteScanCalls,
				append(defStorageScanCmpOpts, cmpopt)...); diff != "" {
				t.Fatalf("unexpected remote scan calls (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_CtlSvc_StorageScan(t *testing.T) {
	ctrlr := storage.MockNvmeController()
	ctrlr.SmdDevices = nil
	ctrlrPB := proto.MockNvmeController()
	ctrlrPB.HealthStats = nil
	ctrlrPB.SmdDevices = nil
	ctrlrPB2 := proto.MockNvmeController(2)
	ctrlrPB2.HealthStats = nil
	ctrlrPB2.SmdDevices = nil
	ctrlrPBwHealth := proto.MockNvmeController()
	ctrlrPBwHealth.SmdDevices = nil
	ctrlrPBBasic := proto.MockNvmeController()
	ctrlrPBBasic.HealthStats = nil
	ctrlrPBBasic.SmdDevices = nil
	ctrlrPBBasic.FwRev = ""
	ctrlrPBBasic.Model = ""

	for name, tc := range map[string]struct {
		req             *ctlpb.StorageScanReq
		bdevScanRes     *ctlpb.ScanNvmeResp
		bdevScanErr     error
		smbc            *scm.MockBackendConfig
		tierCfgs        storage.TierConfigs
		enginesNotReady bool
		smsc            *system.MockSysConfig
		targetCount     int
		ctrlMdPath      string
		memPageSize     uint64 // Reported by the engine when it is ready: 0 if it did not
		disableHPs      bool
		noSrvCfg        bool
		nilReq          bool
		expResp         *ctlpb.StorageScanResp
		expErr          error
	}{
		"nil request": {
			nilReq: true,
			expErr: errNilReq,
		},
		"missing server config": {
			noSrvCfg: true,
			expErr:   errNoSrvCfg,
		},
		"successful scan; scm namespaces": {
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
					ctrlrPB2,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes:    storage.ScmModules{storage.MockScmModule()},
				GetNamespacesRes: storage.ScmNamespaces{storage.MockScmNamespace()},
			},
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						ctrlrPB,
						ctrlrPB2,
					},
					State: new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{proto.MockScmNamespace()},
					State:      new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"successful scan; no scm namespaces": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes: storage.ScmModules{storage.MockScmModule()},
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					Modules: proto.ScmModules{proto.MockScmModule()},
					State:   new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"successful scan; multiple bdev tiers in config": {
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
					ctrlrPB2,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes: storage.ScmModules{storage.MockScmModule()},
			},
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(test.MockPCIAddr(1)),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(test.MockPCIAddr(2)),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						ctrlrPB,
						ctrlrPB2,
					},
					State: new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					Modules: proto.ScmModules{proto.MockScmModule()},
					State:   new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"spdk scan failure": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				State: &ctlpb.ResponseState{
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					Error:  "spdk scan failed",
				},
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes:    storage.ScmModules{storage.MockScmModule()},
				GetNamespacesRes: storage.ScmNamespaces{storage.MockScmNamespace()},
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					State: &ctlpb.ResponseState{
						Error:  "spdk scan failed",
						Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					},
				},
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{proto.MockScmNamespace()},
					State:      new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"hugepages disabled": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes:    storage.ScmModules{storage.MockScmModule()},
				GetNamespacesRes: storage.ScmNamespaces{storage.MockScmNamespace()},
			},
			disableHPs: true,
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					State: &ctlpb.ResponseState{},
				},
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{proto.MockScmNamespace()},
					State:      new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"scm module discovery failure": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					State: &ctlpb.ResponseState{
						Error:  "scm discover failed",
						Status: ctlpb.ResponseStatus_CTL_ERR_SCM,
					},
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"scm module discovery failure; no pmem in cfg": {
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				// SCM discovery failure ignored as no PMem specified in config.
				Scm: &ctlpb.ScanScmResp{
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"scm module discovery failure; ram class scm in cfg": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				// SCM discovery failure ignored as no PMem specified in config.
				Scm: &ctlpb.ScanScmResp{
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"all discover fail": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				State: &ctlpb.ResponseState{
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					Error:  "spdk scan failed",
				},
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					State: &ctlpb.ResponseState{
						Error:  "spdk scan failed",
						Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					},
				},
				Scm: &ctlpb.ScanScmResp{
					State: &ctlpb.ResponseState{
						Error:  "scm discover failed",
						Status: ctlpb.ResponseStatus_CTL_ERR_SCM,
					},
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"scan bdev; vmd enabled": {
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					&ctlpb.NvmeController{PciAddr: "050505:01:00.0"},
				},
				State: new(ctlpb.ResponseState),
			},
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList("0000:05:05.5"),
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{
						&ctlpb.NvmeController{PciAddr: "050505:01:00.0"},
					},
					State: new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"ram class scm in cfg; usage requested": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
				Nvme: &ctlpb.ScanNvmeReq{
					Meta: true,
				},
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				// SCM discovery failure ignored as no PMem specified in config.
				// Namespace details returned for ramdisk (no stats in test but
				// usage flag in request results in mountpoint being returned).
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						proto.MockScmNamespaceRamdisk(0),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"ram class scm in cfg; usage requested; engine not started": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
				Nvme: &ctlpb.ScanNvmeReq{
					Meta: true,
				},
			},
			enginesNotReady: true,
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				// If engine isn't started, nil-rank will be associated with
				// namespace.
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						func() *ctlpb.ScmNamespace {
							ns := proto.MockScmNamespaceRamdisk(0)
							ns.Mount.Rank = uint32(ranklist.NilRank)
							return ns
						}(),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"ram class scm and nvme with all roles in cfg; usage requested; engine not ready": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmRamdiskSize(64),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr).
					WithBdevDeviceRoles(storage.BdevRoleAll),
			},
			targetCount: 5,
			ctrlMdPath:  "/var/daos/control_meta",
			memPageSize: 0,
			smsc: &system.MockSysConfig{
				GetfsUsageResps: []system.GetfsUsageRetval{
					{Total: 64 * humanize.GiByte, Avail: 64 * humanize.GiByte},
				},
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
			},
			enginesNotReady: true,
			// An engine which is not ready did not report its page size yet: it has no
			// usable space and must not make the scan fail.
			expResp: &ctlpb.StorageScanResp{
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						func() *ctlpb.ScmNamespace {
							ns := proto.MockScmNamespaceRamdisk(0)
							ns.Mount.Rank = uint32(ranklist.NilRank)
							return ns
						}(),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"ram class scm and nvme with all roles in cfg; usage requested; engine ready without page size": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmRamdiskSize(64),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr).
					WithBdevDeviceRoles(storage.BdevRoleAll),
			},
			targetCount: 5,
			ctrlMdPath:  "/var/daos/control_meta",
			memPageSize: 0,
			smsc: &system.MockSysConfig{
				GetfsUsageResps: []system.GetfsUsageRetval{
					{Total: 64 * humanize.GiByte, Avail: 64 * humanize.GiByte},
				},
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
			},
			expErr: errors.New("adjust SCM usable size: engine 0 did not report the page size"),
		},
		"ram class scm and nvme with all roles in cfg; usage requested; engine ready with page size": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassRam.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmRamdiskSize(64),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr).
					WithBdevDeviceRoles(storage.BdevRoleAll),
			},
			targetCount: 5,
			ctrlMdPath:  "/var/daos/control_meta",
			memPageSize: 16 * humanize.MiByte,
			smsc: &system.MockSysConfig{
				GetfsUsageResps: []system.GetfsUsageRetval{
					{Total: 64 * humanize.GiByte, Avail: 64 * humanize.GiByte},
				},
			},
			smbc: &scm.MockBackendConfig{
				GetModulesErr: errors.New("scm discover failed"),
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
			},
			expResp: &ctlpb.StorageScanResp{
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						func() *ctlpb.ScmNamespace {
							ns := proto.MockScmNamespaceRamdisk(0)
							ns.Size = 64 * humanize.GiByte
							ns.Mount.TotalBytes = 64 * humanize.GiByte
							ns.Mount.AvailBytes = 64 * humanize.GiByte
							// 63 GiB once the RDB is removed, aligned down to
							// 806 pages of 16 MiB for each of the 5 targets
							ns.Mount.UsableBytes = 806 * 5 * 16 * humanize.MiByte
							return ns
						}(),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"dcpm class scm in cfg; usage requested": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes:    storage.ScmModules{storage.MockScmModule()},
				GetNamespacesRes: storage.ScmNamespaces{storage.MockScmNamespace(0)},
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
				Nvme: &ctlpb.ScanNvmeReq{
					Meta: true,
				},
			},
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						func() *ctlpb.ScmNamespace {
							ns := proto.MockScmNamespace(0)
							ns.Mount = proto.MockScmMountPoint(0)
							ns.Mount.AvailBytes = 0
							ns.Mount.TotalBytes = 0
							return ns
						}(),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
		"dcpm class scm in cfg; usage requested; engine not started": {
			tierCfgs: storage.TierConfigs{
				storage.NewTierConfig().
					WithStorageClass(storage.ClassDcpm.String()).
					WithScmMountPoint("/mnt/daos0").
					WithScmDeviceList("/dev/pmem0"),
				storage.NewTierConfig().
					WithStorageClass(storage.ClassNvme.String()).
					WithBdevDeviceList(ctrlr.PciAddr, test.MockPCIAddr(2)),
			},
			bdevScanRes: &ctlpb.ScanNvmeResp{
				Ctrlrs: proto.NvmeControllers{
					ctrlrPB,
				},
				State: new(ctlpb.ResponseState),
			},
			smbc: &scm.MockBackendConfig{
				GetModulesRes:    storage.ScmModules{storage.MockScmModule()},
				GetNamespacesRes: storage.ScmNamespaces{storage.MockScmNamespace(0)},
			},
			req: &ctlpb.StorageScanReq{
				Scm: &ctlpb.ScanScmReq{
					Usage: true,
				},
				Nvme: &ctlpb.ScanNvmeReq{
					Meta: true,
				},
			},
			enginesNotReady: true,
			expResp: &ctlpb.StorageScanResp{
				Nvme: &ctlpb.ScanNvmeResp{
					Ctrlrs: proto.NvmeControllers{ctrlrPB},
					State:  new(ctlpb.ResponseState),
				},
				Scm: &ctlpb.ScanScmResp{
					Namespaces: proto.ScmNamespaces{
						func() *ctlpb.ScmNamespace {
							ns := proto.MockScmNamespace(0)
							ns.Mount = proto.MockScmMountPoint(0)
							ns.Mount.AvailBytes = 0
							ns.Mount.TotalBytes = 0
							ns.Mount.Rank = uint32(ranklist.NilRank)
							ns.Size = 0
							return ns
						}(),
					},
					State: new(ctlpb.ResponseState),
				},
				SysMemInfo: control.MockPBSysMemInfo(),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			engineCfg := engine.MockConfig().WithStorage(tc.tierCfgs...)
			if tc.targetCount > 0 {
				engineCfg.WithTargetCount(tc.targetCount)
			}
			if tc.ctrlMdPath != "" {
				engineCfg.WithStorageControlMetadataPath(tc.ctrlMdPath)
			}
			engineCfgs := []*engine.Config{engineCfg}
			sCfg := config.DefaultServer().WithEngines(engineCfgs...).
				WithDisableHugepages(tc.disableHPs)

			var cs *ControlService
			if tc.enginesNotReady {
				cs = mockControlService(t, log, sCfg, nil, tc.smbc, tc.smsc, true)
			} else {
				cs = mockControlService(t, log, sCfg, nil, tc.smbc, tc.smsc)
			}
			for _, ei := range cs.harness.Instances() {
				ei.(*EngineInstance).setMemPageSize(tc.memPageSize)
			}

			scanBdevs = func(_ context.Context, c *ControlService, _ *ctlpb.ScanNvmeReq, _ []*ctlpb.ScmNamespace) (*ctlpb.ScanNvmeResp, error) {
				return tc.bdevScanRes, tc.bdevScanErr
			}
			defer func() {
				scanBdevs = bdevScan
			}()

			if tc.req == nil && !tc.nilReq {
				tc.req = &ctlpb.StorageScanReq{
					Scm:  new(ctlpb.ScanScmReq),
					Nvme: new(ctlpb.ScanNvmeReq),
				}
			}
			if tc.noSrvCfg {
				cs.srvCfg = nil
			}

			resp, err := cs.StorageScan(test.Context(t), tc.req)
			test.CmpErr(t, tc.expErr, err)
			if err != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, resp, defStorageScanCmpOpts...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_checkTmpfsMem(t *testing.T) {
	for name, tc := range map[string]struct {
		scmCfgs     map[int]*storage.TierConfig
		memInfoErr  error
		memAvailGiB int
		expErr      error
	}{
		"pmem tier; skip check": {
			scmCfgs: map[int]*storage.TierConfig{
				0: {
					Class: storage.ClassDcpm,
				},
			},
		},
		"meminfo fetch fails": {
			scmCfgs: map[int]*storage.TierConfig{
				0: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 5,
					},
				},
			},
			memInfoErr: errors.New("fail"),
			expErr:     errors.New("fail"),
		},
		"single engine; ram tier; perform check; low mem": {
			scmCfgs: map[int]*storage.TierConfig{
				0: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 5,
					},
				},
			},
			memAvailGiB: 4,
			expErr: storage.FaultRamdiskLowMem("Available", 5*humanize.GiByte,
				4.5*humanize.GiByte, 4*humanize.GiByte),
		},
		"single engine; ram tier; perform check": {
			scmCfgs: map[int]*storage.TierConfig{
				0: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 5,
					},
				},
			},
			memAvailGiB: 5,
		},
		"dual engine; ram tier; perform check; low mem": {
			scmCfgs: map[int]*storage.TierConfig{
				0: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 80,
					},
				},
				1: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 80,
					},
				},
			},
			memAvailGiB: 140,
			expErr: storage.FaultRamdiskLowMem("Available", 160*humanize.GiByte,
				144*humanize.GiByte, 140*humanize.GiByte),
		},
		"dual engine; ram tier; perform check": {
			scmCfgs: map[int]*storage.TierConfig{
				1: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 80,
					},
				},
				0: {
					Class: storage.ClassRam,
					Scm: storage.ScmConfig{
						RamdiskSize: 80,
					},
				},
			},
			memAvailGiB: 145,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			getSysMemInfo := func() (*common.SysMemInfo, error) {
				smi := common.SysMemInfo{}
				smi.HugepageSizeKiB = 2048
				smi.MemAvailableKiB = (humanize.GiByte * tc.memAvailGiB) / humanize.KiByte
				return &smi, tc.memInfoErr
			}

			gotErr := checkTmpfsMem(log, tc.scmCfgs, getSysMemInfo)
			test.CmpErr(t, tc.expErr, gotErr)
		})
	}
}

func TestServer_CtlSvc_StorageFormat(t *testing.T) {
	mockNvmeController0 := storage.MockNvmeController(0)
	mockNvmeController1 := storage.MockNvmeController(1)

	for name, tc := range map[string]struct {
		scmMounted       bool   // if scmMounted we emulate ext4 fs is mounted
		tmpfsEmpty       []bool // per-instance like sMounts; missing entries mean false
		superblockExists bool
		instancesStarted bool // engine already started
		sMounts          []string
		sClass           storage.Class
		sDevs            []string
		sSize            int
		bClass           storage.Class
		bDevs            [][]string
		bSize            int
		bmbcs            []*bdev.MockBackendConfig
		mdOnSsd          bool
		mdFormatErr      error
		awaitTimeout     time.Duration
		getSysMemInfo    common.GetSysMemInfoFn
		disableHPs       bool
		nilReq           bool
		noSrvCfg         bool
		expAwaitExit     bool
		expAwaitErr      error
		expResp          *ctlpb.StorageFormatResp
		expErr           error
		reformat         bool   // indicates setting of reformat parameter
		replace          bool   // indicates setting of replace parameter
		expStartReady    []bool // per-instance; missing entries mean false
	}{
		"nil request": {
			nilReq: true,
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{},
				Mrets: []*ctlpb.ScmMountResult{},
			},
			expErr: errNilReq,
		},
		"missing server config": {
			noSrvCfg: true,
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{},
				Mrets: []*ctlpb.ScmMountResult{},
			},
			expErr: errNoSrvCfg,
		},
		"ram no nvme": {
			sMounts: []string{"/mnt/daos"},
			sClass:  storage.ClassRam,
			sSize:   6,
			bmbcs:   []*bdev.MockBackendConfig{{}},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"dcpm no nvme": {
			sMounts: []string{"/mnt/daos"},
			sClass:  storage.ClassDcpm,
			sDevs:   []string{"/dev/pmem1"},
			bmbcs:   []*bdev.MockBackendConfig{{}},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"nvme and ram; use of hugepages disabled": {
			sMounts: []string{"/mnt/daos"},
			sClass:  storage.ClassRam,
			sDevs:   []string{"/dev/pmem1"}, // ignored if SCM class is ram
			sSize:   6,
			bClass:  storage.ClassNvme,
			bDevs:   [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{
							mockNvmeController0,
						},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			disableHPs: true,
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   fmt.Sprintf(msgNvmeFormatSkipHPD, 0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"nvme and ram": {
			sMounts: []string{"/mnt/daos"},
			sClass:  storage.ClassRam,
			sDevs:   []string{"/dev/pmem1"}, // ignored if SCM class is ram
			sSize:   6,
			bClass:  storage.ClassNvme,
			bDevs:   [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"aio file no size and ram": {
			sMounts: []string{"/mnt/daos"},
			sClass:  storage.ClassRam,
			sDevs:   []string{"/dev/pmem1"}, // ignored if SCM class is ram
			sSize:   6,
			bClass:  storage.ClassFile,
			bDevs:   [][]string{{"/tmp/daos-bdev"}},
			bSize:   6,
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							"/tmp/daos-bdev": new(storage.BdevDeviceFormatResponse),
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: "/tmp/daos-bdev",
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"nvme and dcpm; replace set": {
			sMounts:       []string{"/mnt/daos"},
			sClass:        storage.ClassDcpm,
			sDevs:         []string{"dev/pmem0"},
			bClass:        storage.ClassNvme,
			bDevs:         [][]string{{mockNvmeController0.PciAddr}},
			replace:       true,
			expStartReady: []bool{true},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"io instance already running": { // await should exit immediately
			instancesStarted: true,
			scmMounted:       true,
			sMounts:          []string{"/mnt/daos"},
			sClass:           storage.ClassRam,
			sSize:            6,
			bClass:           storage.ClassNvme,
			bDevs:            [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expAwaitExit: true,
			expAwaitErr:  errors.New("can't wait for storage: instance 0 already started"),
			awaitTimeout: time.Second,
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipNotDone,
								0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		// if emulated scm (ram) is already formatted and mounted (with
		// superblock) then awaitStorageReady() will not wait and format
		// attempt should fail with no reformat option set
		"ram already mounted no reformat": {
			scmMounted: true,
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassRam,
			sSize:      6,
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipNotDone,
								0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		"ram already mounted but empty": {
			scmMounted: true,
			tmpfsEmpty: []bool{true},
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassRam,
			sSize:      6,
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		// MD-on-SSD replace: awaitStorageReady() force-reformats the ramdisk before
		// the engine blocks on format, so the replaced engine's tmpfs reads as
		// mounted-but-empty here.
		"MD-on-SSD ramdisk already mounted but empty; replace set": {
			mdOnSsd:       true,
			scmMounted:    true,
			tmpfsEmpty:    []bool{true},
			replace:       true,
			expStartReady: []bool{true},
			sMounts:       []string{"/mnt/daos"},
			sClass:        storage.ClassRam,
			sSize:         6,
			bClass:        storage.ClassNvme,
			bDevs:         [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr:  mockNvmeController0.PciAddr,
						State:    new(ctlpb.ResponseState),
						RoleBits: storage.BdevRoleAll,
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		"MD-on-SSD; replace set; metadata format fails": {
			mdOnSsd:     true,
			mdFormatErr: errors.New("metadata format failed"),
			scmMounted:  true,
			replace:     true,
			sMounts:     []string{"/mnt/daos"},
			sClass:      storage.ClassRam,
			sSize:       6,
			bClass:      storage.ClassNvme,
			bDevs:       [][]string{{mockNvmeController0.PciAddr}},
			bmbcs:       []*bdev.MockBackendConfig{{}},
			expResp: &ctlpb.StorageFormatResp{
				Mrets: []*ctlpb.ScmMountResult{{Mntpoint: "/mnt/daos"}},
			},
			expErr: errors.New("formatting control metadata storage: metadata format failed"),
		},
		"ram already mounted and not empty; replace set": {
			scmMounted: true,
			replace:    true,
			tmpfsEmpty: []bool{false},
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassRam,
			sSize:      6,
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipFail,
								0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_ERR_SCM,
							Error:  fmt.Sprintf(msgReplaceRamdiskNotWiped, 0),
						},
					},
				},
			},
		},
		"ram already mounted and reformat set": {
			scmMounted: true,
			reformat:   true,
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassRam,
			sSize:      6,
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"dcpm already mounted no reformat": {
			scmMounted: true,
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassDcpm,
			sDevs:      []string{"/dev/pmem1"},
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipNotDone,
								0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		"dcpm already mounted no reformat; replace succeeds": {
			scmMounted: true,
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassDcpm,
			sDevs:      []string{"/dev/pmem1"},
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			replace:    true,
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipNotDone,
								0),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
				},
			},
		},
		"dcpm already mounted and reformat set": {
			scmMounted: true,
			reformat:   true,
			sMounts:    []string{"/mnt/daos"},
			sClass:     storage.ClassDcpm,
			sDevs:      []string{"/dev/pmem1"},
			bClass:     storage.ClassNvme,
			bDevs:      [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		// if superblock exists, awaitStorageReady() won't wait
		"superblock exists and reformat set": {
			scmMounted:       true,
			superblockExists: true,
			reformat:         true,
			sMounts:          []string{"/mnt/daos"},
			sClass:           storage.ClassDcpm,
			sDevs:            []string{"/dev/pmem1"},
			bClass:           storage.ClassNvme,
			bDevs:            [][]string{{mockNvmeController0.PciAddr}},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
				},
			},
			expAwaitExit: true,
			awaitTimeout: time.Second,
			expResp: &ctlpb.StorageFormatResp{
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint: "/mnt/daos",
						State:    new(ctlpb.ResponseState),
					},
				},
			},
		},
		"nvme and dcpm multi-io; replace succeeds": {
			sMounts: []string{"/mnt/daos0", "/mnt/daos1"},
			sClass:  storage.ClassDcpm,
			sDevs:   []string{"/dev/pmem0", "/dev/pmem1"},
			bClass:  storage.ClassNvme,
			bDevs: [][]string{
				{mockNvmeController0.PciAddr},
				{mockNvmeController1.PciAddr},
			},
			replace:       true,
			expStartReady: []bool{true, true},
			// One for each engine.
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController1},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController1.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
					{
						// this should be id 1 but mock
						// backend spits same output for
						// both I/O Engine instances
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint:    "/mnt/daos0",
						State:       new(ctlpb.ResponseState),
						Instanceidx: 0,
					},
					{
						Mntpoint:    "/mnt/daos1",
						State:       new(ctlpb.ResponseState),
						Instanceidx: 1,
					},
				},
			},
		},
		// Instance 0 is the --replace target and was successfully wiped
		// (empty); instance 1 shares the host but has also lost its
		// superblock while retaining non-empty storage so refuses
		"ram multi-io; second instance also missing superblock with stale data": {
			scmMounted:    true,
			replace:       true,
			tmpfsEmpty:    []bool{true, false},
			expStartReady: []bool{true, false},
			sMounts:       []string{"/mnt/daos0", "/mnt/daos1"},
			sClass:        storage.ClassRam,
			sSize:         6,
			bClass:        storage.ClassNvme,
			bDevs: [][]string{
				{mockNvmeController0.PciAddr},
				{mockNvmeController1.PciAddr},
			},
			bmbcs: []*bdev.MockBackendConfig{
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController0},
					},
					FormatRes: &storage.BdevFormatResponse{
						DeviceResponses: storage.BdevDeviceFormatResponses{
							mockNvmeController0.PciAddr: &storage.BdevDeviceFormatResponse{
								Formatted: true,
							},
						},
					},
				},
				{
					ScanRes: &storage.BdevScanResponse{
						Controllers: storage.NvmeControllers{mockNvmeController1},
					},
				},
			},
			expResp: &ctlpb.StorageFormatResp{
				Crets: []*ctlpb.NvmeControllerResult{
					{
						PciAddr: mockNvmeController0.PciAddr,
						State:   new(ctlpb.ResponseState),
					},
					{
						PciAddr: storage.NilBdevAddress,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info: fmt.Sprintf(msgNvmeFormatSkipFail,
								1),
						},
					},
				},
				Mrets: []*ctlpb.ScmMountResult{
					{
						Mntpoint:    "/mnt/daos0",
						Instanceidx: 0,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_SUCCESS,
							Info:   "SCM is already formatted",
						},
					},
					{
						Mntpoint:    "/mnt/daos1",
						Instanceidx: 1,
						State: &ctlpb.ResponseState{
							Status: ctlpb.ResponseStatus_CTL_ERR_SCM,
							Error:  fmt.Sprintf(msgReplaceRamdiskNotWiped, 1),
						},
					},
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			testDir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			if tc.expResp == nil {
				t.Fatal("expResp test case parameter required")
			}
			test.AssertEqual(t, len(tc.sMounts), len(tc.expResp.Mrets), name)
			test.AssertEqual(t, len(tc.sMounts), len(tc.bmbcs), name)
			for i := range tc.sMounts {
				// Hack to deal with creating the mountpoint in test.
				// FIXME (DAOS-3471): The tests in this layer really shouldn't be
				// reaching down far enough to actually interact with the filesystem.
				tc.sMounts[i] = filepath.Join(testDir, tc.sMounts[i])
				if len(tc.expResp.Mrets) > 0 {
					mp := &(tc.expResp.Mrets[i].Mntpoint)
					if *mp != "" {
						if strings.HasSuffix(tc.sMounts[i], *mp) {
							*mp = tc.sMounts[i]
						}
					}
				}
			}

			config := config.DefaultServer().WithDisableHugepages(tc.disableHPs)
			if tc.mdOnSsd {
				config.WithControlMetadata(storage.ControlMetadata{
					Path: filepath.Join(testDir, "control_metadata"),
				})
			}

			// validate test parameters
			if len(tc.sDevs) > 0 {
				test.AssertEqual(t, len(tc.sMounts), len(tc.sDevs), name)
			} else {
				tc.sDevs = []string{"/dev/pmem0", "/dev/pmem1"}
			}
			if len(tc.bDevs) > 0 {
				test.AssertEqual(t, len(tc.sMounts), len(tc.bDevs), name)
			} else {
				tc.bDevs = [][]string{{}, {}}
			}

			// map SCM mount targets to source devices
			devToMount := make(map[string]string)

			// add all I/O Engine configurations
			for idx, scmMount := range tc.sMounts {
				if tc.sClass == storage.ClassDcpm {
					devToMount[tc.sDevs[idx]] = scmMount
					t.Logf("sDevs[%d]= %v, value= %v", idx, tc.sDevs[idx], scmMount)
				}
				engine := engine.MockConfig().
					WithStorage(
						storage.NewTierConfig().
							WithScmMountPoint(scmMount).
							WithStorageClass(tc.sClass.String()).
							WithScmRamdiskSize(uint(tc.sSize)).
							WithScmDeviceList(tc.sDevs[idx]),
						storage.NewTierConfig().
							WithStorageClass(tc.bClass.String()).
							WithBdevFileSize(tc.bSize).
							WithBdevDeviceList(tc.bDevs[idx]...),
					)
				if tc.mdOnSsd {
					engine.WithStorageControlMetadataPath(config.Metadata.Path)
					engine.Storage.Tiers[1].WithBdevDeviceRoles(storage.BdevRoleAll)
				}
				config.Engines = append(config.Engines, engine)
			}

			getFsRetStr := "none"
			if tc.scmMounted {
				getFsRetStr = "ext4"
			}
			smsc := &system.MockSysConfig{
				IsMountedBool:  tc.scmMounted,
				GetfsStr:       getFsRetStr,
				SourceToTarget: devToMount,
				RealReadFile:   true,
			}
			if tc.sClass == storage.ClassRam {
				for i := range tc.sMounts {
					empty := i < len(tc.tmpfsEmpty) && tc.tmpfsEmpty[i]
					total := uint64(1234)
					avail := total
					if !empty {
						avail--
					}
					smsc.GetfsUsageResps = append(smsc.GetfsUsageResps,
						system.GetfsUsageRetval{Total: total, Avail: avail})
				}
			}
			sysProv := system.NewMockSysProvider(log, smsc)
			mounter := mount.NewProvider(log, sysProv)
			scmProv := scm.NewProvider(&scm.ProviderConfig{
				Log:       log,
				Sys:       sysProv,
				Mounter:   mounter,
				KernelCfg: system.KernelConfig{},
			})
			bdevProv := bdev.NewMockProvider(log, nil)
			if tc.getSysMemInfo == nil {
				tc.getSysMemInfo = func() (*common.SysMemInfo, error) {
					smi := common.SysMemInfo{}
					smi.MemAvailableKiB = (6 * humanize.GiByte) / humanize.KiByte
					return &smi, nil
				}
			}

			mscs := NewMockStorageControlService(log, config.Engines, sysProv, scmProv,
				bdevProv, tc.getSysMemInfo)
			metadataProv := &storage.MockMetadataProvider{
				NeedsFormatRes: tc.mdOnSsd,
				FormatErr:      tc.mdFormatErr,
			}
			if tc.mdOnSsd {
				mscs.storage = storage.MockProvider(log, 0, &storage.Config{
					ControlMetadata: config.Metadata,
				}, sysProv, scmProv, bdevProv, metadataProv)
			}

			cs := &ControlService{
				StorageControlService: *mscs,
				harness:               &EngineHarness{log: log},
				events:                nil, // No event processing needed for this unit test
				srvCfg:                config,
			}

			for i, ec := range config.Engines {
				root := filepath.Dir(tc.sMounts[i])
				if tc.scmMounted {
					root = tc.sMounts[i]
				}
				if err := os.MkdirAll(root, 0777); err != nil {
					t.Fatal(err)
				}

				trc := &engine.TestRunnerConfig{}
				trc.Running.Store(tc.instancesStarted)
				runner := engine.NewTestRunner(trc, ec)

				// Engine specific bdev provider.
				ebp := bdev.NewMockProvider(log, tc.bmbcs[i])
				esp := storage.MockProvider(log, 0, &ec.Storage, sysProv,
					scmProv, ebp, metadataProv)

				ei := NewEngineInstance(log, esp, nil, runner, nil)
				ei.ready.Store(tc.instancesStarted)
				ei.holdStart(func() {}) // every format is followed by a hold

				// if the instance is expected to have a valid superblock, create one
				if tc.superblockExists {
					if err := ei.createSuperblock(); err != nil {
						t.Fatal(err)
					}
				} else {
					ei.setSuperblock(nil)
				}

				if err := cs.harness.AddInstance(ei); err != nil {
					t.Fatal(err)
				}
			}

			instances := cs.harness.Instances()
			test.AssertEqual(t, len(tc.sMounts), len(instances), "nr mounts != nr instances")

			ctx, cancel := context.WithCancel(test.Context(t))
			if tc.awaitTimeout != 0 {
				ctx, cancel = context.WithTimeout(ctx, tc.awaitTimeout)
			}
			t.Cleanup(cancel)

			// Trigger await storage ready on each instance and send results to
			// awaitCh. awaitStorageReady() will set "waitFormat" flag, fire off
			// "onAwaitFormat" callbacks, select on "storageReady" channel then
			// finally unset "waitFormat" flag.
			awaitCh := make(chan error)
			for _, ei := range instances {
				t.Logf("call awaitStorageReady() (%d)", ei.Index())
				go func(ctx context.Context, e *EngineInstance) {
					select {
					case <-ctx.Done():
					case awaitCh <- e.awaitStorageReady(ctx):
					}
				}(ctx, ei.(*EngineInstance))
			}

			// When all instances are in awaiting format state ("waitFormat" set),
			// close awaitingFormat channel to signal ready state.
			awaitingFormat := make(chan struct{})
			t.Log("polling on 'waitFormat' state(s)")
			go func(ctxIn context.Context) {
				for {
					ready := true
					for _, ei := range instances {
						if !ei.(*EngineInstance).isAwaitingFormat() {
							ready = false
						}
					}
					if ready {
						close(awaitingFormat)
						return
					}
					select {
					case <-time.After(testShortTimeout):
					case <-ctxIn.Done():
						return
					}
				}
			}(ctx)

			select {
			case <-awaitingFormat:
				t.Log("storage is ready and waiting for format")
			case err := <-awaitCh:
				t.Log("rx on awaitCh from unusual awaitStorageReady() returns")
				test.CmpErr(t, tc.expAwaitErr, err)
				if !tc.expAwaitExit {
					t.Fatalf("unexpected exit from awaitStorageReady()")
				}
			case <-ctx.Done():
				t.Logf("context done (%s)", ctx.Err())
				test.CmpErr(t, tc.expAwaitErr, ctx.Err())
				if tc.expAwaitErr == nil {
					t.Fatal(ctx.Err())
				}
				if !tc.scmMounted {
					t.Fatalf("unexpected behavior of awaitStorageReady")
				}
			}

			var req *ctlpb.StorageFormatReq
			if !tc.nilReq {
				req = &ctlpb.StorageFormatReq{
					Reformat: tc.reformat,
					Replace:  tc.replace,
				}
			}
			if tc.noSrvCfg {
				cs.srvCfg = nil
			}

			resp, fmtErr := cs.StorageFormat(test.Context(t), req)
			test.CmpErr(t, tc.expErr, fmtErr)
			if fmtErr != nil {
				return
			}

			test.AssertEqual(t, len(tc.expResp.Crets), len(resp.Crets),
				"number of controller results")
			test.AssertEqual(t, len(tc.expResp.Mrets), len(resp.Mrets),
				"number of mount results")
			for _, exp := range tc.expResp.Crets {
				match := false
				for _, got := range resp.Crets {
					if diff := cmp.Diff(exp, got, test.DefaultCmpOpts()...); diff == "" {
						match = true
					}
				}
				if !match {
					t.Fatalf("unexpected results: (\nwant: %+v\ngot: %+v)",
						tc.expResp.Crets, resp.Crets)
				}
			}
			for _, exp := range tc.expResp.Mrets {
				match := false
				for _, got := range resp.Mrets {
					if diff := cmp.Diff(exp, got, test.DefaultCmpOpts()...); diff == "" {
						match = true
					}
				}
				if !match {
					t.Fatalf("unexpected results: (\nwant: %+v\ngot: %+v)",
						tc.expResp.Mrets, resp.Mrets)
				}
			}
			for idx, ei := range instances {
				released := false
				select {
				case released = <-ei.(*EngineInstance).startReady:
				default:
				}
				expReleased := idx < len(tc.expStartReady) && tc.expStartReady[idx]
				test.AssertEqual(t, expReleased, released,
					fmt.Sprintf("start hold released (instance %d)", idx))
			}
		})
	}
}

// mockFormatMetadataEngine is a minimal Engine double used to exercise
// ControlService.formatMetadata() in isolation.
type mockFormatMetadataEngine struct {
	MockInstance
	idx      uint32
	provider *storage.Provider
}

func (m *mockFormatMetadataEngine) Index() uint32 {
	return m.idx
}

func (m *mockFormatMetadataEngine) GetStorage() *storage.Provider {
	return m.provider
}

func newMockFormatMetadataEngine(log logging.Logger, idx uint32, mdPath string, superblockMissing bool) *mockFormatMetadataEngine {
	cfg := &storage.Config{ControlMetadata: storage.ControlMetadata{Path: mdPath}}
	sysProv := sysprov.NewMockSysProvider(log, nil)
	storProv := storage.MockProvider(log, int(idx), cfg, sysProv, nil, nil, nil)

	if mdPath != "" {
		superblockPath := filepath.Join(storProv.ControlMetadataEnginePath(), "superblock")
		if superblockMissing {
			sysProv = sysprov.NewMockSysProvider(log, &sysprov.MockSysConfig{
				ReadFileErrors: map[string]error{superblockPath: os.ErrNotExist},
			})
		} else {
			sysProv = sysprov.NewMockSysProvider(log, &sysprov.MockSysConfig{
				ReadFileResults: map[string][]byte{superblockPath: []byte("x")},
			})
		}
		storProv = storage.MockProvider(log, int(idx), cfg, sysProv, nil, nil, nil)
	}

	return &mockFormatMetadataEngine{
		MockInstance: *NewMockInstance(&MockInstanceConfig{Index: idx}),
		idx:          idx,
		provider:     storProv,
	}
}

func TestServer_CtlSvc_formatMetadata(t *testing.T) {
	for name, tc := range map[string]struct {
		mdPathConfigured    bool
		hostNeedsFormat     bool // ControlMetadataNeedsFormat() return value
		reformat            bool
		engineMissing       map[uint32]bool
		expMdFormatted      bool
		expFullFormatLog    bool
		expFormattedEngines []uint
	}{
		"legacy PMem mode: no control metadata path configured": {
			mdPathConfigured: false,
			engineMissing:    map[uint32]bool{0: false, 1: false},
			expMdFormatted:   false,
		},
		"host-level format needed (root or daos_control missing) formats all engines": {
			mdPathConfigured: true,
			hostNeedsFormat:  true,
			engineMissing:    map[uint32]bool{0: false, 1: false},
			expMdFormatted:   true,
			expFullFormatLog: true,
		},
		"reformat requested formats all engines even if none report missing": {
			mdPathConfigured: true,
			reformat:         true,
			engineMissing:    map[uint32]bool{0: false, 1: false},
			expMdFormatted:   true,
			expFullFormatLog: true,
		},
		"single engine missing superblock is (re)formatted without --replace": {
			mdPathConfigured:    true,
			engineMissing:       map[uint32]bool{0: false, 1: true},
			expMdFormatted:      true,
			expFormattedEngines: []uint{1},
		},
		"both engines missing superblock are (re)formatted without --replace": {
			mdPathConfigured:    true,
			engineMissing:       map[uint32]bool{0: true, 1: true},
			expMdFormatted:      true,
			expFormattedEngines: []uint{0, 1},
		},
		"no engines missing and no reformat requested: no format needed": {
			mdPathConfigured: true,
			engineMissing:    map[uint32]bool{0: false, 1: false},
			expMdFormatted:   false,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mdPath := ""
			if tc.mdPathConfigured {
				mdPath = "/mnt/control_metadata"
			}

			cs := &ControlService{
				StorageControlService: StorageControlService{
					log: log,
					storage: storage.MockProvider(log, 0, &storage.Config{
						ControlMetadata: storage.ControlMetadata{Path: mdPath},
					}, nil, nil, nil, &storage.MockMetadataProvider{
						NeedsFormatRes: tc.hostNeedsFormat,
					}),
				},
			}

			var instances []Engine
			for _, idx := range []uint32{0, 1} {
				instances = append(instances,
					newMockFormatMetadataEngine(log, idx, mdPath, tc.engineMissing[idx]))
			}

			mdFormatted, err := cs.formatMetadata(instances, tc.reformat)
			if err != nil {
				t.Fatalf("unexpected error: %s", err)
			}
			test.AssertEqual(t, tc.expMdFormatted, mdFormatted, "mdFormatted mismatch")

			if tc.expFullFormatLog {
				test.AssertTrue(t,
					strings.Contains(buf.String(), "formatting control metadata storage (all engines)"),
					"expected full (all engines) format log message, got: "+buf.String())
			} else if len(tc.expFormattedEngines) > 0 {
				expMsg := fmt.Sprintf("formatting control metadata storage for engines %v",
					tc.expFormattedEngines)
				test.AssertTrue(t, strings.Contains(buf.String(), expMsg),
					fmt.Sprintf("expected log message %q, got: %s", expMsg, buf.String()))
			}
		})
	}
}

func Test_notifyStorageReady(t *testing.T) {
	for name, tc := range map[string]struct {
		awaitingFormat bool
		skipped        bool
		replace        bool
		rank           uint32
		expNotifyCalls int
		expReplaceRank *ranklist.Rank
	}{
		"not awaiting format - no notification": {
			awaitingFormat: false,
			replace:        false,
			expNotifyCalls: 0,
		},
		"not awaiting format and skipped - no notification, debug log": {
			awaitingFormat: false,
			skipped:        true,
			replace:        false,
			expNotifyCalls: 0,
		},
		"awaiting format - standard join": {
			awaitingFormat: true,
			replace:        false,
			expNotifyCalls: 1,
			expReplaceRank: nil,
		},
		"awaiting format - replace with NilRank (auto-detect)": {
			awaitingFormat: true,
			replace:        true,
			rank:           uint32(ranklist.NilRank),
			expNotifyCalls: 1,
			expReplaceRank: func() *ranklist.Rank { r := ranklist.NilRank; return &r }(),
		},
		"awaiting format - replace with explicit rank 5": {
			awaitingFormat: true,
			replace:        true,
			rank:           5,
			expNotifyCalls: 1,
			expReplaceRank: func() *ranklist.Rank { r := ranklist.Rank(5); return &r }(),
		},
		"awaiting format - replace with explicit rank 0": {
			awaitingFormat: true,
			replace:        true,
			rank:           0,
			expNotifyCalls: 1,
			expReplaceRank: func() *ranklist.Rank { r := ranklist.Rank(0); return &r }(),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			// Track NotifyStorageReady calls and parameters
			notifyCalls := 0
			var capturedRank *ranklist.Rank

			// Create a mock engine that tracks NotifyStorageReady calls
			mockEngine := &struct {
				MockInstance
				awaitingFormat bool
			}{
				MockInstance: MockInstance{
					cfg: MockInstanceConfig{
						Index: 0,
					},
				},
				awaitingFormat: tc.awaitingFormat,
			}

			// Override the isAwaitingFormat method
			mockIsAwaitingFormat := func() bool {
				return mockEngine.awaitingFormat
			}
			_ = mockIsAwaitingFormat

			// Override NotifyStorageReady to capture calls
			mockNotifyStorageReady := func(rank *ranklist.Rank) {
				notifyCalls++
				capturedRank = rank
			}
			_ = mockNotifyStorageReady

			// Create a custom engine interface with overridden methods
			engine := &testNotifyEngine{
				MockInstance:         mockEngine.MockInstance,
				isAwaitingFormatFn:   mockIsAwaitingFormat,
				notifyStorageReadyFn: mockNotifyStorageReady,
			}

			req := &ctlpb.StorageFormatReq{
				Replace: tc.replace,
				Rank:    tc.rank,
			}

			// Call the function under test
			notifyStorageReady(log, req, engine, tc.skipped)

			// Verify number of NotifyStorageReady calls
			test.AssertEqual(t, tc.expNotifyCalls, notifyCalls,
				"unexpected number of NotifyStorageReady calls")

			if !tc.awaitingFormat {
				if tc.skipped {
					test.AssertTrue(t,
						strings.Contains(buf.String(), fmt.Sprintf("instance %d already formatted", engine.Index())),
						"expected debug log for skipped instance, got: "+buf.String())
				} else {
					test.AssertTrue(t,
						strings.Contains(buf.String(), fmt.Sprintf("instance %d not awaiting format", engine.Index())),
						"expected error log for instance not awaiting format, got: "+buf.String())
				}
			}

			if tc.expNotifyCalls == 0 {
				return
			}

			// Verify the rank parameter passed to NotifyStorageReady
			if tc.expReplaceRank == nil {
				test.AssertTrue(t, capturedRank == nil,
					"expected nil rank for standard join")
			} else {
				test.AssertTrue(t, capturedRank != nil,
					"expected non-nil rank for replace mode")
				test.AssertEqual(t, *tc.expReplaceRank, *capturedRank,
					"rank mismatch in NotifyStorageReady call")
			}
		})
	}
}

// testNotifyEngine is a test helper that allows overriding specific methods
type testNotifyEngine struct {
	MockInstance
	isAwaitingFormatFn   func() bool
	notifyStorageReadyFn func(*ranklist.Rank)
}

func (e *testNotifyEngine) isAwaitingFormat() bool {
	if e.isAwaitingFormatFn != nil {
		return e.isAwaitingFormatFn()
	}
	return e.MockInstance.isAwaitingFormat()
}

func (e *testNotifyEngine) NotifyStorageReady(rank *ranklist.Rank) {
	if e.notifyStorageReadyFn != nil {
		e.notifyStorageReadyFn(rank)
	} else {
		e.MockInstance.NotifyStorageReady(rank)
	}
}

func TestServer_CtlSvc_StorageNvmeRebind(t *testing.T) {
	usrCurrent, _ := user.Current()
	username := usrCurrent.Username

	for name, tc := range map[string]struct {
		req         *ctlpb.NvmeRebindReq
		bmbc        *bdev.MockBackendConfig
		disableHPs  bool
		noSrvCfg    bool
		expErr      error
		expResp     *ctlpb.NvmeRebindResp
		expPrepCall *storage.BdevPrepareRequest
	}{
		"nil request": {
			expErr: errNilReq,
		},
		"missing server config": {
			req: &ctlpb.NvmeRebindReq{
				PciAddr: test.MockPCIAddr(1),
			},
			noSrvCfg: true,
			expErr:   errNoSrvCfg,
		},
		"failure": {
			req: &ctlpb.NvmeRebindReq{
				PciAddr: test.MockPCIAddr(1),
			},
			bmbc: &bdev.MockBackendConfig{
				PrepareErr: errors.New("failure"),
			},
			expPrepCall: &storage.BdevPrepareRequest{
				TargetUser:   username,
				PCIAllowList: test.MockPCIAddr(1),
				// Matches meminfo HugepageTotal stat returned for NUMA-0.
				HugeNodes: "nodes_hp[0]=1024",
			},
			expResp: &ctlpb.NvmeRebindResp{
				State: &ctlpb.ResponseState{
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					Error:  "nvme rebind: failure",
				},
			},
		},
		"hugepages disabled": {
			req: &ctlpb.NvmeRebindReq{
				PciAddr: test.MockPCIAddr(1),
			},
			disableHPs: true,
			bmbc: &bdev.MockBackendConfig{
				PrepareErr: errors.New("failure"),
			},
			expErr: storage.FaultHugepagesDisabled,
		},
		"success": {
			req: &ctlpb.NvmeRebindReq{
				PciAddr: test.MockPCIAddr(1),
			},
			bmbc: &bdev.MockBackendConfig{},
			expPrepCall: &storage.BdevPrepareRequest{
				TargetUser:   username,
				PCIAllowList: test.MockPCIAddr(1),
				HugeNodes:    "nodes_hp[0]=1024",
			},
			expResp: &ctlpb.NvmeRebindResp{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mbb := bdev.NewMockBackend(tc.bmbc)
			mbp := bdev.NewProvider(log, mbb)
			scs := NewMockStorageControlService(log, nil, nil,
				scm.NewMockProvider(log, nil, nil), mbp, nil)
			cs := &ControlService{StorageControlService: *scs}

			if !tc.noSrvCfg {
				cs.srvCfg = config.DefaultServer().
					WithDisableHugepages(tc.disableHPs)
			}

			resp, err := cs.StorageNvmeRebind(test.Context(t), tc.req)

			mbb.RLock()
			if tc.expPrepCall == nil {
				if len(mbb.PrepareCalls) != 0 {
					t.Fatal("unexpected number of prepared calls")
				}
			} else {
				if len(mbb.PrepareCalls) != 1 {
					t.Fatal("unexpected number of prepared calls")
				}
				if diff := cmp.Diff(*tc.expPrepCall, mbb.PrepareCalls[0]); diff != "" {
					t.Fatalf("unexpected prepare calls (-want, +got):\n%s\n", diff)
				}
			}
			mbb.RUnlock()

			test.CmpErr(t, tc.expErr, err)
			if err != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, resp, test.DefaultCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_CtlSvc_StorageNvmeAddDevice(t *testing.T) {
	for name, tc := range map[string]struct {
		req         *ctlpb.NvmeAddDeviceReq
		bmbc        *bdev.MockBackendConfig
		storageCfgs []storage.TierConfigs
		disableHPs  bool
		noSrvCfg    bool
		expErr      error
		expDevList  []string
		expResp     *ctlpb.NvmeAddDeviceResp
	}{
		"nil request": {
			expErr: errNilReq,
		},
		"missing server config": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr: test.MockPCIAddr(1),
			},
			noSrvCfg: true,
			expErr:   errNoSrvCfg,
		},
		"missing engine index 0": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: -1,
			},
			expErr: errors.New("engine with index 0"),
		},
		"missing engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: -1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expErr: errors.New("engine with index 1"),
		},
		"zero bdev configs": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: -1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
				},
			},
			expErr: errors.New("no bdev storage tiers"),
		},
		"hugepages disabled": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: -1,
			},
			disableHPs: true,
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
				},
			},
			expErr: storage.FaultHugepagesDisabled,
		},
		"missing bdev config index 0": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: 0,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expErr: errors.New("storage tier with index 0"),
		},
		"missing bdev config index 2": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: 2,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expErr: errors.New("storage tier with index 2"),
		},
		"success; bdev config index unspecified": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: -1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expResp: &ctlpb.NvmeAddDeviceResp{},
			expDevList: []string{
				test.MockPCIAddr(0), test.MockPCIAddr(1),
			},
		},
		"success; bdev config index specified": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: 1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expResp: &ctlpb.NvmeAddDeviceResp{},
			expDevList: []string{
				test.MockPCIAddr(0), test.MockPCIAddr(1),
			},
		},
		"failure; write config failed": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				StorageTierIndex: -1,
			},
			bmbc: &bdev.MockBackendConfig{
				WriteConfErr: errors.New("failure"),
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expResp: &ctlpb.NvmeAddDeviceResp{
				State: &ctlpb.ResponseState{
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					Error:  "write nvme config for engine 0: failure",
				},
			},
			expDevList: []string{
				test.MockPCIAddr(0), test.MockPCIAddr(1),
			},
		},
		"zero bdev configs; engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: -1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
				},
			},
			expErr: errors.New("no bdev storage tiers"),
		},
		"missing bdev config index 0; engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: 0,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expErr: errors.New("storage tier with index 0"),
		},
		"missing bdev config index 2; engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: 2,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expErr: errors.New("storage tier with index 2"),
		},
		"success; bdev config index specified; engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: 1,
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expResp: &ctlpb.NvmeAddDeviceResp{},
			expDevList: []string{
				test.MockPCIAddr(0), test.MockPCIAddr(1),
			},
		},
		"failure; write config failed; engine index 1": {
			req: &ctlpb.NvmeAddDeviceReq{
				PciAddr:          test.MockPCIAddr(1),
				EngineIndex:      1,
				StorageTierIndex: -1,
			},
			bmbc: &bdev.MockBackendConfig{
				WriteConfErr: errors.New("failure"),
			},
			storageCfgs: []storage.TierConfigs{
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
				{
					storage.NewTierConfig().
						WithStorageClass(storage.ClassDcpm.String()),
					storage.NewTierConfig().
						WithStorageClass(storage.ClassNvme.String()).
						WithBdevDeviceList(test.MockPCIAddr(0)),
				},
			},
			expResp: &ctlpb.NvmeAddDeviceResp{
				State: &ctlpb.ResponseState{
					Status: ctlpb.ResponseStatus_CTL_ERR_NVME,
					Error:  "write nvme config for engine 1: failure",
				},
			},
			expDevList: []string{
				test.MockPCIAddr(0), test.MockPCIAddr(1),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			engineCfgs := []*engine.Config{}
			for idx, tierCfgs := range tc.storageCfgs {
				ec := engine.MockConfig().WithStorage(tierCfgs...)
				ec.Index = uint32(idx)
				engineCfgs = append(engineCfgs, ec)
			}
			serverCfg := config.DefaultServer().WithEngines(engineCfgs...).
				WithDisableHugepages(tc.disableHPs)
			cs := mockControlService(t, log, serverCfg, tc.bmbc, nil, nil)
			if tc.noSrvCfg {
				cs.srvCfg = nil
			}

			resp, err := cs.StorageNvmeAddDevice(test.Context(t), tc.req)
			test.CmpErr(t, tc.expErr, err)
			if err != nil {
				return
			}

			if diff := cmp.Diff(tc.expResp, resp, test.DefaultCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}

			// Verify device list has been updated
			es := cs.harness.Instances()[tc.req.EngineIndex].GetStorage()
			// Assumption made that all test cases have 1 SCM tier and by this point
			// at least one bdev tier
			if tc.req.StorageTierIndex == -1 {
				tc.req.StorageTierIndex = 1
			} else if tc.req.StorageTierIndex == 0 {
				t.Fatal("tier index expected to be > 0")
			}
			gotDevs := es.GetBdevConfigs()[tc.req.StorageTierIndex-1].Bdev.DeviceList.Strings()
			if diff := cmp.Diff(tc.expDevList, gotDevs, test.DefaultCmpOpts()...); diff != "" {
				t.Fatalf("unexpected response (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_CtlSvc_adjustNvmeSize(t *testing.T) {
	const (
		clusterSize     uint64 = 32 * humanize.MiByte
		hugeClusterSize uint64 = humanize.GiByte
		metaSize        uint64 = 64 * humanize.MiByte
		metaWalSize     uint64 = 128 * humanize.MiByte
		rdbSize         uint64 = 256 * humanize.MiByte
		rdbWalSize      uint64 = 512 * humanize.MiByte
	)

	type storageCfg struct {
		targetCount int
		tierCfgs    storage.TierConfigs
	}
	type dataInput struct {
		storageCfgs  []*storageCfg
		scanNvmeResp *ctlpb.ScanNvmeResp
	}
	type expectedOutput struct {
		totalBytes     []uint64
		availableBytes []uint64
		usableBytes    []uint64
		message        string
	}

	newTierCfg := func(pciIdx int32) *storage.TierConfig {
		return storage.NewTierConfig().
			WithStorageClass(storage.ClassNvme.String()).
			WithBdevDeviceList(test.MockPCIAddr(pciIdx))
	}

	newNvmeCtlr := func(nvmeCtlr *ctlpb.NvmeController) *ctlpb.NvmeController {
		for _, smdDev := range nvmeCtlr.SmdDevices {
			smdDev.ClusterSize = clusterSize
			smdDev.MetaSize = metaSize
			smdDev.MetaWalSize = metaWalSize
			smdDev.RdbSize = rdbSize
			smdDev.RdbWalSize = rdbWalSize
		}

		return nvmeCtlr
	}

	for name, tc := range map[string]struct {
		input  dataInput
		output expectedOutput
	}{
		"homogeneous": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 12,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
							newTierCfg(3),
						},
					},
					{
						targetCount: 6,
						tierCfgs: storage.TierConfigs{
							newTierCfg(4),
							newTierCfg(5),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{4, 5, 6, 7},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(3),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme2",
									TgtIds:      []int32{8, 9, 10, 11},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(4),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme3",
									TgtIds:      []int32{0, 1, 2},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        1,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(5),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme4",
									TgtIds:      []int32{3, 4, 5},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        1,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					8 * hugeClusterSize,
					8 * hugeClusterSize,
					18 * hugeClusterSize,
					18 * hugeClusterSize,
				},
			},
		},
		"heterogeneous": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 11,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
							newTierCfg(3),
						},
					},
					{
						targetCount: 5,
						tierCfgs: storage.TierConfigs{
							newTierCfg(4),
							newTierCfg(5),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{4, 5, 6},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(3),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme2",
									TgtIds:      []int32{7, 8, 9, 10},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(4),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme3",
									TgtIds:      []int32{0, 1, 2},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        1,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(5),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme4",
									TgtIds:      []int32{3, 4},
									TotalBytes:  20 * hugeClusterSize,
									AvailBytes:  20 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        1,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
					20 * hugeClusterSize,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					6 * hugeClusterSize,
					8 * hugeClusterSize,
					18 * hugeClusterSize,
					12 * hugeClusterSize,
				},
			},
		},
		"new": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 7,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{0, 1, 2},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNew,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					0,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					0,
				},
				message: "not usable: device state \"NEW\"",
			},
		},
		"evicted": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 7,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{0, 1, 2},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateFaulty,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					0,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					0,
				},
				message: "not usable: device state \"EVICTED\"",
			},
		},
		"missing targets": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 4,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					0,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					0,
				},
				message: "not usable: missing storage info",
			},
		},
		"missing cluster size": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 7,
						tierCfgs: storage.TierConfigs{
							newTierCfg(1),
							newTierCfg(2),
						},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * hugeClusterSize,
									AvailBytes:  10 * hugeClusterSize,
									ClusterSize: hugeClusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
						{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:       "nvme1",
									TgtIds:     []int32{0, 1, 2},
									TotalBytes: 10 * hugeClusterSize,
									AvailBytes: 10 * hugeClusterSize,
									Rank:       0,
									RoleBits:   storage.BdevRoleData,
								},
							},
							DevState: devStateNormal,
						},
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					10 * hugeClusterSize,
					10 * hugeClusterSize,
				},
				availableBytes: []uint64{
					10 * hugeClusterSize,
					0,
				},
				usableBytes: []uint64{
					8 * hugeClusterSize,
					0,
				},
				message: "not usable: missing storage info",
			},
		},
		"multi bdev tier": {
			input: dataInput{
				storageCfgs: []*storageCfg{
					{
						targetCount: 5,
						tierCfgs:    storage.TierConfigs{newTierCfg(1)},
					},
					{
						targetCount: 4,
						tierCfgs:    storage.TierConfigs{newTierCfg(2)},
					},
					{
						targetCount: 6,
						tierCfgs:    storage.TierConfigs{newTierCfg(3)},
					},
					{
						targetCount: 4,
						tierCfgs:    storage.TierConfigs{newTierCfg(4)},
					},
					{
						targetCount: 5,
						tierCfgs:    storage.TierConfigs{newTierCfg(5)},
					},
					{
						targetCount: 6,
						tierCfgs:    storage.TierConfigs{newTierCfg(6)},
					},
				},
				scanNvmeResp: &ctlpb.ScanNvmeResp{
					Ctrlrs: []*ctlpb.NvmeController{
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(1),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme0",
									TgtIds:      []int32{0, 1, 2, 3, 4},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        0,
									RoleBits:    storage.BdevRoleData | storage.BdevRoleMeta,
								},
							},
							DevState: devStateNormal,
						}),
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(2),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme1",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        1,
									RoleBits:    storage.BdevRoleData | storage.BdevRoleWAL,
								},
							},
							DevState: devStateNormal,
						}),
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(3),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme2",
									TgtIds:      []int32{0, 1, 2, 3, 4, 5},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        2,
									RoleBits:    storage.BdevRoleAll,
								},
							},
							DevState: devStateNormal,
						}),
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(4),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme3",
									TgtIds:      []int32{0, 1, 2, 3},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        3,
									RoleBits:    storage.BdevRoleWAL,
								},
							},
							DevState: devStateNormal,
						}),
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(5),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme4",
									TgtIds:      []int32{0, 1, 2, 3, 4},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        4,
									RoleBits:    storage.BdevRoleMeta,
								},
							},
							DevState: devStateNormal,
						}),
						newNvmeCtlr(&ctlpb.NvmeController{
							PciAddr: test.MockPCIAddr(6),
							SmdDevices: []*ctlpb.SmdDevice{
								{
									Uuid:        "nvme5",
									TgtIds:      []int32{0, 1, 2, 3, 4, 5},
									TotalBytes:  10 * humanize.GiByte,
									AvailBytes:  10 * humanize.GiByte,
									ClusterSize: clusterSize,
									Rank:        5,
									RoleBits:    storage.BdevRoleMeta | storage.BdevRoleWAL,
								},
							},
							DevState: devStateNormal,
						}),
					},
				},
			},
			output: expectedOutput{
				totalBytes: []uint64{
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
				},
				availableBytes: []uint64{
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
					320 * clusterSize,
				},
				usableBytes: []uint64{
					// 5tgts * 64mib = 320mib of meta on SSD (10 clusters)
					// 256mib RDB = 8 clusters
					// 320-18 = 302 remaining clusters
					// 302 / 5 = 60 clusters-per-target (rounding diff)
					300 * clusterSize,
					// 4tgts * 128mib = 512mib of wal on SSD (16 clusters)
					// 512mib WAL RDB = 16 clusters
					// 320-32 = 288 remaining clusters
					288 * clusterSize,
					// 6tgts * 64mib = 384mib of meta on SSD (12 clusters)
					// 6tgts * 128mib = 768mib of wal on SSD (24 clusters)
					// 256mib RDB = 8 clusters
					// 512mib WAL RDB = 16 clusters
					// 320-60 = 260 remaining clusters
					// 260 / 6 = 43 clusters-per-target (rounding diff)
					258 * clusterSize,
					0 * humanize.GiByte,
					0 * humanize.GiByte,
					0 * humanize.GiByte,
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			engineCfgs := []*engine.Config{}
			for idx, sc := range tc.input.storageCfgs {
				ec := engine.MockConfig().WithStorage(sc.tierCfgs...)
				ec.TargetCount = sc.targetCount
				ec.Index = uint32(idx)
				engineCfgs = append(engineCfgs, ec)
			}
			serverCfg := config.DefaultServer().WithEngines(engineCfgs...)
			cs := mockControlService(t, log, serverCfg, nil, nil, nil)

			cs.adjustNvmeSize(tc.input.scanNvmeResp)

			for idx, ctlr := range tc.input.scanNvmeResp.GetCtrlrs() {
				dev := ctlr.GetSmdDevices()[0]
				test.AssertEqual(t, tc.output.totalBytes[idx], dev.GetTotalBytes(),
					fmt.Sprintf("Invalid total bytes with ctlr %s (index=%d): want=%d, got=%d",
						ctlr.GetPciAddr(), idx, tc.output.totalBytes[idx], dev.GetTotalBytes()))
				test.AssertEqual(t, tc.output.availableBytes[idx], dev.GetAvailBytes(),
					fmt.Sprintf("Invalid available bytes with ctlr %s (index=%d): want=%d, got=%d",
						ctlr.GetPciAddr(), idx, tc.output.availableBytes[idx], dev.GetAvailBytes()))
				test.AssertEqual(t, tc.output.usableBytes[idx], dev.GetUsableBytes(),
					fmt.Sprintf("Invalid usable bytes with ctlr %s (index=%d), "+
						"want=%d (%d clusters) got=%d (%d clusters)",
						ctlr.GetPciAddr(), idx,
						tc.output.usableBytes[idx], tc.output.usableBytes[idx]/clusterSize,
						dev.GetUsableBytes(), dev.GetUsableBytes()/clusterSize))
			}
			if tc.output.message != "" {
				test.AssertTrue(t,
					strings.Contains(buf.String(), tc.output.message),
					"missing message: "+tc.output.message)
			}
		})
	}
}

func TestServer_getRdbSize(t *testing.T) {
	type expectedOutput struct {
		size    uint64
		message string
		err     error
	}

	for name, tc := range map[string]struct {
		rdbSize string
		output  expectedOutput
	}{
		"simple env var": {
			rdbSize: "DAOS_MD_CAP=1024",
			output: expectedOutput{
				size: 1024 * humanize.MiByte,
			},
		},
		"simple default": {
			output: expectedOutput{
				size:    defaultRdbSize,
				message: "using default RDB file size",
			},
		},
		"invalid mdcap": {
			rdbSize: "DAOS_MD_CAP=foo",
			output: expectedOutput{
				err: errors.New("invalid RDB file size"),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			engineCfg := engine.MockConfig()
			if tc.rdbSize != "" {
				engineCfg.WithEnvVars(tc.rdbSize)
			}
			enginesCfg := []*engine.Config{
				engineCfg,
			}
			serverCfg := config.DefaultServer().WithEngines(enginesCfg...)
			cs := mockControlService(t, log, serverCfg, nil, nil, nil)

			size, err := cs.getRdbSize(engineCfg)

			if err != nil {
				test.AssertTrue(t, tc.output.err != nil,
					fmt.Sprintf("Unexpected error %q", err))
				test.CmpErr(t, tc.output.err, err)
				return
			}

			test.AssertTrue(t, err == nil, "Expected error")
			test.AssertEqual(t, tc.output.size, size, "invalid meta data capacity size")
			if tc.output.message != "" {
				test.AssertTrue(t,
					strings.Contains(buf.String(), tc.output.message),
					"missing message: "+tc.output.message)
			}
		})
	}
}

func TestServer_CtlSvc_adjustScmSize(t *testing.T) {
	// Page size of the memory files of the VOS targets of an engine with the metadata on SSD.
	const mdOnSsdPageSize uint64 = 16 * humanize.MiByte

	type EngineConfig struct {
		mdCap       string
		ctrlMdPath  string
		mountPoints []string
		targetCount int
		memPageSize uint64 // Reported by the engine when it is ready
		notStarted  bool   // The engine is not started, so not ready
	}

	type dataInput struct {
		configs     []*EngineConfig
		response    *ctlpb.ScanScmResp
		noInstances bool
	}

	type expectedOutput struct {
		availableBytes []uint64
		usableBytes    []uint64
		message        string
		err            error
	}

	for name, tc := range map[string]struct {
		input  dataInput
		output expectedOutput
	}{
		"single mountPoint": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mountPoints: []string{"/mnt/daos0"},
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes:    []uint64{uint64(64)*humanize.GiByte - defaultRdbSize - mdDaosScmBytes - mdFsScmBytes},
			},
		},
		"three mountPoints": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						mountPoints: []string{"/mnt/daos0", "/mnt/daos1", "/mnt/daos2"},
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos1",
								AvailBytes: uint64(32) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos2",
								AvailBytes: uint64(128) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{
					uint64(64) * humanize.GiByte,
					uint64(32) * humanize.GiByte,
					uint64(128) * humanize.GiByte,
				},
				usableBytes: []uint64{
					uint64(64)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
					uint64(32)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
					uint64(128)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
				},
			},
		},
		"Missing SCM": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						mountPoints: []string{"/mnt/daos0", "/mnt/daos2"},
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos1",
								AvailBytes: uint64(32) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos2",
								AvailBytes: uint64(128) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{
					uint64(64) * humanize.GiByte,
					uint64(32) * humanize.GiByte,
					uint64(128) * humanize.GiByte,
				},
				usableBytes: []uint64{
					uint64(64)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
					0,
					uint64(128)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
				},
				message: " unknown SCM mount point /mnt/daos1",
			},
		},
		"No more space": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mountPoints: []string{"/mnt/daos0"},
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.KiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.KiByte},
				usableBytes:    []uint64{0},
				message:        "No more usable space in SCM device",
			},
		},
		"Multi bdev Tiers": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/mnt",
						mountPoints: []string{"/mnt", "/opt"},
						targetCount: 1,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/opt",
								AvailBytes: uint64(32) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{
					uint64(64) * humanize.GiByte,
					uint64(32) * humanize.GiByte,
				},
				usableBytes: []uint64{
					uint64(64)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes,
					uint64(32)*humanize.GiByte - 1024*humanize.MiByte,
				},
			},
		},
		// room      = 64 GiB (avail bytes) - 1 GiB (RDB) - 16 MiB (control plane metadata)
		//             - 1 MiB (file system metadata) = 16510720 pages of 4 KiB (memPageSize)
		// left over = 16510720 pages % 3 targets = 1 page
		// usable    = room: a PMem engine is not aligned, the page left over is not removed
		"PMem with 3 targets filling the room": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 3,
						memPageSize: 4 * humanize.KiByte,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes: []uint64{
					uint64(64)*humanize.GiByte - 1024*humanize.MiByte - mdDaosScmBytes - mdFsScmBytes,
				},
			},
		},
		// room       = 64 GiB (avail bytes) - 1 GiB (RDB) = 4032 pages of 16 MiB (mdOnSsdPageSize)
		// per target = 4032 pages / 5 targets = 806 pages
		// left over  = 4032 pages % 5 targets = 2 pages
		// usable     = 806 pages * 5 targets = 4030 pages
		"MD-on-SSD with 5 targets not filling the room": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 5,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes:    []uint64{806 * 5 * mdOnSsdPageSize},
			},
		},
		// room       = 64 GiB (avail bytes) - 1 GiB (RDB) = 4032 pages of 16 MiB (mdOnSsdPageSize)
		// per target = 4032 pages / 3 targets = 1344 pages
		// left over  = 4032 pages % 3 targets = 0 page
		// usable     = 1344 pages * 3 targets = 4032 pages
		"MD-on-SSD with 3 targets filling the room": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 3,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes:    []uint64{4032 * mdOnSsdPageSize},
			},
		},
		// room       = 64 GiB (avail bytes) - 1 GiB (RDB) - 16 MiB (control plane metadata)
		//            = 4031 pages of 16 MiB (mdOnSsdPageSize)
		// per target = 4031 pages / 4 targets = 1007 pages
		// left over  = 4031 pages % 4 targets = 3 pages
		// usable     = 1007 pages * 4 targets = 4028 pages
		"MD-on-SSD not filling the room with 4 targets and the control metadata on the RAM disk": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/mnt",
						mountPoints: []string{"/mnt"},
						targetCount: 4,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes:    []uint64{1007 * 4 * mdOnSsdPageSize},
			},
		},
		// Engine 0:
		// - room       = 64 GiB (avail bytes) - 1 GiB (RDB) = 4032 pages of 16 MiB (mdOnSsdPageSize)
		// - per target = 4032 pages / 5 targets = 806 pages
		// - left over  = 4032 pages % 5 targets = 2 pages
		// - usable     = 806 pages * 5 targets = 4030 pages
		// Engine 1:
		// - room       = 64 GiB (avail bytes) - 1 GiB (RDB) = 1008 pages of 64 MiB (4 * mdOnSsdPageSize)
		// - per target = 1008 pages / 5 targets = 201 pages
		// - left over  = 1008 pages % 5 targets = 3 pages
		// - usable     = 201 pages * 5 targets = 1005 pages
		"MD-on-SSD with two engines of different page sizes not filling the room": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 5,
						memPageSize: mdOnSsdPageSize,
					},
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos1"},
						targetCount: 5,
						memPageSize: 4 * mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos1",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{
					uint64(64) * humanize.GiByte,
					uint64(64) * humanize.GiByte,
				},
				usableBytes: []uint64{
					806 * 5 * mdOnSsdPageSize,
					201 * 5 * 4 * mdOnSsdPageSize,
				},
			},
		},
		"MD-on-SSD engine not ready: no usable size": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 3,
						memPageSize: mdOnSsdPageSize,
						notStarted:  true,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{uint64(64) * humanize.GiByte},
				usableBytes:    []uint64{0},
				message: `Adjusting usable size to 0 Bytes of mount point "/mnt/daos0": ` +
					"engine 0 is not ready",
			},
		},
		// Engine 0 is not ready: the page size it kept from its last run is not used.
		// Engine 1:
		// - room       = 64 GiB (avail bytes) - 1 GiB (RDB) = 4032 pages of 16 MiB (mdOnSsdPageSize)
		// - per target = 4032 pages / 5 targets = 806 pages
		// - usable     = 806 pages * 5 targets = 4030 pages
		"MD-on-SSD with one engine not ready: only the other one is aligned": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 5,
						memPageSize: mdOnSsdPageSize,
						notStarted:  true,
					},
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos1"},
						targetCount: 5,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos1",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				availableBytes: []uint64{
					uint64(64) * humanize.GiByte,
					uint64(64) * humanize.GiByte,
				},
				usableBytes: []uint64{
					0,
					806 * 5 * mdOnSsdPageSize,
				},
				message: `Adjusting usable size to 0 Bytes of mount point "/mnt/daos0": ` +
					"engine 0 is not ready",
			},
		},
		"MD-on-SSD engine which did not report its page size": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 3,
						memPageSize: 0,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				err: errors.New("engine 0 did not report the page size"),
			},
		},
		"MD-on-SSD engine without target": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
			},
			output: expectedOutput{
				err: errors.New("engine 0: invalid target count 0"),
			},
		},
		"MD-on-SSD engine without instance": {
			input: dataInput{
				configs: []*EngineConfig{
					{
						mdCap:       "DAOS_MD_CAP=1024",
						ctrlMdPath:  "/var/daos/control_meta",
						mountPoints: []string{"/mnt/daos0"},
						targetCount: 3,
						memPageSize: mdOnSsdPageSize,
					},
				},
				response: &ctlpb.ScanScmResp{
					Namespaces: []*ctlpb.ScmNamespace{
						{
							Mount: &ctlpb.ScmNamespace_Mount{
								Path:       "/mnt/daos0",
								AvailBytes: uint64(64) * humanize.GiByte,
								Class:      storage.ClassRam.String(),
							},
						},
					},
				},
				noInstances: true,
			},
			output: expectedOutput{
				err: errors.New("no instance of engine 0"),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			var enginesCfg []*engine.Config
			for _, cfg := range tc.input.configs {
				engineCfg := engine.MockConfig()
				engineCfg.WithEnvVars(cfg.mdCap)
				if cfg.targetCount > 0 {
					engineCfg.WithTargetCount(cfg.targetCount)
				}

				var storagesCfg []*storage.TierConfig
				for _, mountPoint := range cfg.mountPoints {
					storageCfg := storage.NewTierConfig()
					storageCfg.WithStorageClass(storage.ClassDcpm.String())
					storageCfg.WithScmMountPoint(mountPoint)
					storagesCfg = append(storagesCfg, storageCfg)
				}

				if cfg.ctrlMdPath != "" {
					engineCfg.WithStorageControlMetadataPath(cfg.ctrlMdPath)

					storageCfg := storage.NewTierConfig()
					storageCfg.WithStorageClass(storage.ClassNvme.String())
					storageCfg.WithBdevDeviceRoles(storage.BdevRoleMeta)
					storagesCfg = append(storagesCfg, storageCfg)
				}

				engineCfg.WithStorage(storagesCfg...)
				enginesCfg = append(enginesCfg, engineCfg)
			}
			serverCfg := config.DefaultServer().WithEngines(enginesCfg...)
			notStarted := make([]bool, len(tc.input.configs))
			for idx, cfg := range tc.input.configs {
				notStarted[idx] = cfg.notStarted
			}
			cs := mockControlService(t, log, serverCfg, nil, nil, nil, notStarted...)

			if tc.input.noInstances {
				cs.harness.instances = nil
			}
			for idx, ei := range cs.harness.Instances() {
				ei.(*EngineInstance).setMemPageSize(tc.input.configs[idx].memPageSize)
			}

			err := cs.adjustScmSize(tc.input.response)
			test.CmpErr(t, tc.output.err, err)
			if tc.output.err != nil {
				return
			}

			for index, namespace := range tc.input.response.Namespaces {
				test.AssertEqual(t, tc.output.availableBytes[index], namespace.GetMount().GetAvailBytes(),
					fmt.Sprintf("Invalid SCM available bytes: nsp=%s, want=%s (%d bytes), got=%s (%d bytes)",
						namespace.GetMount().GetPath(),
						humanize.IBytes(tc.output.availableBytes[index]), tc.output.availableBytes[index],
						humanize.IBytes(namespace.GetMount().GetAvailBytes()), namespace.GetMount().GetAvailBytes()))
				test.AssertEqual(t, tc.output.usableBytes[index], namespace.GetMount().GetUsableBytes(),
					fmt.Sprintf("Invalid SCM usable bytes: nsp=%s, want=%s (%d bytes), got=%s (%d bytes)",
						namespace.GetMount().GetPath(),
						humanize.IBytes(tc.output.usableBytes[index]), tc.output.usableBytes[index],
						humanize.IBytes(namespace.GetMount().GetUsableBytes()), namespace.GetMount().GetUsableBytes()))
			}
			if tc.output.message != "" {
				test.AssertTrue(t,
					strings.Contains(buf.String(), tc.output.message),
					"missing message: "+tc.output.message)
			}
		})
	}
}

func TestServer_CtlSvc_getEngineCfgFromScmNsp(t *testing.T) {
	type dataInput struct {
		tierCfgs storage.TierConfigs
		scmNsp   *ctl.ScmNamespace
	}
	type expectedOutput struct {
		res bool
		msg string
	}

	newTierCfgs := func(tierCfgsSize int32) storage.TierConfigs {
		tierCfgs := make(storage.TierConfigs, tierCfgsSize)
		for idx := range tierCfgs {
			tierCfgs[idx] = storage.NewTierConfig().
				WithStorageClass(storage.ClassDcpm.String()).
				WithScmMountPoint(fmt.Sprintf("/mnt/daos%d", idx))
		}

		return tierCfgs
	}

	for name, tc := range map[string]struct {
		input  dataInput
		output expectedOutput
	}{
		"find SCM Nsp": {
			input: dataInput{
				tierCfgs: newTierCfgs(5),
				scmNsp: &ctl.ScmNamespace{
					Mount: &ctl.ScmNamespace_Mount{
						Path: "/mnt/daos3",
					},
				},
			},
			output: expectedOutput{res: true},
		},
		"not find SCM Nsp": {
			input: dataInput{
				tierCfgs: newTierCfgs(5),
				scmNsp: &ctl.ScmNamespace{
					Mount: &ctl.ScmNamespace_Mount{
						Path: "/mnt/daos666",
					},
				},
			},
			output: expectedOutput{
				res: false,
				msg: "unknown SCM mount point"},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			engineCfg := engine.MockConfig().WithStorage(tc.input.tierCfgs...)
			serverCfg := config.DefaultServer().WithEngines(engineCfg)
			cs := mockControlService(t, log, serverCfg, nil, nil, nil)

			ec, err := cs.getEngineCfgFromScmNsp(tc.input.scmNsp)

			if tc.output.res {
				test.AssertEqual(t, engineCfg, ec,
					fmt.Sprintf("Invalid engine config: want=%v got=%v", engineCfg, ec))
				return
			}

			test.AssertEqual(t, (*engine.Config)(nil), ec,
				fmt.Sprintf("Invalid engine config: wait nil"))
			test.AssertTrue(t,
				strings.Contains(err.Error(), tc.output.msg),
				fmt.Sprintf("missing message: %q", tc.output.msg))
		})
	}
}

// TestStorageFormat_isAwaitingFormat_GuardsNotifyStorageReady verifies that the
// isAwaitingFormat() check in StorageFormat() prevents NotifyStorageReady() from
// being called on engines that are not awaiting format.
func TestStorageFormat_isAwaitingFormat_GuardsNotifyStorageReady(t *testing.T) {
	// Calls are synchronous; only quietWait should elapse in passing runs.
	const (
		formatTimeout = 20 * time.Second
		notifyTimeout = 5 * time.Second
		quietWait     = 500 * time.Millisecond
	)

	for name, tc := range map[string]struct {
		engine0AwaitingFormat bool
		engine1AwaitingFormat bool
		expNotifyCalls        int
		replace               bool
	}{
		"both awaiting format - both notified": {
			engine0AwaitingFormat: true,
			engine1AwaitingFormat: true,
			expNotifyCalls:        2,
			replace:               true,
		},
		"engine 0 not awaiting - only engine 1 notified": {
			engine0AwaitingFormat: false,
			engine1AwaitingFormat: true,
			expNotifyCalls:        1,
			replace:               true,
		},
		"engine 1 not awaiting - only engine 0 notified": {
			engine0AwaitingFormat: true,
			engine1AwaitingFormat: false,
			expNotifyCalls:        1,
			replace:               true,
		},
		"neither awaiting - none notified": {
			engine0AwaitingFormat: false,
			engine1AwaitingFormat: false,
			expNotifyCalls:        0,
			replace:               true,
		},
		"standard format - both awaiting": {
			engine0AwaitingFormat: true,
			engine1AwaitingFormat: true,
			expNotifyCalls:        2,
			replace:               false,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			notifyChan := make(chan int, 2)
			var notifyMu sync.Mutex
			notifyCallCount := 0

			engines := []*mockEngineWithNotify{
				newMockEngineWithNotify(0, tc.engine0AwaitingFormat, notifyChan, &notifyMu, &notifyCallCount),
				newMockEngineWithNotify(1, tc.engine1AwaitingFormat, notifyChan, &notifyMu, &notifyCallCount),
			}

			cfg := config.DefaultServer()
			for i := 0; i < 2; i++ {
				engineCfg := engine.MockConfig().
					WithStorage(
						storage.NewTierConfig().
							WithStorageClass("dcpm").
							WithScmMountPoint(fmt.Sprintf("/mnt/daos%d", i)).
							WithScmDeviceList(fmt.Sprintf("/dev/pmem%d", i)),
						storage.NewTierConfig().
							WithStorageClass("nvme").
							WithBdevDeviceList(test.MockPCIAddr(int32(i))),
					)
				cfg.Engines = append(cfg.Engines, engineCfg)
			}

			cs := &ControlService{
				StorageControlService: StorageControlService{
					log: log,
				},
				harness: &EngineHarness{
					log:       log,
					instances: []Engine{engines[0], engines[1]},
				},
				events: nil,
				srvCfg: cfg,
			}

			req := &ctlpb.StorageFormatReq{
				Reformat: false,
				Replace:  tc.replace,
			}

			ctx, cancel := context.WithTimeout(test.Context(t), formatTimeout)
			defer cancel()

			_, err := cs.StorageFormat(ctx, req)

			// StorageFormat should succeed with proper mocks
			if err != nil {
				t.Fatalf("unexpected error from StorageFormat: %v", err)
			}

			timeout := time.After(notifyTimeout)
			receivedCalls := 0

			for receivedCalls < tc.expNotifyCalls {
				select {
				case engineIdx := <-notifyChan:
					receivedCalls++
					t.Logf("received NotifyStorageReady call for engine %d (call %d/%d)",
						engineIdx, receivedCalls, tc.expNotifyCalls)
				case <-timeout:
					t.Fatalf("timeout waiting for NotifyStorageReady calls: got %d, expected %d",
						receivedCalls, tc.expNotifyCalls)
				}
			}

			select {
			case engineIdx := <-notifyChan:
				t.Fatalf("unexpected NotifyStorageReady call for engine %d (expected %d calls total)",
					engineIdx, tc.expNotifyCalls)
			case <-time.After(quietWait):
			}

			notifyMu.Lock()
			actualCalls := notifyCallCount
			notifyMu.Unlock()

			test.AssertEqual(t, tc.expNotifyCalls, actualCalls,
				"NotifyStorageReady call count mismatch")

			t.Logf("✓ Verified: %d NotifyStorageReady calls (engine0 awaiting=%v, engine1 awaiting=%v)",
				actualCalls, tc.engine0AwaitingFormat, tc.engine1AwaitingFormat)
		})
	}
}

type mockEngineWithNotify struct {
	MockInstance
	idx             uint32
	awaitingFormat  bool
	notifyChan      chan int
	notifyMu        *sync.Mutex
	notifyCallCount *int
}

func newMockEngineWithNotify(idx int, awaitingFormat bool, notifyChan chan int, notifyMu *sync.Mutex, notifyCallCount *int) *mockEngineWithNotify {
	m := &mockEngineWithNotify{
		MockInstance:    *NewMockInstance(nil),
		idx:             uint32(idx),
		awaitingFormat:  awaitingFormat,
		notifyChan:      notifyChan,
		notifyMu:        notifyMu,
		notifyCallCount: notifyCallCount,
	}
	m.cfg.Index = uint32(idx)
	return m
}

func (m *mockEngineWithNotify) Index() uint32 {
	return m.idx
}

func (m *mockEngineWithNotify) isAwaitingFormat() bool {
	return m.awaitingFormat
}

func (m *mockEngineWithNotify) NotifyStorageReady(_ *ranklist.Rank) {
	m.notifyMu.Lock()
	*m.notifyCallCount++
	m.notifyMu.Unlock()

	select {
	case m.notifyChan <- int(m.idx):
	default:
	}
}

func (m *mockEngineWithNotify) StorageFormatSCM(_ context.Context, _ bool) *ctlpb.ScmMountResult {
	if m.awaitingFormat {
		return &ctlpb.ScmMountResult{
			Instanceidx: m.idx,
			Mntpoint:    fmt.Sprintf("/mnt/daos%d", m.idx),
			State:       &ctlpb.ResponseState{Status: ctlpb.ResponseStatus_CTL_SUCCESS},
		}
	}

	return &ctlpb.ScmMountResult{
		Instanceidx: m.idx,
		Mntpoint:    fmt.Sprintf("/mnt/daos%d", m.idx),
		State: &ctlpb.ResponseState{
			Status: ctlpb.ResponseStatus_CTL_SUCCESS,
			Info:   "SCM is already formatted",
		},
	}
}

func (m *mockEngineWithNotify) GetStorage() *storage.Provider {
	// Create a minimal mock provider with necessary components
	cfg := engine.MockConfig().WithStorage(
		storage.NewTierConfig().
			WithStorageClass("dcpm").
			WithScmMountPoint(fmt.Sprintf("/mnt/daos%d", m.idx)).
			WithScmDeviceList(fmt.Sprintf("/dev/pmem%d", m.idx)),
	)

	// Create logger for mock sys provider
	log := logging.NewCommandLineLogger()

	// Create minimal mock sys and SCM providers needed for formatMetadata
	sysProv := system.NewMockSysProvider(log, nil)
	mounter := mount.NewProvider(log, sysProv)
	scmProv := scm.NewProvider(&scm.ProviderConfig{
		Log:     log,
		Sys:     sysProv,
		Mounter: mounter,
	})

	// Return minimal mock provider
	return storage.MockProvider(log, int(m.idx), &cfg.Storage, sysProv, scmProv, nil, nil)
}

func (m *mockEngineWithNotify) newCret(addr string, err error) *ctlpb.NvmeControllerResult {
	return &ctlpb.NvmeControllerResult{
		PciAddr: addr,
		State:   &ctlpb.ResponseState{},
	}
}
