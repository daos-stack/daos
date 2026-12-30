//
// (C) Copyright 2021-2023 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
// (C) Copyright 2025 Google LLC
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package storage

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/lib/hardware"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/provider/system"
)

var mockScmTier = NewTierConfig().WithStorageClass(ClassDcpm.String()).
	WithScmMountPoint("/mnt/daos0").
	WithScmDeviceList("/dev/pmem0")

// defBdevCmpOpts returns a default set of cmp option suitable for this package
func defBdevCmpOpts() []cmp.Option {
	return []cmp.Option{
		// ignore these fields on most tests, as they are intentionally not stable
		cmpopts.IgnoreFields(NvmeController{}, "HealthStats", "Serial"),
		cmp.AllowUnexported(hardware.PCIAddressSet{}),
		cmp.AllowUnexported(BdevDeviceList{}),
	}
}

func Test_BdevWriteRequestFromConfig(t *testing.T) {
	hostname, err := os.Hostname()
	if err != nil {
		t.Fatal(err)
	}

	for name, tc := range map[string]struct {
		cfg        *Config
		vmdEnabled bool
		expReq     *BdevWriteConfigRequest
		expErr     error
	}{
		"nil config": {
			expErr: errors.New("nil config"),
		},
		"no bdev configs": {
			cfg: &Config{
				Tiers:         TierConfigs{mockScmTier},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID:       os.Geteuid(),
				OwnerGID:       os.Getegid(),
				TierProps:      []BdevTierProperties{},
				Hostname:       hostname,
				HotplugEnabled: true,
			},
		},
		"hotplug disabled": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevBusidRange("0x00-0x7f"),
				},
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname: hostname,
			},
		},
		"legacy busid_range specified": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevBusidRange("0x70-0x7f"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:70-7f"),
				},
			},
		},
		"hotplug_range specified": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevHotplugRange("01:70-7f"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("01:70-7f"),
				},
			},
		},
		"range unspecified; auto-derived from bdev_list, single domain, non-contiguous": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevDeviceList("0000:80:00.0", "0000:8f:00.0"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{
						Class:      ClassNvme,
						DeviceList: MustNewBdevDeviceList("0000:80:00.0", "0000:8f:00.0"),
					},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:80"),
					MustNewBdevHotplugRange("00:8f"),
				},
			},
		},
		"range unspecified; auto-derived from bdev_list, single domain, contiguous": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevDeviceList("0000:80:00.0", "0000:81:00.0"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{
						Class:      ClassNvme,
						DeviceList: MustNewBdevDeviceList("0000:80:00.0", "0000:81:00.0"),
					},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:80-81"),
				},
			},
		},
		"range unspecified; auto-derived from bdev_list, multiple domains": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevDeviceList("0000:80:00.0", "0001:80:00.0"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{
						Class:      ClassNvme,
						DeviceList: MustNewBdevDeviceList("0000:80:00.0", "0001:80:00.0"),
					},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:80"),
					MustNewBdevHotplugRange("01:80"),
				},
			},
		},
		"range unspecified; empty bdev_list": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()),
				},
				EnableHotplug: true,
			},
			expErr: errors.New("empty bdev_list"),
		},
		"range unspecified; auto-derived across multiple bdev tiers": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevDeviceList("0000:e3:00.0"),
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevDeviceList("0000:e5:00.0", "0000:e6:00.0",
							"0000:e7:00.0"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{
						Class:      ClassNvme,
						DeviceList: MustNewBdevDeviceList("0000:e3:00.0"),
					},
					{
						Class: ClassNvme,
						DeviceList: MustNewBdevDeviceList("0000:e5:00.0",
							"0000:e6:00.0", "0000:e7:00.0"),
					},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:e3"),
					MustNewBdevHotplugRange("00:e5-e7"),
				},
			},
		},
		"range specified; vmd enabled": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevBusidRange("0x70-0x7f"),
				},
				EnableHotplug: true,
			},
			vmdEnabled: true,
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				VMDEnabled:     true,
				HotplugRanges:  nil,
			},
		},
		"range unspecified; emulated nvme only (no pci addresses to derive from)": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassFile.String()).
						WithBdevDeviceList("/tmp/daos-bdev0"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassFile, DeviceList: MustNewBdevDeviceList("/tmp/daos-bdev0")},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges:  nil,
			},
		},
		"range specified on more than one bdev tier": {
			// Config-time validation (TierConfigs.Validate()) rejects this; here
			// setHotplugRanges() picks the first bdev tier's manual range.
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevHotplugRange("00:70-7f"),
					NewTierConfig().WithStorageClass(ClassNvme.String()).
						WithBdevHotplugRange("01:70-7f"),
				},
				EnableHotplug: true,
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
					{Class: ClassNvme},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				HotplugRanges: BdevHotplugRanges{
					MustNewBdevHotplugRange("00:70-7f"),
				},
			},
		},
		"range unspecified; vmd enabled": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()),
				},
				EnableHotplug: true,
			},
			vmdEnabled: true,
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname:       hostname,
				HotplugEnabled: true,
				VMDEnabled:     true,
				HotplugRanges:  nil,
			},
		},
		"accel properties; spdk": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()),
				},
				AccelProps: AccelProps{
					Engine:  AccelEngineSPDK,
					Options: AccelOptCRCFlag | AccelOptMoveFlag,
				},
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname: hostname,
				AccelProps: AccelProps{
					Engine:  AccelEngineSPDK,
					Options: AccelOptCRCFlag | AccelOptMoveFlag,
				},
			},
		},
		"spdk rpc server enabled": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()),
				},
				SpdkRpcSrvProps: SpdkRpcServer{
					Enable:   true,
					SockAddr: "/tmp/spdk.sock",
				},
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname: hostname,
				SpdkRpcSrvProps: SpdkRpcServer{
					Enable:   true,
					SockAddr: "/tmp/spdk.sock",
				},
			},
		},
		"auto faulty criteria applied": {
			cfg: &Config{
				Tiers: TierConfigs{
					mockScmTier,
					NewTierConfig().WithStorageClass(ClassNvme.String()),
				},
				AutoFaultyProps: BdevAutoFaulty{
					Enable:      true,
					MaxIoErrs:   10000,
					MaxCsumErrs: 20000,
				},
			},
			expReq: &BdevWriteConfigRequest{
				OwnerUID: os.Geteuid(),
				OwnerGID: os.Getegid(),
				TierProps: []BdevTierProperties{
					{Class: ClassNvme},
				},
				Hostname: hostname,
				AutoFaultyProps: BdevAutoFaulty{
					Enable:      true,
					MaxIoErrs:   10000,
					MaxCsumErrs: 20000,
				},
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			gotReq, gotErr := BdevWriteConfigRequestFromConfig(log, tc.cfg, tc.vmdEnabled)
			test.CmpErr(t, tc.expErr, gotErr)
			if gotErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expReq, gotReq, defBdevCmpOpts()...); diff != "" {
				t.Fatalf("\nunexpected generated request (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestStorage_ProviderUpgradeBdevConfig(t *testing.T) {
	for name, tc := range map[string]struct {
		cfg      *Config
		ctrlrs   NvmeControllers
		bdevProv *mockBdevProvider
		expCalls map[string]int
		expErr   error
	}{
		"one bdev: read fails, write fails": {
			cfg: &Config{
				Tiers: TierConfigs{
					NewTierConfig().WithStorageClass(ClassNvme.String()).WithBdevDeviceList("/dev/loop0"),
				},
			},
			ctrlrs: MockNvmeControllers(1),
			bdevProv: &mockBdevProvider{
				ReadConfigErr:  FaultInvalidSPDKConfig(errors.New("whoops")),
				WriteConfigErr: errors.New("write config failed"),
			},
			expErr: errors.New("write config failed"),
		},
		"one bdev: read fails for something other than invalid spdk config": {
			cfg: &Config{
				Tiers: TierConfigs{
					NewTierConfig().WithStorageClass(ClassNvme.String()).WithBdevDeviceList("/dev/loop0"),
				},
			},
			ctrlrs: MockNvmeControllers(1),
			bdevProv: &mockBdevProvider{
				ReadConfigErr:  errors.New("read config failed"),
				WriteConfigErr: errors.New("write config failed"),
			},
			expErr: errors.New("read config failed"),
		},
		"one bdev: read fails, successful write": {
			cfg: &Config{
				Tiers: TierConfigs{
					NewTierConfig().WithStorageClass(ClassNvme.String()).WithBdevDeviceList("/dev/loop0"),
				},
			},
			ctrlrs: MockNvmeControllers(1),
			bdevProv: &mockBdevProvider{
				ReadConfigErr: FaultInvalidSPDKConfig(errors.New("whoops")),
			},
			expCalls: map[string]int{
				"ReadConfig":  1,
				"WriteConfig": 1,
			},
		},
		"one bdev: no update needed": {
			cfg: &Config{
				Tiers: TierConfigs{
					NewTierConfig().WithStorageClass(ClassNvme.String()).WithBdevDeviceList("/dev/loop0"),
				},
			},
			ctrlrs:   MockNvmeControllers(1),
			bdevProv: &mockBdevProvider{},
			expCalls: map[string]int{
				"ReadConfig": 1,
			},
		},
		"no bdevs: success": {
			cfg: &Config{
				Tiers: TierConfigs{},
			},
			ctrlrs:   NvmeControllers{},
			bdevProv: &mockBdevProvider{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t, test.Context(t))

			p := NewProvider(logging.FromContext(ctx), 0, tc.cfg, nil, nil, tc.bdevProv, nil)
			gotErr := p.UpgradeBdevConfig(ctx, tc.ctrlrs)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			if diff := cmp.Diff(tc.expCalls, tc.bdevProv.callCounts); diff != "" {
				t.Fatalf("\nunexpected calls (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestStorage_FormatControlMetadata(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv      bool
		cfg          *Config
		metadataProv MetadataProvider
		expErr       error
	}{
		"nil": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no control metadata cfg": {
			cfg:          &Config{},
			metadataProv: &MockMetadataProvider{FormatErr: errors.New("format was called!")},
		},
		"format failed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "something",
				},
			},
			metadataProv: &MockMetadataProvider{FormatErr: errors.New("mock format")},
			expErr:       errors.New("mock format"),
		},
		"success": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "something",
				},
			},
			metadataProv: &MockMetadataProvider{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, 0, tc.cfg, nil, nil, nil, tc.metadataProv)
			}

			err := p.FormatControlMetadata([]uint{0, 1})

			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestStorage_ControlMetadataNeedsFormat(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv      bool
		cfg          *Config
		metadataProv MetadataProvider
		expResult    bool
		expErr       error
	}{
		"nil": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no control metadata cfg": {
			cfg:          &Config{},
			metadataProv: &MockMetadataProvider{NeedsFormatErr: errors.New("NeedsFormat was called")},
		},
		"NeedsFormat failed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "something",
				},
			},
			metadataProv: &MockMetadataProvider{NeedsFormatErr: errors.New("mock NeedsFormat")},
			expErr:       errors.New("mock NeedsFormat"),
		},
		"format not needed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "something",
				},
			},
			metadataProv: &MockMetadataProvider{},
		},
		"format needed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "something",
				},
			},
			metadataProv: &MockMetadataProvider{
				NeedsFormatRes: true,
			},
			expResult: true,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, 0, tc.cfg, nil, nil, nil, tc.metadataProv)
			}

			result, err := p.ControlMetadataNeedsFormat()

			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expResult, result, "")
		})
	}
}

