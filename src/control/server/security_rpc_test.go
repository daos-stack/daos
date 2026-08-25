//
// (C) Copyright 2019-2022 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/x509"
	"encoding/pem"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"
	"github.com/pkg/errors"
	"google.golang.org/protobuf/proto"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

const testMachineName = "testnode"

func TestSrvSecurityModule_ID(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, nil)

	test.AssertEqual(t, mod.ID(), daos.ModuleSecurity, "wrong drpc module")
}

func insecureTransportConfig() *security.TransportConfig {
	return &security.TransportConfig{AllowInsecure: true}
}

func secureTransportConfig(certDir string) *security.TransportConfig {
	return &security.TransportConfig{
		CertificateConfig: security.CertificateConfig{
			ClientCertDir: certDir,
		},
	}
}

func TestSrv_SecurityModule_GetMethod(t *testing.T) {
	for name, tc := range map[string]struct {
		methodID  int32
		expMethod drpc.Method
		expErr    error
	}{
		"request-cred": {
			methodID:  daos.MethodValidateCredentials.ID(),
			expMethod: daos.MethodValidateCredentials,
		},
		"unknown": {
			methodID: -1,
			expErr:   errors.New("method ID -1"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			parent := test.MustLogContext(t)
			log := logging.FromContext(parent)

			mod := NewSecurityModule(log, insecureTransportConfig())

			method, err := mod.GetMethod(tc.methodID)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "", tc.expMethod, method)
		})
	}
}

func callValidateCreds(t *testing.T, mod *SecurityModule, body []byte) ([]byte, error) {
	t.Helper()
	return mod.HandleCall(test.Context(t), nil, daos.MethodValidateCredentials, body)
}

func TestSrvSecurityModule_ValidateCred_InvalidReq(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())
	// Put garbage in the body
	resp, err := callValidateCreds(t, mod, []byte{byte(123), byte(90), byte(255)})

	if resp != nil {
		t.Errorf("Expected no response, got %+v", resp)
	}

	test.CmpErr(t, drpc.UnmarshalingPayloadFailure(), err)
}

func getMarshaledValidateCredReq(t *testing.T, token *auth.Token, verifier *auth.Token) []byte {
	req := &auth.ValidateCredReq{
		Cred: &auth.Credential{
			Token:    token,
			Verifier: verifier,
			Origin:   "test",
		},
	}

	return marshal(t, req)
}

func marshal(t *testing.T, message proto.Message) []byte {
	bytes, err := proto.Marshal(message)
	if err != nil {
		t.Fatal("Couldn't marshal request")
	}
	return bytes
}

func expectValidateResp(t *testing.T, respBytes []byte, expResp *auth.ValidateCredResp) {
	if respBytes == nil {
		t.Error("Expected non-nil response")
	}

	resp := &auth.ValidateCredResp{}
	if err := proto.Unmarshal(respBytes, resp); err != nil {
		t.Fatalf("Couldn't unmarshal result: %v", err)
	}

	cmpOpts := test.DefaultCmpOpts()
	if diff := cmp.Diff(expResp, resp, cmpOpts...); diff != "" {
		t.Fatalf("(-want, +got)\n%s", diff)
	}
}

func TestSrvSecurityModule_ValidateCred_NoCred(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())
	reqBytes := marshal(t, &auth.ValidateCredReq{})

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.InvalidInput),
	})
}

func TestSrvSecurityModule_ValidateCred_NoToken(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())
	reqBytes := getMarshaledValidateCredReq(t, nil, &auth.Token{
		Flavor: auth.Flavor_AUTH_NONE,
		Data:   []byte{byte(1), byte(2)},
	})

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.InvalidInput),
	})
}

func TestSrvSecurityModule_ValidateCred_NoVerifier(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())
	reqBytes := getMarshaledValidateCredReq(t, &auth.Token{
		Flavor: auth.Flavor_AUTH_NONE,
		Data:   []byte{byte(1), byte(2)},
	}, nil)

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.InvalidInput),
	})
}

func getValidToken(t *testing.T) *auth.Token {
	tokenData := &auth.Sys{
		Stamp: uint64(time.Now().Unix()),
		User:  "gooduser@",
		Group: "goodgroup@",
	}
	return &auth.Token{
		Flavor: auth.Flavor_AUTH_SYS,
		Data:   marshal(t, tokenData),
	}
}

func getVerifierForToken(t *testing.T, token *auth.Token, key crypto.PublicKey) *auth.Token {
	verifier, err := auth.VerifierFromToken(key, token)
	if err != nil {
		t.Fatalf("Couldn't get verifier: %v", err)
	}

	return &auth.Token{
		Flavor: auth.Flavor_AUTH_SYS,
		Data:   verifier,
	}
}

