//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"encoding/pem"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/google/uuid"
	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"

	"github.com/daos-stack/daos/src/control/build"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func testCACertPEM(t *testing.T, cn string) []byte {
	t.Helper()

	certPEM, _ := sectest.NewCA(t, cn, nil, nil)
	return certPEM
}

func mockBytePropResp(propNum uint32, value []byte) *mockDrpcResponse {
	return &mockDrpcResponse{
		Status: drpc.Status_SUCCESS,
		Message: &mgmtpb.PoolGetPropResp{
			Properties: []*mgmtpb.PoolProperty{
				{
					Number: propNum,
					Value:  &mgmtpb.PoolProperty_Byteval{Byteval: value},
				},
			},
		},
	}
}

func setPropBytes(t *testing.T, call *mockDrpcCall) []byte {
	t.Helper()

	req := new(mgmtpb.PoolSetPropReq)
	if err := proto.Unmarshal(call.Body, req); err != nil {
		t.Fatal(err)
	}
	test.AssertEqual(t, 1, len(req.Properties), "properties in PoolSetProp")
	return req.Properties[0].GetByteval()
}

func TestServer_MgmtSvc_PoolSetProp_NodeAuthProps(t *testing.T) {
	for name, tc := range map[string]struct {
		propNum uint32
		expErr  error
	}{
		"ca_cert": {
			propNum: daos.PoolPropertyCACert,
			expErr:  errors.New("managed by dmg pool node-auth"),
		},
		"cert_watermarks": {
			propNum: daos.PoolPropertyCertWatermarks,
			expErr:  errors.New("managed by dmg pool node-auth"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			ms := newTestMgmtSvc(t, log)
			addTestPools(t, ms.sysdb, mockUUID)

			_, err := ms.PoolSetProp(test.Context(t), &mgmtpb.PoolSetPropReq{
				Sys: build.DefaultSystemName,
				Id:  mockUUID,
				Properties: []*mgmtpb.PoolProperty{
					{
						Number: tc.propNum,
						Value:  &mgmtpb.PoolProperty_Byteval{Byteval: []byte("anything")},
					},
				},
			})
			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestServer_MgmtSvc_PoolAddCA(t *testing.T) {
	rooted, poolCAs := testRootedCAs(t, uuid.MustParse(mockUUID), test.MockPoolUUID(7))
	caPEM, otherPoolPEM := poolCAs[0].CertPEM, poolCAs[1].CertPEM
	unrelatedPEM := testCACertPEM(t, "Unrelated Pool CA")
	existingPEM := testCACertPEM(t, "Pre-existing CA")
	notACert := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: []byte("junk")})
	var fullBundle []byte
	for i := 0; i < security.PoolCABundleMaxCerts; i++ {
		fullBundle = append(fullBundle, testCACertPEM(t, "filler")...)
	}

	for name, tc := range map[string]struct {
		req        *mgmtpb.PoolAddCAReq
		existingCA []byte
		insecure   bool
		noRoot     bool
		expEvicted int32
		expBundle  []byte
		expErr     error
	}{
		"empty cert": {
			req:    &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID},
			expErr: errors.New("cert_pem is empty"),
		},
		"insecure transport": {
			req:      &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			insecure: true,
			expErr:   errors.New("insecure transport"),
		},
		"not a CA": {
			req:    &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: notACert},
			expErr: errors.New("validating CA certificate"),
		},
		"no DAOS CA": {
			req:    &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			noRoot: true,
			expErr: errors.New("loading DAOS CA"),
		},
		"unrelated CA": {
			req:    &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: unrelatedPEM},
			expErr: errors.New("does not chain to DAOS CA"),
		},
		"other pool's CA": {
			req:    &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: otherPoolPEM},
			expErr: errors.New("is not for pool"),
		},
		"already installed": {
			req:        &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			existingCA: caPEM,
			expErr:     errors.New("is already installed"),
		},
		"bundle full": {
			req:        &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			existingCA: fullBundle,
			expErr:     errors.New("bundle is full"),
		},
		"enable evicts": {
			req:        &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			expEvicted: 3,
			expBundle:  caPEM,
		},
		"enable without eviction": {
			req:       &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM, NoEvict: true},
			expBundle: caPEM,
		},
		"append": {
			req:        &mgmtpb.PoolAddCAReq{Sys: build.DefaultSystemName, Id: mockUUID, CertPem: caPEM},
			existingCA: existingPEM,
			expBundle:  append(append([]byte{}, existingPEM...), caPEM...),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			ms := newTestMgmtSvc(t, log)
			transport := rooted
			if tc.noRoot {
				transport.CARootPath = ""
			}
			transport.AllowInsecure = tc.insecure
			ms.transportConfig = &transport
			addTestPools(t, ms.sysdb, mockUUID)

			responses := []*mockDrpcResponse{
				mockBytePropResp(daos.PoolPropertyCACert, tc.existingCA),
				{Status: drpc.Status_SUCCESS, Message: &mgmtpb.PoolSetPropResp{}},
			}
			if len(tc.existingCA) == 0 && !tc.req.NoEvict {
				responses = append(responses, &mockDrpcResponse{
					Status:  drpc.Status_SUCCESS,
					Message: &mgmtpb.PoolEvictResp{Count: 3},
				})
			}
			cfg := new(mockDrpcClientConfig)
			cfg.setSendMsgResponseList(t, responses...)
			mdc := newMockDrpcClient(cfg)
			setupSvcDrpcClient(ms, 0, mdc)

			resp, err := ms.PoolAddCA(test.Context(t), tc.req)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expEvicted, resp.GetHandlesEvicted(), "handles evicted")
			calls := mdc.calls.get()
			test.AssertEqual(t, len(responses), len(calls), "dRPC calls")
			if diff := cmp.Diff(tc.expBundle, setPropBytes(t, calls[1])); diff != "" {
				t.Fatalf("unexpected bundle (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_MgmtSvc_PoolRemoveCA(t *testing.T) {
	caA := testCACertPEM(t, "CA A")
	caB := testCACertPEM(t, "CA B")
	bundle := append(append([]byte{}, caA...), caB...)
	fpA := security.CertFingerprint(sectest.ParseCert(t, caA))

	for name, tc := range map[string]struct {
		req          *mgmtpb.PoolRemoveCAReq
		bundle       []byte
		expRemaining []byte
		expRemoved   int32
		expErr       error
	}{
		"all and fingerprint": {
			req:    &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, All: true, Fingerprint: "abc"},
			expErr: errors.New("not both"),
		},
		"neither": {
			req:    &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID},
			expErr: errors.New("specify fingerprint or all"),
		},
		"empty bundle": {
			req:    &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, Fingerprint: fpA},
			expErr: errors.New("no pool CA configured"),
		},
		"last CA": {
			req:    &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, Fingerprint: fpA},
			bundle: caA,
			expErr: errors.New("removing the last CA"),
		},
		"unknown fingerprint": {
			req:    &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, Fingerprint: "deadbeef"},
			bundle: bundle,
			expErr: errors.New("no CA with fingerprint"),
		},
		"remove all": {
			req:        &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, All: true},
			bundle:     bundle,
			expRemoved: 2,
		},
		"remove by fingerprint": {
			req:          &mgmtpb.PoolRemoveCAReq{Sys: build.DefaultSystemName, Id: mockUUID, Fingerprint: fpA},
			bundle:       bundle,
			expRemaining: caB,
			expRemoved:   1,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			ms := newTestMgmtSvc(t, log)
			addTestPools(t, ms.sysdb, mockUUID)

			cfg := new(mockDrpcClientConfig)
			cfg.setSendMsgResponseList(t,
				mockBytePropResp(daos.PoolPropertyCACert, tc.bundle),
				&mockDrpcResponse{Status: drpc.Status_SUCCESS, Message: &mgmtpb.PoolSetPropResp{}},
			)
			mdc := newMockDrpcClient(cfg)
			setupSvcDrpcClient(ms, 0, mdc)

			resp, err := ms.PoolRemoveCA(test.Context(t), tc.req)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expRemoved, resp.GetCertsRemoved(), "certs removed")
			calls := mdc.calls.get()
			test.AssertEqual(t, 2, len(calls), "dRPC calls")
			if diff := cmp.Diff(tc.expRemaining, setPropBytes(t, calls[1]), cmpopts.EquateEmpty()); diff != "" {
				t.Fatalf("unexpected remaining bundle (-want, +got):\n%s\n", diff)
			}
		})
	}
}

