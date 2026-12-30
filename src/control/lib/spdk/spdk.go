//
// (C) Copyright 2018-2022 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

// Package spdk provides Go bindings for SPDK
package spdk

import (
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/lib/hardware"
	"github.com/daos-stack/daos/src/control/logging"
)

// Env is the interface that provides SPDK environment management.
type Env interface {
	InitSPDKEnv(logging.Logger, *EnvOptions) error
	FiniSPDKEnv(logging.Logger, *EnvOptions)
}

// EnvImpl is a an implementation of the Env interface.
type EnvImpl struct{}

// NewEnvImpl is a constructor for the EnvImpl implementation of the Env interface.
func NewEnvImpl() *EnvImpl {
	return &EnvImpl{}
}

// EnvOptions describe parameters to be used when initializing a processes
// SPDK environment.
type EnvOptions struct {
	PCIAllowList *hardware.PCIAddressSet // restrict SPDK device access
	EnableVMD    bool                    // flag if VMD functionality should be enabled
	// NumaNode is the engine's NUMA node, or the first one with free hugepages if it has none.
	// 0 is node 0 or not set: both look at node 0 first.
	NumaNode uint
}

func (eo *EnvOptions) sanitizeAllowList() error {
	if eo == nil {
		return errors.New("nil EnvOptions")
	}
	if eo.PCIAllowList == nil {
		return errors.New("nil EnvOptions.PCIAllowList")
	}

	// DPDK will not accept VMD backing device addresses so convert to VMD addresses
	newSet, err := eo.PCIAllowList.BackingToVMDAddresses()
	if err != nil {
		return err
	}
	eo.PCIAllowList = newSet

	return nil
}