func TestStorage_ControlMetadataEngineNeedsFormat(t *testing.T) {
	for name, tc := range map[string]struct {
		eIdx         int
		noPath       bool
		noParentDir  bool
		noEngineDir  bool
		noSuperblock bool
		nilProv      bool
		expResult    bool
		expErr       error
	}{
		"nil": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no control metadata cfg": {
			noPath:    true,
			expResult: false, // metadata on SCM, not separate device
		},
		"no control metadata directory": {
			noParentDir: true,
			expResult:   true,
		},
		"no control metadata engine directory": {
			noEngineDir:  true,
			noSuperblock: true,
			expResult:    true,
		},
		"engine directory exists; no superblock": {
			noSuperblock: true,
			expResult:    true,
		},
		"engine directory exists": {},
		"engine 1 directory exists": {
			eIdx: 1,
		},
		"engine 2 directory exists": {
			eIdx: 2,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			testDir := t.TempDir()
			if tc.noParentDir {
				os.RemoveAll(testDir)
			} else {
				engineDir := filepath.Join(testDir, "daos_control", fmt.Sprintf("engine%d", tc.eIdx))
				if !tc.noEngineDir {
					if err := os.MkdirAll(engineDir, 0755); err != nil {
						t.Fatal(err)
					}
					if !tc.noSuperblock {
						t.Logf("writing %s", engineDir)
						if _, err := os.Create(filepath.Join(engineDir, "superblock")); err != nil {
							t.Fatal(err)
						}
					}
				}
			}

			cfg := &Config{}
			if !tc.noPath {
				cfg.ControlMetadata = ControlMetadata{
					Path: testDir,
				}
			}

			// The storage package SystemProvider exposes ReadFile but not Stat
			var p *Provider
			if !tc.nilProv {
				msc := &system.MockSysConfig{
					RealReadFile: true,
				}
				sp := system.NewMockSysProvider(log, msc)
				p = NewProvider(log, 0, cfg, sp, nil, nil, nil)
				p.engineIndex = tc.eIdx
			}

			result, err := p.ControlMetadataEngineNeedsFormat()

			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expResult, result, "")
		})
	}
}

