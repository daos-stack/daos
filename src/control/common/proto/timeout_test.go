//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package proto_test

import (
	"errors"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"google.golang.org/grpc/metadata"

	"github.com/daos-stack/daos/src/control/common/proto"
	"github.com/daos-stack/daos/src/control/common/test"
)

func TestProto_RequestTimeoutToContext(t *testing.T) {
	ctx := proto.RequestTimeoutToContext(test.Context(t), 90*time.Second)

	md, _ := metadata.FromOutgoingContext(ctx)
	if diff := cmp.Diff([]string{"1m30s"}, md.Get(proto.RequestTimeoutHeader)); diff != "" {
		t.Fatalf("unexpected header (-want, +got):\n%s\n", diff)
	}
}

func TestProto_RequestTimeoutFromContext(t *testing.T) {
	for name, tc := range map[string]struct {
		header     string
		expTimeout time.Duration
		expErr     error
	}{
		"no header": {},
		"timeout": {
			header:     "1m30s",
			expTimeout: 90 * time.Second,
		},
		"not a duration": {
			header: "soon",
			expErr: errors.New("invalid x-daos-timeout header"),
		},
		"zero": {
			header: "0s",
			expErr: errors.New("invalid x-daos-timeout header"),
		},
		"negative": {
			header: "-5s",
			expErr: errors.New("invalid x-daos-timeout header"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.Context(t)
			if tc.header != "" {
				ctx = metadata.NewIncomingContext(ctx,
					metadata.Pairs(proto.RequestTimeoutHeader, tc.header))
			}

			gotTimeout, gotErr := proto.RequestTimeoutFromContext(ctx)
			test.CmpErr(t, tc.expErr, gotErr)
			test.AssertEqual(t, tc.expTimeout, gotTimeout, "")
		})
	}
}
