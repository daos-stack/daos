//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"io"

	"github.com/daos-stack/daos/src/control/logging"
)

// defaultLogger is used to provide a valid logger when none has
// been supplied.
var defaultLogger logging.Logger = logging.NewCombinedLogger("", io.Discard)

type (
	// debugLogger defines a debug-only logging interface.
	debugLogger interface {
		Debug(string)
		Debugf(string, ...interface{})
	}
)