func TestSrvSecurityModule_ValidateCred_Insecure_OK(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())

	token := getValidToken(t)
	reqBytes := getMarshaledValidateCredReq(t, token, getVerifierForToken(t, token, nil))

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Token: token,
	})
}

func TestSrvSecurityModule_ValidateCred_Insecure_BadVerifier(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, insecureTransportConfig())

	token := getValidToken(t)
	reqBytes := getMarshaledValidateCredReq(t, token, &auth.Token{Data: []byte{0x1}}) // junk verifier

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.NoPermission),
	})
}

func generateTestCert(t *testing.T, dir string) crypto.PrivateKey {
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("Failed to generate private key: %v", err)
	}

	cert := x509.Certificate{
		SerialNumber:          big.NewInt(1),
		IsCA:                  true,
		KeyUsage:              x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign,
		BasicConstraintsValid: true,
	}

	bytes, err := x509.CreateCertificate(rand.Reader, &cert, &cert, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("Failed to create certificate: %v", err)
	}

	path := filepath.Join(dir, "test.crt")
	f, err := os.Create(path)
	if err != nil {
		t.Fatalf("Failed to open cert file for writing: %v", err)
	}
	defer f.Close()

	if err := pem.Encode(f, &pem.Block{Type: "CERTIFICATE", Bytes: bytes}); err != nil {
		t.Fatalf("Failed to write cert file: %v", err)
	}

	return key
}

func TestSrvSecurityModule_ValidateCred_Secure_OK(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	tmpDir, tmpCleanup := test.CreateTestDir(t)
	defer tmpCleanup()

	key := generateTestCert(t, tmpDir)

	mod := NewSecurityModule(log, secureTransportConfig(tmpDir))
	token := getValidToken(t)

	reqBytes := getMarshaledValidateCredReq(t, token, getVerifierForToken(t, token, key))

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Token: token,
	})
}

func TestSrvSecurityModule_ValidateCred_Secure_LoadingCertFailed(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, secureTransportConfig("some/fake/path"))
	token := getValidToken(t)

	reqBytes := getMarshaledValidateCredReq(t, token, getVerifierForToken(t, token, nil))

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.NoCert),
	})
}

func TestSrvSecurityModule_ValidateCred_Secure_BadVerifier(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	tmpDir, tmpCleanup := test.CreateTestDir(t)
	defer tmpCleanup()

	_ = generateTestCert(t, tmpDir)

	mod := NewSecurityModule(log, secureTransportConfig(tmpDir))
	token := getValidToken(t)

	// unsigned hash instead of signed by cert
	reqBytes := getMarshaledValidateCredReq(t, token, getVerifierForToken(t, token, nil))

	resp, err := callValidateCreds(t, mod, reqBytes)

	if err != nil {
		t.Errorf("Expected no error, got: %v", err)
	}

	expectValidateResp(t, resp, &auth.ValidateCredResp{
		Status: int32(daos.NoPermission),
	})
}

type nodeCertFixture struct {
	poolUUID  uuid.UUID
	handle    uuid.UUID
	poolCA    []byte
	transport security.TransportConfig
	certDir   string
}

// testRootedCAs returns an unloaded transport config for a new DAOS CA, and a pool CA it signed for each pool.
func testRootedCAs(t *testing.T, poolUUIDs ...uuid.UUID) (transport security.TransportConfig, poolCAs []*security.IssuedCert) {
	t.Helper()

	dir, cleanup := test.CreateTestDir(t)
	t.Cleanup(cleanup)
	rootPEM, rootKey := sectest.NewCA(t, "Test DAOS CA", nil, nil)
	transport = *security.DefaultServerTransportConfig()
	transport.ClientCertDir = dir
	transport.CARootPath, transport.CertificatePath, transport.PrivateKeyPath =
		sectest.WriteTransportCerts(t, dir, rootPEM, rootKey)
	for _, id := range poolUUIDs {
		ca, err := security.GeneratePoolCA(id, sectest.ParseCert(t, rootPEM), rootKey, 0)
		if err != nil {
			t.Fatal(err)
		}
		poolCAs = append(poolCAs, ca)
	}
	return transport, poolCAs
}

