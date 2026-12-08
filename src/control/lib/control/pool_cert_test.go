//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"strings"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"
	"github.com/pkg/errors"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func testPoolCA(t *testing.T, poolUUID uuid.UUID) *security.IssuedCert {
	t.Helper()

	rootPEM, rootKey := sectest.NewCA(t, "Test DAOS CA", nil, nil)
	ca, err := security.GeneratePoolCA(poolUUID, sectest.ParseCert(t, rootPEM), rootKey, 0)
	if err != nil {
		t.Fatal(err)
	}
	return ca
}

func testCABundle(t *testing.T, count int) []byte {
	t.Helper()

	var bundle []byte
	for i := 0; i < count; i++ {
		certPEM, _ := sectest.NewCA(t, "filler", nil, nil)
		bundle = append(bundle, certPEM...)
	}
	return bundle
}

func mockPoolGetCAResp(bundle []byte) *UnaryResponse {
	return MockMSResponse("host1", nil, &mgmtpb.PoolGetCAResp{PoolUuid: test.MockUUID(), CaBundle: bundle})
}

func mockPoolGetCertWatermarksResp(watermarks []byte) *UnaryResponse {
	return MockMSResponse("host1", nil, &mgmtpb.PoolGetCertWatermarksResp{PoolUuid: test.MockUUID(), Watermarks: watermarks})
}

func TestControl_PoolAddCA(t *testing.T) {
	poolCA := testPoolCA(t, uuid.MustParse(test.MockUUID()))
	added := MockMSResponse("host1", nil, &mgmtpb.PoolAddCAResp{PoolUuid: test.MockUUID()})

	for name, tc := range map[string]struct {
		req       *PoolAddCAReq
		responses []*UnaryResponse
		expErr    error
	}{
		"nil request": {
			expErr: errors.New("nil PoolAddCAReq"),
		},
		"CA query fails": {
			req:       &PoolAddCAReq{ID: test.MockUUID(), CertPEM: poolCA.CertPEM},
			responses: []*UnaryResponse{MockMSResponse("host1", errors.New("ms unreachable"), nil)},
			expErr:    errors.New("ms unreachable"),
		},
		"already enabled": {
			req:       &PoolAddCAReq{ID: test.MockUUID(), CertPEM: poolCA.CertPEM},
			responses: []*UnaryResponse{mockPoolGetCAResp(poolCA.CertPEM)},
			expErr:    ErrNodeAuthEnabled,
		},
		"append to full bundle": {
			req:       &PoolAddCAReq{ID: test.MockUUID(), CertPEM: poolCA.CertPEM, Append: true},
			responses: []*UnaryResponse{mockPoolGetCAResp(testCABundle(t, security.PoolCABundleMaxCerts))},
			expErr:    errors.New("pool CA bundle is full"),
		},
		"enable": {
			req:       &PoolAddCAReq{ID: test.MockUUID(), CertPEM: poolCA.CertPEM},
			responses: []*UnaryResponse{mockPoolGetCAResp(nil), added},
		},
		"append": {
			req:       &PoolAddCAReq{ID: test.MockUUID(), CertPEM: poolCA.CertPEM, Append: true},
			responses: []*UnaryResponse{mockPoolGetCAResp(poolCA.CertPEM), added},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{UnaryResponseSet: tc.responses})
			_, err := PoolAddCA(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, len(tc.responses), mi.GetInvokeCount(), "RPC count")
		})
	}
}

func TestControl_PoolIssueClientCerts(t *testing.T) {
	poolUUID := uuid.MustParse(test.MockUUID())
	poolCA := testPoolCA(t, poolUUID)
	otherCA := testPoolCA(t, poolUUID)
	stored := time.Now().Add(-time.Hour).Truncate(time.Second)
	watermarks := mockPoolGetCertWatermarksResp(sectest.WatermarksJSON(t, security.CertWatermarks{
		security.PoolCertCNPrefixNode + "client01": stored,
	}))
	revokedAt := time.Now().Truncate(time.Second)
	revoked := MockMSResponse("host1", nil, &mgmtpb.PoolRevokeClientResp{
		PoolUuid: test.MockUUID(), WatermarkRfc3339: revokedAt.Format(time.RFC3339),
	})

	for name, tc := range map[string]struct {
		req          *PoolIssueClientCertsReq
		responses    []*UnaryResponse
		expNotBefore time.Time
		expErr       error
	}{
		"nil request": {
			expErr: errors.New("nil PoolIssueClientCertsReq"),
		},
		"nodes and tenants": {
			req:    &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Nodes: []string{"a"}, Tenants: []string{"t"}},
			expErr: errors.New("mutually exclusive"),
		},
		"replace tenants": {
			req:    &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Tenants: []string{"t"}, Replace: true},
			expErr: errors.New("node certificates only"),
		},
		"no CA": {
			req:    &PoolIssueClientCertsReq{ID: "tank", Nodes: []string{"a"}},
			expErr: errors.New("no pool CA"),
		},
		"key of other CA": {
			req:    &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: otherCA.Key, Nodes: []string{"a"}},
			expErr: security.ErrCertInvalid,
		},
		"not enabled": {
			req:       &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Nodes: []string{"client01"}},
			responses: []*UnaryResponse{mockPoolGetCAResp(nil)},
			expErr:    errors.New("not enabled"),
		},
		"CA not installed": {
			req:       &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Nodes: []string{"client01"}, Replace: true},
			responses: []*UnaryResponse{mockPoolGetCAResp(otherCA.CertPEM), watermarks},
			expErr:    errors.New("not installed"),
		},
		"postdates watermark": {
			req:          &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Nodes: []string{"client01"}},
			responses:    []*UnaryResponse{mockPoolGetCAResp(poolCA.CertPEM), watermarks},
			expNotBefore: stored,
		},
		"replace revokes first": {
			req:          &PoolIssueClientCertsReq{ID: "tank", CACert: poolCA.Cert, CAKey: poolCA.Key, Nodes: []string{"client01"}, Replace: true},
			responses:    []*UnaryResponse{mockPoolGetCAResp(poolCA.CertPEM), watermarks, revoked},
			expNotBefore: revokedAt,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{UnaryResponseSet: tc.responses})
			certs, err := PoolIssueClientCerts(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, len(tc.responses), mi.GetInvokeCount(), "RPC count")
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, len(tc.req.Nodes), len(certs), "cert count")
			test.AssertTrue(t, certs[0].Cert.NotBefore.After(tc.expNotBefore), "NotBefore not past the watermark")
		})
	}
}