func TestStorage_MountControlMetadata(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv      bool
		cfg          *Config
		metadataProv MetadataProvider
		scmProv      ScmProvider
		expErr       error
	}{
		"nil": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no control metadata cfg": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							MountPoint: "/scm",
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			metadataProv: &MockMetadataProvider{MountErr: errors.New("metadata mount was called!")},
			scmProv:      &MockScmProvider{MountErr: errors.New("scm mount was called!")},
			expErr:       errors.New("scm mount was called!"), // verify that we called into SCM provider
		},
		"mount failed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "something",
					DevicePath: "somethingelse",
				},
			},
			metadataProv: &MockMetadataProvider{MountErr: errors.New("mock mount")},
			expErr:       errors.New("mock mount"),
		},
		"success": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "something",
					DevicePath: "somethingelse",
				},
			},
			metadataProv: &MockMetadataProvider{},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, 0, tc.cfg, nil, tc.scmProv, nil, tc.metadataProv)
			}

			err := p.MountControlMetadata()

			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestStorage_ControlMetadataIsMounted(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv    bool
		cfg        *Config
		sysProvCfg *system.MockSysConfig
		expResult  bool
		expErr     error
		expInput   []string
	}{
		"nil provider": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no control metadata cfg": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							MountPoint: "/scm",
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			expInput: []string{"/scm"},
		},
		"IsMounted failed": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "/something",
					DevicePath: "/dev/somethingelse",
				},
			},
			sysProvCfg: &system.MockSysConfig{
				IsMountedErr: errors.New("mock IsMounted"),
			},
			expErr:   errors.New("mock IsMounted"),
			expInput: []string{"/something"},
		},
		"mounted": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "/something",
					DevicePath: "/dev/somethingelse",
				},
			},
			sysProvCfg: &system.MockSysConfig{
				IsMountedBool: true,
			},
			expResult: true,
			expInput:  []string{"/something"},
		},
		"not mounted": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "/something",
					DevicePath: "/dev/somethingelse",
				},
			},
			sysProvCfg: &system.MockSysConfig{},
			expResult:  false,
			expInput:   []string{"/something"},
		},
		"no device": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path: "/something",
				},
			},
			sysProvCfg: &system.MockSysConfig{ // No need to check IsMounted in this case
				IsMountedErr: errors.New("IsMounted was called!"),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			sysProv := system.NewMockSysProvider(log, tc.sysProvCfg)
			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, 0, tc.cfg, sysProv, nil, nil, nil)
			}

			result, err := p.ControlMetadataIsMounted()

			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, tc.expResult, result, "")

			test.AssertEqual(t, tc.expInput, sysProv.IsMountedInputs, "")
		})
	}
}