func TestServer_MgmtSvc_PoolRevokeClient(t *testing.T) {
	caPEM := testCACertPEM(t, "Pool CA")
	cn := security.PoolCertCNPrefixNode + "n1"
	hourAhead := time.Now().Add(time.Hour).UTC().Truncate(time.Second)
	twoDaysAgo := time.Now().Add(-48 * time.Hour).UTC().Truncate(time.Second)

	for name, tc := range map[string]struct {
		cn           string
		caBundle     []byte
		watermarks   security.CertWatermarks
		expWatermark time.Time
		expKept      security.CertWatermarks
		expErr       error
	}{
		"no CN prefix": {
			cn:       "foo",
			caBundle: caPEM,
			expErr:   errors.New("must start with"),
		},
		"empty CN suffix": {
			cn:       security.PoolCertCNPrefixNode,
			caBundle: caPEM,
			expErr:   errors.New("empty suffix"),
		},
		"no pool CA": {
			cn:     cn,
			expErr: errors.New("no CA configured"),
		},
		"first revocation": {
			cn:       cn,
			caBundle: caPEM,
		},
		"advances past existing": {
			cn:           cn,
			caBundle:     caPEM,
			watermarks:   security.CertWatermarks{cn: hourAhead},
			expWatermark: hourAhead.Add(time.Second),
		},
		"stale entries pruned": {
			cn:         cn,
			caBundle:   caPEM,
			watermarks: security.CertWatermarks{"node:stale": twoDaysAgo, "node:kept": hourAhead},
			expKept:    security.CertWatermarks{"node:kept": hourAhead},
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			ms := newTestMgmtSvc(t, log)
			addTestPools(t, ms.sysdb, mockUUID)

			var existing []byte
			if tc.watermarks != nil {
				existing = sectest.WatermarksJSON(t, tc.watermarks)
			}
			cfg := new(mockDrpcClientConfig)
			cfg.setSendMsgResponseList(t,
				mockBytePropResp(daos.PoolPropertyCACert, tc.caBundle),
				mockBytePropResp(daos.PoolPropertyCertWatermarks, existing),
				&mockDrpcResponse{Status: drpc.Status_SUCCESS, Message: &mgmtpb.PoolSetPropResp{}},
				&mockDrpcResponse{Status: drpc.Status_SUCCESS, Message: &mgmtpb.PoolEvictResp{}},
			)
			mdc := newMockDrpcClient(cfg)
			setupSvcDrpcClient(ms, 0, mdc)

			earliest := time.Now().Add(ms.transportConfig.CertMaxClockSkew).Truncate(time.Second)
			resp, err := ms.PoolRevokeClient(test.Context(t), &mgmtpb.PoolRevokeClientReq{
				Sys: build.DefaultSystemName,
				Id:  mockUUID,
				Cn:  tc.cn,
			})
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			committed, err := time.Parse(time.RFC3339, resp.GetWatermarkRfc3339())
			if err != nil {
				t.Fatal(err)
			}
			test.AssertTrue(t, !committed.Before(earliest), "watermark not skew ahead of now")
			if !tc.expWatermark.IsZero() {
				if diff := cmp.Diff(tc.expWatermark, committed); diff != "" {
					t.Fatalf("unexpected watermark (-want, +got):\n%s\n", diff)
				}
			}

			calls := mdc.calls.get()
			test.AssertEqual(t, 4, len(calls), "dRPC calls")
			written, err := security.DecodeCertWatermarks(setPropBytes(t, calls[2]))
			if err != nil {
				t.Fatal(err)
			}
			expWritten := security.CertWatermarks{tc.cn: committed}
			for cn, ts := range tc.expKept {
				expWritten[cn] = ts
			}
			if diff := cmp.Diff(expWritten, written); diff != "" {
				t.Fatalf("unexpected written watermarks (-want, +got):\n%s\n", diff)
			}
		})
	}
}
