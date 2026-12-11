//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package proto

import (
	"context"
	"time"

	"github.com/pkg/errors"
	"google.golang.org/grpc/metadata"
)

// RequestTimeoutHeader defines the header name used to convey how long the
// caller gives the server to finish the request.
const RequestTimeoutHeader = "x-daos-timeout"

// RequestTimeoutToContext adds the timeout to the outgoing request headers.
func RequestTimeoutToContext(ctx context.Context, timeout time.Duration) context.Context {
	return metadata.AppendToOutgoingContext(ctx, RequestTimeoutHeader, timeout.String())
}

// RequestTimeoutFromContext returns the timeout from the incoming request
// headers, or zero if the caller set none.
func RequestTimeoutFromContext(ctx context.Context) (time.Duration, error) {
	md, _ := metadata.FromIncomingContext(ctx)
	vals := md.Get(RequestTimeoutHeader)
	if len(vals) == 0 {
		return 0, nil
	}

	timeout, err := time.ParseDuration(vals[0])
	if err != nil || timeout <= 0 {
		return 0, errors.Errorf("invalid %s header %q", RequestTimeoutHeader, vals[0])
	}

	return timeout, nil
}