func TestStorage_ControlMetadataPath(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv   bool
		cfg       *Config
		expResult string
	}{
		"nil": {
			nilProv:   true,
			expResult: defaultMetadataPath,
		},
		"control metadata path": {
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "/metadata",
					DevicePath: "/dev/dev0",
				},
			},
			expResult: "/metadata/daos_control",
		},
		"no control metadata uses scm": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							MountPoint: "/scm",
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			expResult: "/scm",
		},
		"no scm mountpoint": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			expResult: defaultMetadataPath,
		},
		"no scm tier": {
			cfg: &Config{
				Tiers: TierConfigs{},
			},
			expResult: defaultMetadataPath,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, 0, tc.cfg, nil, nil, nil, nil)
			}

			test.AssertEqual(t, tc.expResult, p.ControlMetadataPath(), "")
		})
	}
}

func TestStorage_ControlMetadataEnginePath(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv   bool
		engineIdx uint
		cfg       *Config
		expResult string
	}{
		"nil": {
			nilProv:   true,
			expResult: defaultMetadataPath,
		},
		"control metadata path": {
			engineIdx: 2,
			cfg: &Config{
				ControlMetadata: ControlMetadata{
					Path:       "/metadata",
					DevicePath: "/dev/dev0",
				},
			},
			expResult: "/metadata/daos_control/engine2",
		},
		"no control metadata uses scm": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							MountPoint: "/scm",
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			expResult: "/scm",
		},
		"no scm mountpoint": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: "dcpm",
						Scm: ScmConfig{
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			expResult: defaultMetadataPath,
		},
		"no scm tier": {
			cfg: &Config{
				Tiers: TierConfigs{},
			},
			expResult: defaultMetadataPath,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				p = NewProvider(log, int(tc.engineIdx), tc.cfg, nil, nil, nil, nil)
			}

			if tc.cfg != nil {
				tc.cfg.EngineIdx = tc.engineIdx
			}

			test.AssertEqual(t, tc.expResult, p.ControlMetadataEnginePath(), "")
		})
	}
}