func TestControl_PoolRemoveCA(t *testing.T) {
	fingerprint := strings.Repeat("ab", 32)
	removed := MockMSResponse("host1", nil, &mgmtpb.PoolRemoveCAResp{PoolUuid: test.MockUUID(), CertsRemoved: 1})

	for name, tc := range map[string]struct {
		req        *PoolRemoveCAReq
		responses  []*UnaryResponse
		expRemoved int
		expErr     error
	}{
		"nil request": {
			expErr: errors.New("nil PoolRemoveCAReq"),
		},
		"neither fingerprint nor all": {
			req:    &PoolRemoveCAReq{ID: test.MockUUID()},
			expErr: errors.New("specify Fingerprint or All"),
		},
		"fingerprint and all": {
			req:    &PoolRemoveCAReq{ID: test.MockUUID(), Fingerprint: fingerprint, All: true},
			expErr: errors.New("mutually exclusive"),
		},
		"not a fingerprint": {
			req:    &PoolRemoveCAReq{ID: test.MockUUID(), Fingerprint: "../../admin"},
			expErr: errors.New("is not a SHA-256 fingerprint"),
		},
		"short fingerprint": {
			req:    &PoolRemoveCAReq{ID: test.MockUUID(), Fingerprint: "abc123"},
			expErr: errors.New("is not a SHA-256 fingerprint"),
		},
		"removal fails": {
			req:       &PoolRemoveCAReq{ID: test.MockUUID(), Fingerprint: fingerprint},
			responses: []*UnaryResponse{MockMSResponse("host1", errors.New("no CA with fingerprint"), nil)},
			expErr:    errors.New("no CA with fingerprint"),
		},
		"removed": {
			req:        &PoolRemoveCAReq{ID: test.MockUUID(), Fingerprint: fingerprint},
			responses:  []*UnaryResponse{removed},
			expRemoved: 1,
		},
		"all removed": {
			req:        &PoolRemoveCAReq{ID: test.MockUUID(), All: true},
			responses:  []*UnaryResponse{removed},
			expRemoved: 1,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{UnaryResponseSet: tc.responses})
			resp, err := PoolRemoveCA(test.Context(t), mi, tc.req)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}
			test.AssertEqual(t, tc.expRemoved, resp.CertsRemoved, "CAs removed")
		})
	}
}

func TestControl_GetPoolNodeAuthState(t *testing.T) {
	caPEM, _ := sectest.NewCA(t, "Pool CA", nil, nil)
	cn := security.PoolCertCNPrefixNode + "n1"
	ts := time.Now().UTC().Truncate(time.Second)

	for name, tc := range map[string]struct {
		responses     []*UnaryResponse
		expEnabled    bool
		expWatermarks security.CertWatermarks
		expErr        error
	}{
		"CA query fails": {
			responses: []*UnaryResponse{MockMSResponse("host1", errors.New("ms unreachable"), nil)},
			expErr:    errors.New("ms unreachable"),
		},
		"MS without node auth": {
			responses: []*UnaryResponse{MockMSResponse("host1", status.Error(codes.Unimplemented, "unknown method PoolGetCA"), nil)},
			expErr:    errors.New("servers do not support node authentication"),
		},
		"malformed CA bundle": {
			responses: []*UnaryResponse{mockPoolGetCAResp([]byte("not a PEM"))},
			expErr:    errors.New("parsing pool CA bundle"),
		},
		"disabled": {
			responses: []*UnaryResponse{mockPoolGetCAResp(nil)},
		},
		"enabled": {
			responses: []*UnaryResponse{
				mockPoolGetCAResp(caPEM),
				mockPoolGetCertWatermarksResp(sectest.WatermarksJSON(t, security.CertWatermarks{cn: ts})),
			},
			expEnabled:    true,
			expWatermarks: security.CertWatermarks{cn: ts},
		},
		"malformed watermarks": {
			responses: []*UnaryResponse{
				mockPoolGetCAResp(caPEM),
				mockPoolGetCertWatermarksResp([]byte("{not json")),
			},
			expErr: errors.New("parsing cert watermarks blob"),
		},
		"watermark query fails": {
			responses: []*UnaryResponse{
				mockPoolGetCAResp(caPEM),
				MockMSResponse("host1", errors.New("ms unreachable"), nil),
			},
			expErr: errors.New("ms unreachable"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			mi := NewMockInvoker(log, &MockInvokerConfig{UnaryResponseSet: tc.responses})
			state, err := GetPoolNodeAuthState(test.Context(t), mi, test.MockUUID())
			test.CmpErr(t, tc.expErr, err)
			test.AssertEqual(t, len(tc.responses), mi.GetInvokeCount(), "RPC count")
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expEnabled, state.Enabled(), "Enabled")
			if diff := cmp.Diff(tc.expWatermarks, state.Watermarks); diff != "" {
				t.Fatalf("unexpected watermarks (-want, +got):\n%s\n", diff)
			}
		})
	}
}