func newNodeCertFixture(t *testing.T) *nodeCertFixture {
	t.Helper()

	dir, cleanup := test.CreateTestDir(t)
	t.Cleanup(cleanup)

	f := &nodeCertFixture{
		poolUUID: uuid.MustParse("12345678-1234-1234-1234-123456789abc"),
		handle:   uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"),
		certDir:  dir,
	}
	var poolCAs []*security.IssuedCert
	f.transport, poolCAs = testRootedCAs(t, f.poolUUID)
	f.poolCA = poolCAs[0].CertPEM
	leafPEM, leafKeyPEM := sectest.NewLeaf(t, security.PoolCertCNPrefixNode+testMachineName,
		poolCAs[0].Cert, poolCAs[0].Key, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
	certPath, keyPath := security.NodeCertPaths(dir, f.poolUUID)
	sectest.WriteCertFiles(t, certPath, keyPath, leafPEM, leafKeyPEM)
	return f
}

func (f *nodeCertFixture) request(t *testing.T, log logging.Logger) *auth.ValidateNodeCertReq {
	t.Helper()

	cert, pop, payload, err := security.NewNodeCertLoader(f.certDir).CertAndPoP(log, f.poolUUID, f.handle, testMachineName)
	if err != nil {
		t.Fatal(err)
	}
	return &auth.ValidateNodeCertReq{
		PoolCa:      f.poolCA,
		NodeCert:    cert.PEM,
		PopSig:      pop,
		PopPayload:  payload,
		PoolUuid:    f.poolUUID[:],
		HandleUuid:  f.handle[:],
		MachineName: testMachineName,
	}
}

func TestSrvSecurityModule_ValidateNodeCert(t *testing.T) {
	f := newNodeCertFixture(t)
	nodeCN := security.PoolCertCNPrefixNode + testMachineName

	for name, tc := range map[string]struct {
		setup      func(t *testing.T, req *auth.ValidateNodeCertReq)
		body       []byte
		caRootPath string
		insecure   bool
		maxSkew    time.Duration
		expStatus  daos.Status
		expErr     error
	}{
		"valid": {},
		"garbage cert": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.NodeCert = []byte("not a PEM")
			},
			expStatus: daos.BadCert,
		},
		"wrong machine": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.MachineName = "someone-else"
			},
			expStatus: daos.BadCert,
		},
		"tampered payload": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.PopPayload = req.PopPayload[:8]
			},
			expStatus: daos.NoPermission,
		},
		"other pool": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				other := uuid.MustParse("99999999-9999-9999-9999-999999999999")
				req.PoolUuid = other[:]
			},
			expStatus: daos.NoPermission,
		},
		"other handle": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				other := uuid.MustParse("99999999-9999-9999-9999-999999999999")
				req.HandleUuid = other[:]
			},
			expStatus: daos.NoPermission,
		},
		"no pool": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.PoolUuid = nil
			},
			expStatus: daos.InvalidInput,
		},
		"no handle": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.HandleUuid = nil
			},
			expStatus: daos.InvalidInput,
		},
		"unreadable watermarks": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.CertWatermarks = []byte("{not json")
			},
			expStatus: daos.IOError,
		},
		"revoked": {
			setup: func(t *testing.T, req *auth.ValidateNodeCertReq) {
				req.CertWatermarks = sectest.WatermarksJSON(t, security.CertWatermarks{nodeCN: time.Now().Add(time.Minute)})
			},
			expStatus: daos.BadCert,
		},
		"stale PoP": {
			maxSkew:   time.Nanosecond,
			expStatus: daos.NoPermission,
		},
		"missing DAOS CA": {
			caRootPath: "/nonexistent/daosCA.crt",
			expStatus:  daos.NoCert,
		},
		"insecure transport": {
			insecure:  true,
			expStatus: daos.NoCert,
		},
		"bad body": {
			body:   []byte("junk that is not a proto"),
			expErr: drpc.UnmarshalingPayloadFailure(),
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			req := f.request(t, log)
			if tc.setup != nil {
				tc.setup(t, req)
			}
			body := tc.body
			if body == nil {
				body = marshal(t, req)
			}
			cfg := f.transport
			if tc.caRootPath != "" {
				cfg.CARootPath = tc.caRootPath
			}
			cfg.AllowInsecure = tc.insecure
			if tc.maxSkew != 0 {
				cfg.CertMaxClockSkew = tc.maxSkew
			}

			respBytes, err := NewSecurityModule(log, &cfg).processValidateNodeCert(body)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			resp := &auth.ValidateNodeCertResp{}
			if err := proto.Unmarshal(respBytes, resp); err != nil {
				t.Fatal(err)
			}
			test.AssertEqual(t, int32(tc.expStatus), resp.Status, "status")
		})
	}
}