func TestStorage_UnmountTmpfs(t *testing.T) {
	for name, tc := range map[string]struct {
		nilProv bool
		cfg     *Config
		scmProv *MockScmProvider
		expErr  error
	}{
		"nil provider": {
			nilProv: true,
			expErr:  errors.New("nil"),
		},
		"no scm config": {
			cfg:    &Config{},
			expErr: errors.New("expected exactly 1 SCM tier"),
		},
		"RAM class success": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: ClassRam,
						Scm: ScmConfig{
							MountPoint: "/mnt/daos0",
						},
					},
				},
			},
			scmProv: &MockScmProvider{
				UnmountRes: &MountResponse{
					Target:  "/mnt/daos0",
					Mounted: false,
				},
			},
		},
		"RAM class failure": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: ClassRam,
						Scm: ScmConfig{
							MountPoint: "/mnt/daos0",
						},
					},
				},
			},
			scmProv: &MockScmProvider{
				UnmountErr: errors.New("unmount fail"),
			},
			expErr: errors.New("unmount fail"),
		},
		"DCPM class skips failure": {
			cfg: &Config{
				Tiers: TierConfigs{
					{
						Class: ClassDcpm,
						Scm: ScmConfig{
							MountPoint: "/mnt/daos0",
							DeviceList: []string{"/dev/pmem0"},
						},
					},
				},
			},
			scmProv: &MockScmProvider{
				UnmountErr: errors.New("unmount fail"),
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(name)
			defer test.ShowBufferOnFailure(t, buf)

			var p *Provider
			if !tc.nilProv {
				if tc.scmProv == nil {
					tc.scmProv = &MockScmProvider{}
				}
				p = NewProvider(log, 0, tc.cfg, nil, tc.scmProv, nil, nil)
			}

			err := p.UnmountTmpfs()

			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestStorage_BdevFormatRequestFromConfig_NumaNode(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	cfg := &Config{Tiers: TierConfigs{NewTierConfig().WithStorageClass(ClassNvme.String())}}
	cfg.SetNUMAAffinity(1)

	req, err := BdevFormatRequestFromConfig(log, cfg.Tiers[0])
	if err != nil {
		t.Fatal(err)
	}
	test.AssertEqual(t, uint(1), req.NumaNode, "engine's NUMA node not in format request")
}
