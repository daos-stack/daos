//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package cmdutil

import (
	"testing"
	"time"

	"github.com/daos-stack/daos/src/control/common/test"
)

func TestCmdutil_CertExpiryWarning(t *testing.T) {
	now := time.Date(2026, 10, 6, 12, 0, 0, 0, time.UTC)

	for name, tc := range map[string]struct {
		notAfter   time.Time
		expWarning string
	}{
		"expired": {
			notAfter:   now.Add(-time.Hour),
			expWarning: "CA expired on 2026-10-06",
		},
		"within window": {
			notAfter:   now.Add(10*24*time.Hour + time.Hour),
			expWarning: "CA expires in 10 day(s), on 2026-10-16",
		},
		"outside window": {notAfter: now.Add(certExpiryWarnWindow + time.Hour)},
	} {
		t.Run(name, func(t *testing.T) {
			test.AssertEqual(t, tc.expWarning, CertExpiryWarning("CA", tc.notAfter, now), "warning")
		})
	}
}
